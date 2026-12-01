#include "OneDRSMove.h"
#include "OneDRSMoveAdmission.h"
#include "OneDRSMoveCPU.h"
#include "OneDRSMoveXML.h"
#include "OneDRSAdmission.h"
#include "OneDRSEligibility.h"
#include "OneDRSSharedSecurity.h"
#include "OneDRSMaterial.h"
#include "OneDRSOperatorJournal.h"
#include "Plan.h"
#include "PlanManager.h"
#include "PlanPool.h"
#include "SchedulerManager.h"
#include "RequestAttributes.h"
#include "RaftManager.h"
#include "DatastorePool.h"
#include "HostPool.h"
#include "VMGroupPool.h"
#include "VirtualMachinePool.h"
#include "VirtualNetworkPool.h"
#include "Nebula.h"
#include "NebulaUtil.h"
#include "NebulaLog.h"
#include <openssl/rand.h>
#include <algorithm>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <map>
#include <memory>
#include <sstream>

namespace one_drs_move
{
namespace
{
using Clock=std::chrono::steady_clock;
constexpr size_t CACHE_LIMIT=128;
struct Pending
{
    Snapshot snapshot;
    int caller_uid=-1,caller_gid=-1;
    std::string nonce,token,policy,base_plan,input_sha,eligibility,plan_xml,error,group_sha,compatibility_proof_sha;
    bool done=false,consumed=false;
    Clock::time_point created=Clock::now(),completed;
};
std::mutex cache_mutex;
std::condition_variable cache_changed;
std::map<std::string,std::shared_ptr<Pending>> cache;

bool sha(const std::string& value)
{return one_drs_eligibility::valid_sha256(value);}
bool identifier(const std::string& value)
{
    const auto alnum=[](unsigned char c){return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9');};
    return !value.empty()&&value.size()<=128&&alnum(value.front())&&
        std::all_of(value.begin(),value.end(),[&](unsigned char c){return alnum(c)||c=='_'||c=='.'||c==':'||c=='-';});
}
bool uuid(const std::string& value)
{
    if(value.size()!=36||value=="00000000-0000-0000-0000-000000000000")return false;
    for(size_t i=0;i<value.size();++i)
        if(i==8||i==13||i==18||i==23){if(value[i]!='-')return false;}
        else if(!((value[i]>='0'&&value[i]<='9')||(value[i]>='a'&&value[i]<='f')))return false;
    return true;
}
std::string tag(const std::string& name,const std::string& value)
{return '<'+name+'>'+one_drs_move_xml::escape(value)+"</"+name+'>';}
template<typename T>std::string tag(const std::string& name,T value)
{return tag(name,std::to_string(value));}
std::string new_nonce()
{
    unsigned char bytes[32];
    return RAND_bytes(bytes,sizeof(bytes))==1?one_util::sha256_digest(
        std::string(reinterpret_cast<const char*>(bytes),sizeof(bytes))):"";
}
bool vm_digest(const VirtualMachine& vm,std::string& digest)
{
    std::string body,material,error;vm.to_xml(body);
    if(!one_drs_material::project("vm_pool",body,material,error))return false;
    digest=one_util::sha256_digest(material);return sha(digest);
}
bool authorized(PoolObjectSQL& object,AuthRequest::Operation operation,
                const RequestAttributes& att,std::string& error)
{
    auto caller=Nebula::instance().get_upool()->get_ro(att.uid);
    if(!caller||!caller->isEnabled()||caller->get_groups()!=att.group_ids)
    {error="Current native caller authority is unavailable or changed";return false;}
    PoolObjectAuth permissions;object.get_permissions(permissions);
    AuthRequest check(att.uid,caller->get_groups());check.add_auth(operation,permissions);
    if(UserPool::authorize(check)!=0){error="Current native object permission was refused";return false;}
    return true;
}
bool adopted_identity(const VirtualMachine& vm,Snapshot& s,std::string& error)
{
    std::string body,configured;vm.to_xml(body);ObjectXML xml(body);
    Nebula::instance().get_configuration_attribute("ONE_DRS_INSTALLATION_UUID",configured);
    for(auto item:std::vector<std::pair<const char*,std::string*>>{
        {"LAYERSENTRY_ADOPTION_REALM_UUID",&s.realm},{"LAYERSENTRY_RESOURCE_ID",&s.resource},
        {"LAYERSENTRY_TENANT_HASH",&s.tenant},{"LAYERSENTRY_ADOPTION_GRANT_SHA256",&s.grant}})
    {
        const auto path=std::string("/VM/USER_TEMPLATE/")+item.first;
        if(xml.count_nodes(path)!=1||xml.count_nodes(path+"/*")!=0||
           xml.count_nodes(std::string("/VM/TEMPLATE/")+item.first)!=0||
           xml.xpath(*item.second,path.c_str(),"")!=0)
        {error="Native move requires one actual adopted identity";return false;}
    }
    if(!uuid(configured)||s.realm!=configured||!identifier(s.resource)||!sha(s.grant)||
       s.tenant.size()!=16||s.tenant.find_first_not_of("0123456789abcdef")!=std::string::npos||
       vm.get_uid()<=0||vm.get_gid()<=0)
    {error="Native adopted VM realm, owner or resource identity is invalid";return false;}
    return true;
}
bool target_lineage(const Record& r,const VirtualMachine& vm)
{
    return vm.hasHistory()&&vm.get_oid()==r.snapshot.vm_id&&
        vm.get_hid()==r.snapshot.target&&vm.get_cid()==r.snapshot.cluster&&
        vm.get_ds_id()==r.snapshot.datastore&&
        static_cast<long long>(vm.history_sequence())==static_cast<long long>(r.snapshot.sequence)+1&&
        vm.plan_id()==r.snapshot.cluster&&vm.action_id()==0&&
        vm.plan_action_generation()==r.generation;
}
bool settled(const Record& r,const VirtualMachine& vm)
{
    return target_lineage(r,vm)&&vm.get_state()==VirtualMachine::ACTIVE&&
        vm.get_lcm_state()==VirtualMachine::RUNNING&&vm.is_history_open()&&
        vm.hasPreviousHistory()&&!vm.driver_request_pending()&&
        !vm.capacity_admission_pending()&&!vm.cleanup_pending()&&!vm.is_previous_history_open();
}
bool completed_plan(const Record& r,const Plan* plan)
{
    return plan&&plan->generation()==r.generation&&plan->explicit_move_nonce()==r.request.nonce&&
        plan->cid()==r.snapshot.cluster&&plan->checked_execution()&&plan->state()==PlanState::DONE&&plan->actions().size()==1&&
        plan->actions().front().state()==PlanState::DONE&&plan->actions().front().id()==0&&
        plan->actions().front().vm_id()==r.snapshot.vm_id&&plan->actions().front().host_id()==r.snapshot.target&&
        plan->actions().front().ds_id()==r.snapshot.datastore&&plan->actions().front().operation()=="migrate";
}
std::string completion_proof(const Record& r,const VirtualMachine& vm,const Plan& plan,const std::string& token)
{
    std::string material, evidence, error;
    Snapshot identity;
    if(!settled(r,vm)||!completed_plan(r,&plan)||!vm_digest(vm,material)||!sha(token)||
       !adopted_identity(vm,identity,error)||identity.realm!=r.snapshot.realm||
       identity.resource!=r.snapshot.resource||identity.tenant!=r.snapshot.tenant||
       identity.grant!=r.snapshot.grant||vm.get_uid()!=r.snapshot.uid||vm.get_gid()!=r.snapshot.gid||
       !one_drs_admission::completed_move_evidence(vm,plan,r.snapshot.source,r.snapshot.sequence,token,evidence))
        return "";
    std::ostringstream proof;
    for(const auto& value:{std::string("one-drs-terminal-completion-v2"),r.request.nonce,r.snapshot.sha,
                          r.request_sha,r.generation,material,plan.sha256(),token,evidence})
        one_drs_eligibility::field(proof,value);
    return one_util::sha256_digest(proof.str());
}
bool observed_terminal(const Record& r,const VirtualMachine& vm,const Plan* plan,const std::string& token)
{
    return r.phase=="SETTLED"||r.phase=="REJECTED"||r.phase=="PHYSICALLY_CLOSED"||
        (plan&&(r.phase=="DISPATCHING"||r.phase=="DISPATCHED"||r.phase=="UNKNOWN")&&
         sha(completion_proof(r,vm,*plan,token)));
}
void block(Snapshot& s,const std::string& code,const std::string& detail)
{s.blocks.push_back({"",code,detail.empty()?"Native safety evidence is unavailable":detail.substr(0,2048)});}
bool waiver_policy(Cluster& cluster,int& maximum)
{
    maximum=0;const auto policy=cluster.get_template_attribute("ONE_DRS");
    if(!policy)return false;
    auto enabled=one_util::trim(policy->vector_value("ALLOW_PLACEMENT_OVERRIDE"));one_util::toupper(enabled);
    if(enabled!="YES"||
       policy->vector_value("MAX_PLACEMENT_OVERRIDE_SECONDS",maximum)!=0||maximum<1||maximum>3600)return false;
    return true;
}
bool compatibility_proof(const VirtualMachine& vm,const Host& source,const Host& target,
                         const std::string& realm,bool live,std::string& proof,std::string& error)
{
    one_drs_move_cpu::Request request;
    std::string body,opening,closing;vm.to_xml(body);ObjectXML xml(body);
    if(!one_drs_admission::read_only_snapshot_token(opening)||
       xml.count_nodes("/VM/TEMPLATE/OS/UUID")!=1||xml.count_nodes("/VM/TEMPLATE/OS/UUID/*")!=0||
       xml.xpath(request.vm_uuid,"/VM/TEMPLATE/OS/UUID","")!=0)
    {error="Move compatibility requires the exact native VM OS UUID and material owner";return false;}
    request.vm_id=vm.get_oid();request.source_id=source.get_oid();request.target_id=target.get_oid();request.live=live;
    request.challenge=new_nonce();request.realm=realm;request.deploy_id=vm.get_deploy_id();
    request.domain_name="one-"+std::to_string(vm.get_oid());request.source=source.get_name();request.target=target.get_name();
    auto owner=Nebula::instance().get_upool()->get_ro(vm.get_uid());
    if(!owner||!owner->isEnabled()){error="Native VM network owner is unavailable";return false;}
    const auto network_reader=[&](int id,std::string& network_xml)
    {
        auto net=Nebula::instance().get_vnpool()->get_ro(id);
        if(!net||net->get_state()!=VirtualNetwork::READY||net->get_lock_state()!=PoolObjectSQL::ST_NONE||
           !net->get_cluster_ids().count(vm.get_cid())||net->is_outdated(vm.get_oid())||net->is_updating(vm.get_oid()))return false;
        PoolObjectAuth permissions;net->get_permissions(permissions);
        AuthRequest auth(vm.get_uid(),owner->get_groups());auth.add_auth(AuthRequest::USE,permissions);
        if(UserPool::authorize(auth)!=0)return false;
        net->to_xml_extended(network_xml,{vm.get_oid()},{},{});return true;
    };
    if(!one_drs_move_cpu::bind_nics(body,vm.get_cid(),network_reader,request,error)||
       !one_drs_move_cpu::observe(request,proof,error)||
       !one_drs_admission::read_only_snapshot_token(closing)||opening!=closing)
    {if(error.empty())error="Native VM/network material changed during compatibility observation";return false;}
    return true;
}
bool collect(int vid,int target,bool live,const RequestAttributes& att,Pending& out,std::string& error,
             bool collect_compatibility=true)
{
    auto& nd=Nebula::instance();
    if(vid<0||target<0||!one_drs_admission::read_only_snapshot_token(out.token))
    {error="Native coherent move snapshot is unavailable";return false;}
    auto vm=nd.get_vmpool()->get_ro(vid);
    auto destination=nd.get_hpool()->get_ro(target);
    if(!vm||!destination||!vm->hasHistory())
    {error="Native move VM, source history or target is unavailable";return false;}
    auto& s=out.snapshot;
    if(!adopted_identity(*vm,s,error)||!authorized(*vm,AuthRequest::MANAGE,att,error)||
       !authorized(*destination,AuthRequest::MANAGE,att,error))return false;
    s.vm_id=vid;s.uid=vm->get_uid();s.gid=vm->get_gid();s.source=vm->get_hid();
    s.target=target;s.cluster=vm->get_cid();s.datastore=vm->get_ds_id();
    s.sequence=vm->history_sequence();s.state=vm->get_state();s.lcm=vm->get_lcm_state();s.live=live;
    if(s.source<0||s.cluster<0||s.datastore<0||s.sequence<0||s.sequence==INT_MAX||!vm_digest(*vm,s.vm_sha))
    {error="Native source custody is incomplete";return false;}
    auto source=nd.get_hpool()->get_ro(s.source);
    auto cluster=nd.get_clpool()->get_ro(s.cluster);
    auto datastore=nd.get_dspool()->get_ro(s.datastore);
    auto plan=nd.get_planpool()->get_ro(s.cluster);
    if(!source||!cluster||!datastore||!plan||!authorized(*datastore,AuthRequest::USE,att,error))
    {error="Native source, policy, datastore or plan custody is unavailable";return false;}
    out.policy=cluster->template_sha256();out.base_plan=plan->sha256();
    out.caller_uid=att.uid;out.caller_gid=att.gid;
    if(plan->generating()||plan->state()==PlanState::APPLYING)
        block(s,"NATIVE_PLAN_BUSY","A native plan already owns this cluster");
    {
        Journal journal(vid);const auto previous=journal.unresolved();
        if(!journal.ready()||(previous&&!observed_terminal(*previous,*vm,plan.get(),out.token)))
            block(s,"NATIVE_MOVE_UNRESOLVED","The original native move must be reconciled before another mutation");
    }
    {
        one_drs_operator::Journal journal;
        if(!journal.ready()||!journal.idle(vid,vm->vmgroup_id()))
            block(s,"NATIVE_MEMBERSHIP_UNRESOLVED","Native membership publication requires reconciliation");
    }
    std::string detail;
    if(!cluster->recommendations_qualified(detail))block(s,"NATIVE_POLICY_UNQUALIFIED",detail);
    // One common managed-migration guard owns the RUNNING state, host
    // accounting and continuous-state custody decision. No crash-only
    // security profile is consulted by this ordinary move preflight.
    if(!vm->checked_migration_supported(target,s.cluster,s.datastore,detail)||vm->is_resched()||
       !vm->is_history_open()||vm->get_lock_state()!=PoolObjectSQL::ST_NONE)
        block(s,"VM_STATE_UNSUPPORTED",detail);
    std::string blocked;vm->get_user_template_attribute("ONEDRS_BLOCKED",blocked);one_util::toupper(blocked);
    if(blocked=="YES"||blocked=="TRUE"||blocked=="1")block(s,"VM_BLOCKED","Native OneDRS exclusion is active");
    if(source->get_state()!=Host::MONITORED||source->get_cluster_id()!=s.cluster||
       destination->get_state()!=Host::MONITORED||destination->get_cluster_id()!=s.cluster||s.source==target)
        block(s,"HOST_UNAVAILABLE","Source and distinct destination must be monitored in the exact native cluster");
    if(datastore->get_type()!=Datastore::SYSTEM_DS||!datastore->is_shared()||
       !datastore->is_enabled()||!datastore->is_monitored()||!datastore->get_cluster_ids().count(s.cluster))
        block(s,"STORAGE_UNSUPPORTED","Move requires the same enabled monitored shared system datastore");
    if(destination->get_vm_ids().count(vid))block(s,"CAPACITY_PENDING","Target already accounts for this native VM");
    HostShareCapacity capacity;vm->get_capacity(capacity);
    if(!destination->test_capacity(capacity,detail,true))block(s,"CAPACITY_BLOCKED",detail);
    std::unique_ptr<VMGroup> group;
    if(auto member=vm->get_template_attribute("VMGROUP"))
    {
        int gid=-1,limit=-1;
        if(member->vector_value("VMGROUP_ID",gid)!=0||!(group=nd.get_vmgrouppool()->get_ro(gid))||
           nd.get_vmgrouppool()->migration_limit(s.cluster,limit,detail)!=0)
            block(s,"GROUP_IDENTITY_UNAVAILABLE","Native group membership or disruption budget is unavailable");
        else
        {
            out.group_sha=group->placement_sha256();
            std::vector<VMGroup::PlacementViolation> findings;
            if(group->check_placement(vid,target,member->vector_value("ROLE"),detail,limit,true,nullptr,&findings)!=0)
                block(s,"GROUP_ADMISSION_BLOCKED",detail);
            else
            {
                std::map<std::string,Finding> unique;
                for(const auto& finding:findings)
                {
                    const auto id=violation_id(*group,vid,target,finding.code,finding.peer_vm_id);
                    unique.emplace(id,Finding{id,finding.code,"Native group "+std::to_string(gid)+
                        " placement constraint"+(finding.peer_vm_id<0?"":(" against VM "+std::to_string(finding.peer_vm_id)))});
                }
                for(auto& item:unique)s.violations.push_back(std::move(item.second));
            }
        }
    }
    out.eligibility=one_drs_eligibility::identity(*vm,*destination,*cluster,false,group.get());
    if(!one_drs_eligibility::validate(*vm,*destination,*cluster,out.eligibility,false,detail,nullptr,group.get()))
        block(s,"NATIVE_REQUIREMENTS_BLOCKED",detail);
    if(!s.violations.empty())
    {
        int maximum=0;
        if(!waiver_policy(*cluster,maximum))block(s,"PLACEMENT_OVERRIDE_DISABLED","Native protected placement override policy is disabled or invalid");
        if(!authorized(*cluster,AuthRequest::ADMIN,att,detail))
            block(s,"PLACEMENT_OVERRIDE_AUTHORITY","A placement exception requires current native cluster administrator authority");
    }
    if(collect_compatibility&&s.blocks.empty()&&!compatibility_proof(*vm,*source,*destination,s.realm,live,out.compatibility_proof_sha,detail))
        block(s,"NATIVE_CPU_NETWORK_COMPATIBILITY_UNPROVEN",detail);
    std::string closing;
    if(!one_drs_admission::read_only_snapshot_token(closing)||closing!=out.token)
    {error="Native material changed during move preflight";return false;}
    return true;
}
void prune()
{
    const auto now=Clock::now();
    for(auto it=cache.begin();it!=cache.end();)
        if(now-it->second->created>std::chrono::seconds(PREFLIGHT_TTL_SECONDS+35))it=cache.erase(it);
        else ++it;
}
bool same_actor(const Pending& pending,const RequestAttributes& att)
{return pending.caller_uid==att.uid&&pending.caller_gid==att.gid;}
bool current_record(const Record& r,const Plan& plan,const PlanAction& action)
{
    auto& nd=Nebula::instance();auto raft=nd.get_raftm();
    return plan.explicit_move_nonce()==r.request.nonce&&plan.generation()==r.generation&&
        plan.cid()==r.snapshot.cluster&&plan.checked_execution()&&plan.actions().size()==1&&
        action.id()==0&&action.vm_id()==r.snapshot.vm_id&&action.host_id()==r.snapshot.target&&
        action.ds_id()==r.snapshot.datastore&&action.operation()=="migrate"&&
        r.instance==nd.get_planm()->request_instance()&&raft&&
        (raft->is_leader()||raft->is_solo())&&r.term==raft->get_term();
}
bool reject_before_claim(int vid,const std::string& expected,const MoveRequest& request,
                         const RequestAttributes& att,const std::string& code,
                         bool& rejected,std::string& error)
{
    rejected=false;
    auto& nd=Nebula::instance();auto raft=nd.get_raftm();auto vm=nd.get_vmpool()->get_ro(vid);
    Snapshot identity;std::string detail;
    if(!raft||(!raft->is_leader()&&!raft->is_solo())||!vm||!adopted_identity(*vm,identity,detail)||
       !authorized(*vm,AuthRequest::MANAGE,att,detail)||identity.resource!=request.resource||identity.tenant!=request.tenant)
    {error="Native request authority changed; no refusal receipt can be asserted";return false;}
    Refusal refusal;refusal.vm_id=vid;refusal.caller_uid=att.uid;refusal.caller_gid=att.gid;
    refusal.request=request;refusal.snapshot_sha=expected;refusal.realm=identity.realm;
    refusal.request_sha=one_util::sha256_digest(request.to_xml());refusal.code=code;
    refusal.refused_at=static_cast<long long>(time(nullptr));refusal.proof=refusal.proof_sha();
    Journal journal(vid);
    // The same durable owner permanently consumes this nonce. If any original
    // claim exists or persistence is uncertain, never emit a no-effect result.
    if(!journal.refuse(refusal,detail)){error=detail;return false;}
    rejected=true;error="Native move refused before claim; reconcile the original durable nonce";return false;
}
}

std::string violation_id(const VMGroup& group,int vid,int target,const std::string& code,int peer)
{
    std::ostringstream out;
    one_drs_eligibility::field(out,std::string("one-drs-placement-constraint-v1"));
    one_drs_eligibility::field(out,group.get_oid());
    one_drs_eligibility::field(out,group.placement_sha256());
    one_drs_eligibility::field(out,vid);one_drs_eligibility::field(out,target);
    one_drs_eligibility::field(out,code);one_drs_eligibility::field(out,peer);
    return one_util::sha256_digest(out.str());
}

bool idle(int vid)
{
    Journal journal(vid);
    return journal.ready()&&journal.idle();
}

bool settle_completed(const Plan& plan,std::string& error)
{
    if(plan.explicit_move_nonce().empty())return true;
    if(plan.actions().size()!=1){error="Explicit native completion plan is malformed";return false;}
    std::string token,closing;
    if(!one_drs_admission::read_only_snapshot_token(token))return false;
    auto vm=Nebula::instance().get_vmpool()->get_ro(plan.actions().front().vm_id());
    if(!one_drs_admission::read_only_snapshot_token(closing)||closing!=token)return false;
    Journal journal(plan.actions().front().vm_id());const auto record=journal.find(plan.explicit_move_nonce());
    if(!journal.ready()||!record||record->generation!=plan.generation()||record->snapshot.cluster!=plan.cid())
    {error="Original native completion lineage is unavailable";return false;}
    if(record->phase=="SETTLED"||record->phase=="REJECTED"||record->phase=="PHYSICALLY_CLOSED")return true;
    const auto proof=vm?completion_proof(*record,*vm,plan,token):"";
    if(!sha(proof)||(record->phase!="DISPATCHING"&&record->phase!="DISPATCHED"&&record->phase!="UNKNOWN"))
    {error="Original native move is not proven terminal; its plan must be retained";return false;}
    one_drs_admission::SnapshotGuard material(token);
    if(!material.ready()){error="Native terminal evidence changed";return false;}
    return journal.transition(record->request.nonce,record->phase,"SETTLED",true,"",error,proof);
}

namespace
{
bool undispatched(const Record& r)
{
    return !r.exercised && (r.phase == "PREPARED" || r.phase == "AUTHORIZED" ||
        r.phase == "DISPATCH_PENDING" || r.phase == "API_REFUSED");
}

bool reconcile_one_undispatched(int vid, std::string& error)
{
    auto& nd = Nebula::instance();
    // The same process-local per-VM owner used by checked() prevents
    // cancelling PREPARED while original publication is still in progress.
    CheckedAdmission ownership(vid);
    if (!ownership.acquired()) return false;
    Record candidate;
    {
        Journal journal(vid);
        const auto original = journal.unresolved();
        if (!journal.ready() || !original || !undispatched(*original)) return false;
        candidate = *original;
    }
    // Existing order: plan -> VM -> journal -> low material guard. Never
    // take a mutable native object lock while holding a journal/material guard.
    auto plan = nd.get_planpool()->get(candidate.snapshot.cluster);
    if (!plan) { error = "Original cluster plan row is unavailable"; return false; }
    auto vm = nd.get_vmpool()->get(vid);
    if (!vm) { error = "Original source VM is unavailable"; return false; }
    std::string token, closing, vm_sha, source_xml, target_xml;
    if (!one_drs_admission::read_only_snapshot_token(token) ||
        !vm_digest(*vm, vm_sha) || vm_sha != candidate.snapshot.vm_sha ||
        !vm->hasHistory() || !vm->is_history_open() || vm->is_previous_history_open() ||
        vm->get_lock_state() != PoolObjectSQL::ST_NONE ||
        vm->get_state() != VirtualMachine::ACTIVE || vm->get_lcm_state() != VirtualMachine::RUNNING ||
        vm->driver_request_pending() || vm->capacity_admission_pending() || vm->cleanup_pending() ||
        vm->is_resched() || vm->history_sequence() != candidate.snapshot.sequence ||
        vm->get_hid() != candidate.snapshot.source || vm->get_cid() != candidate.snapshot.cluster ||
        vm->get_ds_id() != candidate.snapshot.datastore || vm->get_uid() != candidate.snapshot.uid ||
        vm->get_gid() != candidate.snapshot.gid)
    { error = "Original reviewed source has changed; retain move custody"; return false; }
    Snapshot identity;
    if (!adopted_identity(*vm, identity, error) || identity.realm != candidate.snapshot.realm ||
        identity.resource != candidate.snapshot.resource || identity.tenant != candidate.snapshot.tenant ||
        identity.grant != candidate.snapshot.grant) return false;
    auto source = nd.get_hpool()->get_ro(candidate.snapshot.source);
    auto target = nd.get_hpool()->get_ro(candidate.snapshot.target);
    if (!source || !target || source->get_cluster_id() != candidate.snapshot.cluster ||
        target->get_cluster_id() != candidate.snapshot.cluster ||
        !source->get_vm_ids().count(vid) || target->get_vm_ids().count(vid))
    { error = "Original source or destination capacity membership is unresolved"; return false; }
    source->to_xml(source_xml); target->to_xml(target_xml);
    if (!one_drs_admission::read_only_snapshot_token(closing) || closing != token)
        return false;
    Journal journal(vid);
    const auto original = journal.find(candidate.request.nonce);
    if (!journal.ready() || !original || !undispatched(*original) ||
        original->to_xml() != candidate.to_xml()) return false;
    one_drs_admission::SnapshotGuard material(token);
    if (!material.ready()) return false;
    auto raft = nd.get_raftm();
    if (!raft || (!raft->is_leader() && !raft->is_solo())) return false;
    const auto term = raft->get_term();
    const auto now = static_cast<long long>(time(nullptr));
    const bool same_generation = plan->generation() == candidate.generation;
    const bool same_nonce = plan->explicit_move_nonce() == candidate.request.nonce;
    if (same_generation != same_nonce)
    { error = "Original plan generation and nonce disagree"; return false; }
    one_drs_admission::Context context;
    context.plan_id = candidate.snapshot.cluster; context.action_id = 0;
    context.generation = candidate.generation; context.vm_id = vid;
    context.source_host_id = candidate.snapshot.source; context.target_host_id = candidate.snapshot.target;
    context.datastore_id = candidate.snapshot.datastore; context.operation = "migrate";
    context.transition = one_drs_admission::Transition::CLEANUP;
    if (same_generation)
    {
        if (!plan->checked_execution() || plan->actions().size() != 1)
        { error = "Original explicit plan shape is invalid"; return false; }
        const auto& action = plan->actions().front();
        if (action.id() != 0 || action.vm_id() != vid ||
            action.host_id() != candidate.snapshot.target ||
            action.ds_id() != candidate.snapshot.datastore || action.operation() != "migrate" ||
            plan->state() == PlanState::DONE || action.state() == PlanState::DONE)
        { error = "Original plan contradicts its no-dispatch phase"; return false; }
        const bool still_executable = candidate.phase == "AUTHORIZED" &&
            candidate.instance == nd.get_planm()->request_instance() && candidate.term == term &&
            now > 0 && now < candidate.snapshot.expires_at &&
            (candidate.request.waive.empty() || now < candidate.request.expires_at) &&
            plan->state() == PlanState::APPLYING && action.state() == PlanState::READY;
        if (still_executable) return false;
    }
    const int checked = one_drs_admission::retire_undispatched_move(*vm, context,
        candidate.snapshot.sequence, vm_sha, false, error);
    if (checked != one_drs_admission::OK && checked != one_drs_admission::UNPROTECTED) return false;
    if (same_generation)
    {
        const auto& action = plan->actions().front();
        // Retire the exact plan first, after proving the canonical source,
        // next-History absence and matching unused reserve. A crash before journal publication
        // leaves its PREPARED/AUTHORIZED record, so this is replayable.
        if (action.state() == PlanState::READY)
        {
            auto ready = plan->get_next_action();
            if (!ready || ready->id() != 0) return false;
            ready->state(PlanState::ERROR);
            ready->timestamp(time(nullptr));
        }
        else if (action.state() != PlanState::ERROR &&
                 !plan->action_finished(0, PlanState::ERROR))
        { error = "Original unused plan cannot be marked failed"; return false; }
        plan->check_completed();
        if (plan->state() != PlanState::ERROR || nd.get_planpool()->update(plan.get()) != 0)
        { error = "Original unused plan failure is not durable"; return false; }
    }
    const int retired = one_drs_admission::retire_undispatched_move(*vm, context,
        candidate.snapshot.sequence, vm_sha, true, error);
    if (retired != one_drs_admission::OK && retired != one_drs_admission::UNPROTECTED) return false;
    std::string terminal_token;
    if (!one_drs_admission::read_only_snapshot_token(terminal_token) ||
        raft->get_term() != term || (!raft->is_leader() && !raft->is_solo())) return false;
    std::ostringstream proof;
    for (const auto& value : {std::string("one-drs-undispatched-original-v1"), candidate.request.nonce,
        candidate.request_sha, candidate.snapshot.sha, candidate.generation, candidate.instance,
        std::to_string(candidate.term), candidate.phase, vm_sha, one_util::sha256_digest(source_xml),
        one_util::sha256_digest(target_xml), plan->sha256(), terminal_token})
        one_drs_eligibility::field(proof, value);
    return journal.transition(candidate.request.nonce, candidate.phase, "REJECTED", false,
        one_util::sha256_digest(proof.str()), error);
}
}

void reconcile_undispatched()
{
    static std::mutex scan_guard;
    static int cursor = -1;
    std::unique_lock<std::mutex> scan(scan_guard, std::try_to_lock);
    if (!scan.owns_lock()) return;
    std::string token;
    if (!one_drs_admission::read_only_snapshot_token(token)) return;
    auto& nd = Nebula::instance();
    std::vector<int> ids;
    if (nd.get_vmpool()->search(ids, "state <> 6 AND oid > " + std::to_string(cursor) +
            " ORDER BY oid LIMIT 64") != 0 || ids.size() > 64) return;
    if (ids.empty()) { cursor = -1; return; }
    const auto deadline = Clock::now() + std::chrono::seconds(1);
    for (int vid : ids)
    {
        if (Clock::now() >= deadline) break;
        if (vid <= cursor) { cursor = -1; return; }
        cursor = vid;
        std::string error;
        if (!reconcile_one_undispatched(vid, error) && !error.empty())
            NebulaLog::info("PLM", "Original undispatched move remains held for VM " +
                std::to_string(vid) + ": " + error);
    }
}

bool preflight(int vid,int target,bool live,const RequestAttributes& att,
               std::string& response,std::string& error)
{
    auto pending=std::make_shared<Pending>();
    if(!collect(vid,target,live,att,*pending,error))return false;
    pending->created=Clock::now();
    pending->nonce=new_nonce();
    if(!sha(pending->nonce)){error="Native preflight nonce allocation failed";return false;}
    {
        std::lock_guard<std::mutex> lock(cache_mutex);prune();
        if(cache.size()>=CACHE_LIMIT){error="Native bounded preflight cache is full";return false;}
        cache.emplace(pending->nonce,pending);
    }
    if(pending->snapshot.blocks.empty())
    {
        Nebula::instance().get_sm()->trigger_explicit_move(pending->snapshot.cluster,vid,target,live,
                                                          pending->nonce,pending->policy);
        std::unique_lock<std::mutex> lock(cache_mutex);
        if(!cache_changed.wait_until(lock,pending->created+std::chrono::seconds(30),[&]{return pending->done;}))
        {cache.erase(pending->nonce);error="Native fixed-target proof timed out; no plan was published";return false;}
        if(!pending->error.empty())block(pending->snapshot,"NATIVE_PROTECTION_OR_INPUT_BLOCKED",pending->error);
    }
    std::string current;
    if(!one_drs_admission::read_only_snapshot_token(current)||current!=pending->token)
    {std::lock_guard<std::mutex> lock(cache_mutex);cache.erase(pending->nonce);error="Native snapshot changed before preflight completed";return false;}
    {
        std::lock_guard<std::mutex> lock(cache_mutex);
        pending->completed=Clock::now();pending->done=true;
        pending->snapshot.expires_at=static_cast<long long>(time(nullptr))+PREFLIGHT_TTL_SECONDS;
        std::ostringstream binding;
        for(const auto& value:{std::string(CAPABILITY),pending->nonce,pending->token,pending->base_plan,
                              pending->input_sha,pending->plan_xml,pending->group_sha,pending->compatibility_proof_sha,pending->snapshot.to_xml(),
                              std::to_string(att.uid),std::to_string(att.gid)})
            one_drs_eligibility::field(binding,value);
        pending->snapshot.sha=one_util::sha256_digest(binding.str());
        response=pending->snapshot.to_xml();
    }
    return true;
}

void scheduler_failed(const std::string& nonce,const std::string& error)
{
    std::lock_guard<std::mutex> lock(cache_mutex);const auto found=cache.find(nonce);
    if(found==cache.end()||found->second->done)return;
    found->second->error=error.substr(0,512);found->second->done=true;cache_changed.notify_all();
}
bool scheduler_input(const std::string& nonce,const std::string& input,std::string& error)
{
    std::string token;
    if(!one_drs_admission::read_only_snapshot_token(token))
    {error="Native fixed-move capture authority is unavailable";return false;}
    std::lock_guard<std::mutex> lock(cache_mutex);const auto found=cache.find(nonce);
    if(found==cache.end()||found->second->done||token!=found->second->token||input.size()>32*1024*1024)
    {error="Native fixed-move capture expired or changed";return false;}
    found->second->input_sha=one_util::sha256_digest(input);return true;
}
bool scheduler_response(const std::string& payload,int cid)
{
    if(payload.find("ONEDRS_FIXED_MOVE_NONCE")==std::string::npos)return false;
    ObjectXML xml;std::string nonce;
    if(payload.size()>8*1024*1024||payload.find("<!")!=std::string::npos||xml.update_from_str(payload)!=0||
       xml.count_nodes("/PLAN/ONEDRS_FIXED_MOVE_NONCE")!=1||
       xml.xpath(nonce,"/PLAN/ONEDRS_FIXED_MOVE_NONCE","")!=0||!sha(nonce))return true;
    std::shared_ptr<Pending> pending;
    {
        std::lock_guard<std::mutex> lock(cache_mutex);const auto found=cache.find(nonce);
        if(found==cache.end()||found->second->done)return true;
        pending=found->second;
    }
    Plan proposed;std::string error,token;
    const auto& s=pending->snapshot;
    if(proposed.from_xml(payload)!=0||proposed.cid()!=cid||cid!=s.cluster||
       proposed.response_nonce()!=nonce||proposed.template_sha256()!=pending->policy||
       !proposed.response_error().empty()||proposed.actions().size()!=1||
       !proposed.explicit_move_nonce().empty()||!proposed.admission_proof().present()||
       proposed.admission_proof().input.input_sha256!=pending->input_sha)
        error="Native fixed-target outcome or unchanged protection proof was refused";
    else
    {
        const auto& action=proposed.actions().front();
        if(action.vm_id()!=s.vm_id||action.host_id()!=s.target||action.ds_id()!=s.datastore||
           action.operation()!="migrate"||action.eligibility_sha256()!=pending->eligibility||!action.nics().empty()||
           one_drs_admission::accept_response("OPTIMIZE",cid,proposed.admission_proof(),
               one_drs_admission::outcome_sha256(proposed),error)!=one_drs_admission::OK||
           !one_drs_admission::read_only_snapshot_token(token)||token!=pending->token)
        {if(error.empty())error="Native fixed-target response differs from its original material snapshot";}
        else if(!proposed.renew_generation())error="Native plan generation allocation failed";
        else proposed.state(PlanState::READY);
    }
    {
        std::lock_guard<std::mutex> lock(cache_mutex);const auto found=cache.find(nonce);
        if(found==cache.end()||found->second.get()!=pending.get()||pending->done)return true;
        pending->error=error.substr(0,512);
        if(error.empty())pending->plan_xml=proposed.to_xml();
        pending->done=true;cache_changed.notify_all();
    }
    return true;
}

bool checked(int vid,const std::string& expected,const std::string& raw,
             const RequestAttributes& att,std::string& error,bool& rejected_before_claim)
{
    rejected_before_claim=false;
    MoveRequest request;
    if(vid<0||!sha(expected)||!request.from_xml(raw,error))return false;
    CheckedAdmission admission(vid);
    if(!admission.acquired())
    {
        error="Native move admission is already in progress; reconcile the original durable nonce";
        return false;
    }
    std::shared_ptr<Pending> pending;
    std::string refusal_code="CACHE_UNAVAILABLE";
    {
        std::lock_guard<std::mutex> lock(cache_mutex);prune();
        for(auto it=cache.begin();it!=cache.end();++it)
        {
            const auto& p=it->second;
            if(p->snapshot.sha!=expected)continue;
            if(!same_actor(*p,att)||p->snapshot.vm_id!=vid||
               p->snapshot.target!=request.target||p->snapshot.live!=request.live||
               p->snapshot.resource!=request.resource||p->snapshot.tenant!=request.tenant||
               p->snapshot.violation_ids()!=request.waive)
            {error="Native preflight does not belong to this exact request";return false;}
            if(!p->done||p->consumed||!p->snapshot.blocks.empty()||p->plan_xml.empty()||
               time(nullptr)>=p->snapshot.expires_at||Clock::now()-p->completed>=std::chrono::seconds(PREFLIGHT_TTL_SECONDS))
            {refusal_code="STALE_REVIEW";break;}
            pending=p;p->consumed=true;cache.erase(it);break;
        }
    }
    if(!pending)return reject_before_claim(vid,expected,request,att,refusal_code,rejected_before_claim,error);
    // Fresh native authority and object checks. No implicit replan or replacement
    // proof is allowed: every captured material token must still be exact.
    Pending current;
    if(!collect(vid,request.target,request.live,att,current,error,false)||!current.snapshot.blocks.empty()||
       current.token!=pending->token||current.policy!=pending->policy||current.base_plan!=pending->base_plan||
       current.snapshot.vm_sha!=pending->snapshot.vm_sha||current.eligibility!=pending->eligibility||
       current.snapshot.violation_ids()!=request.waive||!sha(pending->compatibility_proof_sha))
        return reject_before_claim(vid,expected,request,att,"STALE_REVIEW",rejected_before_claim,error);
    if(!request.waive.empty())
    {
        auto cluster=Nebula::instance().get_clpool()->get_ro(current.snapshot.cluster);int maximum=0;
        const auto now=static_cast<long long>(time(nullptr));
        if(!cluster||!waiver_policy(*cluster,maximum)||request.expires_at<=now||
           request.expires_at-now>maximum||request.expires_at-now>3600||
           !authorized(*cluster,AuthRequest::ADMIN,att,error))
            return reject_before_claim(vid,expected,request,att,"STALE_REVIEW",rejected_before_claim,error);
    }
    Plan proposed;
    if(proposed.from_xml(pending->plan_xml)!=0||proposed.actions().size()!=1||!sha(proposed.generation()))
        return reject_before_claim(vid,expected,request,att,"STALE_REVIEW",rejected_before_claim,error);
    Record record;record.snapshot=pending->snapshot;record.request=request;
    record.request_sha=one_util::sha256_digest(request.to_xml());record.caller_uid=att.uid;record.caller_gid=att.gid;
    record.generation=proposed.generation();record.instance=Nebula::instance().get_planm()->request_instance();
    record.group_sha=pending->group_sha;record.compatibility_proof_sha=pending->compatibility_proof_sha;
    auto raft=Nebula::instance().get_raftm();
    if(!raft||(!raft->is_leader()&&!raft->is_solo())){error="Native move leader changed";return false;}
    record.term=raft->get_term();
    return Nebula::instance().get_planm()->start_explicit_move(record,pending->token,pending->base_plan,
                                                              pending->plan_xml,error)==0;
}

bool publish_authority(const Record& record,const std::string& token,const std::string& base,
                       Plan& current,const Plan& proposed,std::string& error)
{
    if(current.sha256()!=base||current.state()==PlanState::APPLYING||current.generating()||
       proposed.generation()!=record.generation||proposed.actions().size()!=1)
    {error="Native plan changed before move authorization";return false;}
    auto vm=Nebula::instance().get_vmpool()->get_ro(record.snapshot.vm_id);
    std::string actual;
    if(!vm||!vm_digest(*vm,actual)||actual!=record.snapshot.vm_sha)
    {error="Native VM changed before move authorization";return false;}
    Journal journal(record.snapshot.vm_id);
    one_drs_admission::SnapshotGuard material(token);
    if(!journal.ready()||!material.ready())
    {error="Native move journal or coherent material authority changed";return false;}
    if(const auto previous=journal.unresolved())
    {
        const auto proof=completion_proof(*previous,*vm,current,token);
        if((previous->phase!="DISPATCHING"&&previous->phase!="DISPATCHED"&&previous->phase!="UNKNOWN")||!sha(proof)||
           !completed_plan(*previous,&current)||
           !journal.transition(previous->request.nonce,previous->phase,"SETTLED",true,"",error,proof))
        {if(error.empty())error="Original native move remains unresolved";return false;}
    }
    if(!journal.prepare(record,error))return false;
    if(current.from_xml(proposed.to_xml())!=0||
       !current.start_explicit_move(record.request.nonce,record.request.live,error))
    {error="Native explicit plan could not be initialized; original claim retained";return false;}
    const int admission=one_drs_admission::acquire_plan(current,error);
    if(admission!=one_drs_admission::OK&&admission!=one_drs_admission::UNPROTECTED)return false;
    if(Nebula::instance().get_planpool()->update(&current)!=0)
    {
        if(admission==one_drs_admission::OK)
        {std::string ignored;one_drs_admission::finish_plan(current.cid(),current.generation(),false,ignored);}
        error="Native explicit plan persistence is unresolved; original claim retained";return false;
    }
    // PREPARED plans cannot run. Only this original checked owner can authorize
    // the already persisted exact one-action plan. An uncertain write is not retried.
    return journal.transition(record.request.nonce,"PREPARED","AUTHORIZED",false,"",error);
}

bool action_authority(const Plan& plan,const PlanAction& action,bool& live,std::string& error)
{
    if(plan.explicit_move_nonce().empty())
    {
        if(!idle(action.vm_id())){error="An unresolved native explicit move owns this VM";return false;}
        return true;
    }
    Journal journal(action.vm_id());const auto record=journal.find(plan.explicit_move_nonce());
    const auto now=static_cast<long long>(time(nullptr));
    if(!journal.ready()||!record||!current_record(*record,plan,action)||record->phase!="AUTHORIZED"||
       now>=record->snapshot.expires_at||(!record->request.waive.empty()&&now>=record->request.expires_at))
    {error="Original native move authorization is unavailable, expired, consumed or belongs to another owner";return false;}
    live=record->request.live;return true;
}
bool action_dispatch(const Plan& plan,const PlanAction& action,std::string& error)
{
    if(plan.explicit_move_nonce().empty())return true;
    Journal journal(action.vm_id());const auto record=journal.find(plan.explicit_move_nonce());
    if(!journal.ready()||!record||!current_record(*record,plan,action))
    {error="Native dispatch lacks the original explicit move claim";return false;}
    // This phase authorizes entry into the synchronous API, not creation of
    // target History. The final API check publishes DISPATCHING separately.
    return journal.transition(record->request.nonce,"AUTHORIZED","DISPATCH_PENDING",false,"",error);
}

void action_result(const Plan& plan,const PlanAction& action,bool accepted,bool api_invoked)
{
    if(plan.explicit_move_nonce().empty() || !api_invoked)return;
    std::string token,closing,vm_sha;
    if(!one_drs_admission::read_only_snapshot_token(token))return;
    auto vm=Nebula::instance().get_vmpool()->get_ro(action.vm_id());
    auto target=Nebula::instance().get_hpool()->get_ro(action.host_id());
    if(!vm||!target||!vm_digest(*vm,vm_sha))return;
    if(!one_drs_admission::read_only_snapshot_token(closing)||closing!=token)return;
    Journal journal(action.vm_id());const auto original=journal.find(plan.explicit_move_nonce());
    if(!journal.ready()||!original||!current_record(*original,plan,action))return;
    const auto record=*original;std::string ignored;
    one_drs_admission::SnapshotGuard material(token);
    if(!material.ready())return;
    const bool exercised=target_lineage(record,*vm);
    if(accepted)
    {
        if(record.phase=="DISPATCHING")
            journal.transition(record.request.nonce,"DISPATCHING","DISPATCHED",exercised,"",ignored);
        return;
    }
    // AUTHORIZED is still before the durable dispatch boundary. Its
    // original plan and reserve must be retired before terminal journal
    // publication; leader maintenance handles that exact continuation.
    if(record.phase!="DISPATCHING")return;
    const bool no_dispatch=!record.exercised&&!exercised&&vm_sha==record.snapshot.vm_sha&&
        vm->history_sequence()==record.snapshot.sequence&&vm->get_hid()==record.snapshot.source&&
        vm->get_ds_id()==record.snapshot.datastore&&vm->get_state()==VirtualMachine::ACTIVE&&
        vm->get_lcm_state()==VirtualMachine::RUNNING&&!vm->driver_request_pending()&&
        !vm->capacity_admission_pending()&&!vm->cleanup_pending()&&!target->get_vm_ids().count(action.vm_id());
    if(no_dispatch)
    {
        // This is the observed API failure, not yet a terminal no-effect
        // receipt. The original locked plan, source History, host accounting,
        // absent successor History and unused reserve must be reconciled
        // before releasing the original nonce.
        journal.transition(record.request.nonce,record.phase,"API_REFUSED",false,"",ignored);
    }
    else if(record.phase=="DISPATCHING")
        journal.transition(record.request.nonce,record.phase,"UNKNOWN",exercised,"",ignored);
}

bool reconcile_physical_closure(int vid, int plan_id, int action_id,
                                const std::string& generation, const std::string& nonce,
                                const std::string& identity, std::string& error)
{
    std::string token, closing;
    if (!one_drs_admission::read_only_snapshot_token(token))
    { error="Native physical closure snapshot is unavailable"; return false; }
    auto vm=Nebula::instance().get_vmpool()->get_ro(vid);
    if (!vm || !one_drs_shared_security::fenced_poweroff_plan_ready(*vm, identity, error) ||
        !vm->hasHistory() || vm->plan_id()!=plan_id || vm->action_id()!=action_id ||
        vm->plan_action_generation()!=generation ||
        !one_drs_admission::read_only_snapshot_token(closing) || closing!=token)
    { error="Original physical closure or material snapshot changed"; return false; }
    Journal journal(vid);
    const auto record=nonce.empty()?journal.unresolved():journal.find(nonce);
    if (!journal.ready()) { error="Native explicit move journal is unavailable"; return false; }
    if (!record)
    {
        if (!nonce.empty()) { error="Original explicit move nonce is missing"; return false; }
        return true;
    }
    if (record->generation!=generation || record->snapshot.cluster!=plan_id)
    {
        if (nonce.empty()) return true; // A different generation retains its own journal.
        error="Native explicit move generation differs from the physical closure"; return false;
    }
    if (action_id!=0 || !target_lineage(*record,*vm))
    { error="Physical closure does not cover the original move target History"; return false; }
    if (record->phase=="SETTLED") return true; // Immutable prior success.
    if (record->phase=="REJECTED")
    { error="No-dispatch receipt contradicts the exact physically closed target lineage"; return false; }
    std::ostringstream proof;
    for (const auto& value:{std::string("one-drs-physical-move-closure-v1"),record->request.nonce,
                           record->request_sha,record->snapshot.sha,record->generation,identity})
        one_drs_eligibility::field(proof,value);
    const auto closure_proof=one_util::sha256_digest(proof.str());
    if (record->phase=="PHYSICALLY_CLOSED")
    {
        if (record->terminal_proof!=closure_proof)
        { error="Original terminal move proof belongs to a different physical closure"; return false; }
        return true;
    }
    if (record->phase!="DISPATCHING" && record->phase!="DISPATCHED" && record->phase!="UNKNOWN")
    { error="Original move was not durably dispatched"; return false; }
    one_drs_admission::SnapshotGuard material(token);
    if (!material.ready()) { error="Native physical move closure evidence changed"; return false; }
    // It may have run before being fenced. Do not claim historical success or
    // non-dispatch: prove only terminal physical closure of the exact attempt.
    return journal.transition(record->request.nonce,record->phase,"PHYSICALLY_CLOSED",true,"",
                              error,closure_proof);
}

void action_finished(const Plan& plan,bool success)
{
    if(plan.explicit_move_nonce().empty()||plan.actions().size()!=1)return;
    if(success){std::string ignored;settle_completed(plan,ignored);return;}
    const auto& action=plan.actions().front();
    auto vm=Nebula::instance().get_vmpool()->get_ro(action.vm_id());
    if(!vm)return;
    Journal journal(action.vm_id());const auto record=journal.find(plan.explicit_move_nonce());
    if(!journal.ready()||!record||!current_record(*record,plan,action))return;
    std::string ignored;
    if(record->phase=="DISPATCHED")
        journal.transition(record->request.nonce,record->phase,"UNKNOWN",record->exercised,"",ignored);
}

bool dispatch_vm(const VirtualMachine& vm,int target,bool live,
                 const RequestAttributes& att,std::string& error,bool final_history)
{
    if(att.explicit_move_nonce.empty())
    {
        if(!idle(vm.get_oid())){error="The original native explicit move owns this VM";return false;}
        return true;
    }
    Record record;
    {
        Journal journal(vm.get_oid());const auto stored=journal.find(att.explicit_move_nonce);
        if(!journal.ready()||!stored){error="Original native move claim is unavailable";return false;}
        record=*stored;
    }
    auto& nd=Nebula::instance();auto raft=nd.get_raftm();std::string actual, opening;
    const auto now=static_cast<long long>(time(nullptr));
    if(!one_drs_admission::read_only_snapshot_token(opening) ||
       record.phase!="DISPATCH_PENDING"||record.instance!=nd.get_planm()->request_instance()||
       !raft||record.term!=raft->get_term()||(!raft->is_leader()&&!raft->is_solo())||
       att.checked_plan_id!=record.snapshot.cluster||att.checked_action_id!=0||
       att.checked_plan_generation!=record.generation||att.plan_action.generation!=record.generation||
       target!=record.snapshot.target||live!=record.request.live||
       now>=record.snapshot.expires_at||(!record.request.waive.empty()&&now>=record.request.expires_at)||
       (!final_history&&(!vm_digest(vm,actual)||actual!=record.snapshot.vm_sha))||
       vm.history_sequence()!=record.snapshot.sequence||vm.get_hid()!=record.snapshot.source)
    {error="Original native move authorization or VM changed before history publication";return false;}
    if(final_history)
    {
        auto source=nd.get_hpool()->get_ro(record.snapshot.source);
        auto destination=nd.get_hpool()->get_ro(target);std::string fresh;
        if(!source||!destination||!sha(record.compatibility_proof_sha)||
           !compatibility_proof(vm,*source,*destination,record.snapshot.realm,live,fresh,error)||fresh!=record.compatibility_proof_sha)
        {error="Original source-domain/host/target CPU or network material changed or compatibility is unproven";return false;}
        const auto finished=static_cast<long long>(time(nullptr));
        if(finished>=record.snapshot.expires_at||(!record.request.waive.empty()&&finished>=record.request.expires_at)||
           record.term!=raft->get_term()||(!raft->is_leader()&&!raft->is_solo()))
        {error="Native explicit move authorization expired during CPU/network observation";return false;}
    }
    // Repeat original caller authority after any finite CPU/network observation. The VM
    // remains locked, while host/cluster permissions are freshly read here.
    auto caller=nd.get_upool()->get_ro(record.caller_uid);
    auto host=nd.get_hpool()->get_ro(target);
    auto cluster=nd.get_clpool()->get_ro(record.snapshot.cluster);
    if(!caller||!caller->isEnabled()||!host||!cluster)
    {error="Native move actor or host authority is unavailable";return false;}
    for(auto object:std::vector<std::pair<PoolObjectSQL*,AuthRequest::Operation>>{
        {const_cast<VirtualMachine*>(&vm),AuthRequest::MANAGE},{host.get(),AuthRequest::MANAGE}})
    {
        PoolObjectAuth permissions;object.first->get_permissions(permissions);
        AuthRequest auth(record.caller_uid,caller->get_groups());auth.add_auth(object.second,permissions);
        if(UserPool::authorize(auth)!=0){error="Original native caller authority was revoked";return false;}
    }
    if(!record.request.waive.empty())
    {
        PoolObjectAuth permissions;cluster->get_permissions(permissions);
        AuthRequest auth(record.caller_uid,caller->get_groups());auth.add_auth(AuthRequest::ADMIN,permissions);
        int maximum=0;
        if(UserPool::authorize(auth)!=0||!waiver_policy(*cluster,maximum))
        {error="Native placement override authority was revoked";return false;}
    }
    if(final_history)
    {
        // Still holding the original VM lock, bracket the final review with
        // the material token and compare the original durable journal bytes.
        // An unacknowledged transition must never permit add_history().
        Journal journal(vm.get_oid());
        const auto current=journal.find(record.request.nonce);
        one_drs_admission::SnapshotGuard material(opening);
        const auto finished=static_cast<long long>(time(nullptr));
        if(!journal.ready() || !current || current->to_xml()!=record.to_xml() ||
           !material.ready() || finished>=record.snapshot.expires_at ||
           (!record.request.waive.empty()&&finished>=record.request.expires_at) ||
           record.term!=raft->get_term() || (!raft->is_leader()&&!raft->is_solo()))
        {error="Original pre-History admission changed or expired";return false;}
        return journal.transition(record.request.nonce,"DISPATCH_PENDING","DISPATCHING",false,"",error);
    }
    return true;
}

bool placement_waivers(const VirtualMachine& vm,int target,const VMGroup& group,
                       const std::string& explicit_nonce,std::set<std::string>& waivers,std::string& error)
{
    waivers.clear();
    Record record;
    {
        Journal journal(vm.get_oid());
        if(!journal.ready()){error="Native move journal is unavailable";return false;}
        const auto stored=explicit_nonce.empty()?journal.unresolved():journal.find(explicit_nonce);
        if(!stored)
        {
            if(explicit_nonce.empty())return true;
            error="Original explicit move claim is absent";return false;
        }
        record=*stored;
    }
    if(record.request.waive.empty())return true;
    const bool original_call=!explicit_nonce.empty()&&record.phase=="DISPATCH_PENDING"&&
        vm.hasHistory()&&vm.history_sequence()==record.snapshot.sequence&&vm.get_hid()==record.snapshot.source;
    const bool continuation=explicit_nonce.empty()&&target_lineage(record,vm)&&
        (record.phase=="DISPATCHING"||record.phase=="DISPATCHED");
    if(!original_call&&!continuation)
    {
        if(explicit_nonce.empty())return true;
        error="Placement exception does not own this exact native history";return false;
    }
    auto raft=Nebula::instance().get_raftm();
    if(target!=record.snapshot.target||group.placement_sha256()!=record.group_sha||
       record.instance!=Nebula::instance().get_planm()->request_instance()||!raft||
       record.term!=raft->get_term()||(!raft->is_leader()&&!raft->is_solo()))
    {error="Native placement exception authority or group material changed";return false;}
    // Expiry controls new admission. An already published exact native history
    // may finish its existing transition; expiry never reports compliance.
    if(original_call&&time(nullptr)>=record.request.expires_at)
    {error="Native placement exception expired before admission";return false;}
    waivers=record.request.waive;return true;
}

bool readback(int vid,const std::string& nonce,const RequestAttributes& att,
              std::string& response,std::string& error)
{
    if(vid<0||!sha(nonce)){error="Invalid native move readback identity";return false;}
    auto& nd=Nebula::instance();std::string token,closing;
    if(!one_drs_admission::read_only_snapshot_token(token))
    {error="Native coherent readback authority is unavailable";return false;}
    auto vm=nd.get_vmpool()->get_ro(vid);
    if(!vm||!authorized(*vm,AuthRequest::MANAGE,att,error))return false;
    Record record;
    Refusal refusal;bool has_refusal=false;
    {
        Journal journal(vid);const auto found=journal.find(nonce);
        const auto refused=journal.refusal(nonce);
        if(!journal.ready()||(!found&&!refused)){error="Original native move receipt is unavailable";return false;}
        if(refused){refusal=*refused;has_refusal=true;}
        else record=*found;
    }
    Snapshot actual;
    if(has_refusal)
    {
        if(!adopted_identity(*vm,actual,error)||actual.realm!=refusal.realm||
           actual.resource!=refusal.request.resource||actual.tenant!=refusal.request.tenant)
        {error="Original refused VM custody changed";return false;}
        if(att.uid!=refusal.caller_uid||att.gid!=refusal.caller_gid)
        {
            auto cluster=vm->hasHistory()?nd.get_clpool()->get_ro(vm->get_cid()):nullptr;
            if(!cluster||!authorized(*cluster,AuthRequest::ADMIN,att,error))return false;
        }
        if(!one_drs_admission::read_only_snapshot_token(closing)||closing!=token)
        {error="Native material changed during original refusal readback";return false;}
        response=refusal.to_xml();return true;
    }
    if(!adopted_identity(*vm,actual,error)||actual.realm!=record.snapshot.realm||
       actual.resource!=record.snapshot.resource||actual.tenant!=record.snapshot.tenant||
       actual.grant!=record.snapshot.grant||vm->get_uid()!=record.snapshot.uid||vm->get_gid()!=record.snapshot.gid)
    {error="Original native adopted VM custody changed";return false;}
    if(att.uid!=record.caller_uid||att.gid!=record.caller_gid)
    {
        auto cluster=nd.get_clpool()->get_ro(record.snapshot.cluster);
        if(!cluster||!authorized(*cluster,AuthRequest::ADMIN,att,error))return false;
    }
    std::string status="UNKNOWN",no_dispatch,terminal_proof;
    const bool lineage=target_lineage(record,*vm);
    auto native_plan=nd.get_planpool()->get_ro(record.snapshot.cluster);
    if(record.phase=="REJECTED"&&!record.exercised&&sha(record.no_dispatch_proof))
    {status="REJECTED";no_dispatch=record.no_dispatch_proof;}
    else if((record.phase=="SETTLED"||record.phase=="PHYSICALLY_CLOSED")&&record.exercised&&sha(record.terminal_proof))
    {status=record.phase;terminal_proof=record.terminal_proof;}
    else if(native_plan&&(record.phase=="DISPATCHING"||record.phase=="DISPATCHED"||record.phase=="UNKNOWN")&&
            sha(terminal_proof=completion_proof(record,*vm,*native_plan,token)))status="SETTLED";
    else if(lineage&&(record.phase=="DISPATCHING"||record.phase=="DISPATCHED")&&
            (vm->driver_request_pending()||vm->capacity_admission_pending()))
        status="IN_PROGRESS";
    // A durable History intent alone is not a dispatched operation.
    // With no target lineage, retain UNKNOWN until actual terminal evidence.
    std::string drift="NONE";
    const bool exercised=record.exercised||lineage;
    if(!record.request.waive.empty()&&exercised&&record.phase!="REJECTED")
    {
        drift=time(nullptr)>=record.request.expires_at?"EXPIRED":"ACTIVE";
        auto member=vm->get_template_attribute("VMGROUP");int gid=-1;
        // Physical closure is never proof of healing. A subsequent,
        // independently settled RUNNING History may prove current compliance
        // without rewriting the immutable original physical outcome.
        const bool terminal_running_candidate=status=="SETTLED"||
            (status=="PHYSICALLY_CLOSED"&&
             static_cast<long long>(vm->history_sequence())>static_cast<long long>(record.snapshot.sequence)+1);
        if(terminal_running_candidate&&member&&member->vector_value("VMGROUP_ID",gid)==0&&vm->hasHistory()&&
           vm->get_state()==VirtualMachine::ACTIVE&&vm->get_lcm_state()==VirtualMachine::RUNNING&&
           vm->is_history_open()&&!vm->is_previous_history_open()&&
           !vm->driver_request_pending()&&!vm->capacity_admission_pending()&&!vm->cleanup_pending())
        {
            auto group=nd.get_vmgrouppool()->get_ro(gid);std::string detail;
            if(group&&group->placement_sha256()==record.group_sha&&
               group->check_placement(vid,vm->get_hid(),member->vector_value("ROLE"),detail)==0)
                drift="HEALED";
        }
    }
    if(!one_drs_admission::read_only_snapshot_token(closing)||closing!=token)
    {error="Native material changed during readback; original request remains unresolved";return false;}
    const auto& s=record.snapshot;const auto& r=record.request;
    response="<ONEDRS_MOVE_READBACK>"+tag("CAPABILITY",std::string(CAPABILITY))+
        tag("VM_ID",vid)+tag("NONCE",nonce)+tag("STATUS",status)+tag("REQUEST_SHA256",record.request_sha)+
        tag("NATIVE_CALLER_UID",record.caller_uid)+tag("NATIVE_CALLER_GID",record.caller_gid)+
        tag("REALM_UUID",s.realm)+tag("RESOURCE_ID",s.resource)+tag("TENANT_HASH",s.tenant)+
        tag("OPERATION_ID",r.operation)+tag("ACTOR_ID",r.actor)+tag("REASON",r.reason)+
        tag("OVERRIDE_EXPIRES_AT",r.expires_at)+"<WAIVE>";
    for(const auto& id:r.waive)response+=tag("ID",id);
    response+="</WAIVE>"+tag("SNAPSHOT_SHA256",s.sha)+tag("VM_SHA256",s.vm_sha)+
        tag("SOURCE_HOST_ID",s.source)+tag("TARGET_HOST_ID",s.target)+tag("CLUSTER_ID",s.cluster)+
        tag("DATASTORE_ID",s.datastore)+tag("HISTORY_SEQ",s.sequence)+tag("LIVE",s.live?1:0)+
        tag("NO_DISPATCH_PROOF_SHA256",no_dispatch)+tag("TERMINAL_PROOF_SHA256",terminal_proof)+
        "<CURRENT>"+tag("STATE",static_cast<int>(vm->get_state()))+
        tag("LCM_STATE",static_cast<int>(vm->get_lcm_state()))+tag("HOST_ID",vm->hasHistory()?vm->get_hid():-1)+
        tag("HISTORY_SEQ",vm->history_sequence())+tag("DRIVER_PENDING",vm->driver_request_pending()?1:0)+
        tag("CAPACITY_PENDING",vm->capacity_admission_pending()?1:0)+"</CURRENT><PLACEMENT_DRIFT>"+
        tag("STATE",drift)+tag("NONCE",drift=="NONE"?std::string():nonce)+"<VIOLATION_IDS>";
    if(drift!="NONE")for(const auto& id:r.waive)response+=tag("ID",id);
    response+="</VIOLATION_IDS></PLACEMENT_DRIFT></ONEDRS_MOVE_READBACK>";
    return true;
}
}
