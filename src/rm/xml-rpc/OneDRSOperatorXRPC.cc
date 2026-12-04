#include "OneDRSOperatorXRPC.h"
#include "RequestXRPC.h"
#include "VMGroupAPI.h"
#include "VirtualMachineAPI.h"
#include "ClusterPool.h"
#include "HostPool.h"
#include "DatastorePool.h"
#include "GroupPool.h"
#include "HostShareCapacity.h"
#include "SchedulerManager.h"
#include "AclManager.h"
#include "OneDRSAdmission.h"
#include "OneDRSSharedSecurity.h"
#include "OneDRSMove.h"
#include "OneDRSMaterial.h"
#include "OneDRSProduction.h"
#include "OneDRSOperatorInput.h"
#include "OneDRSOperatorJournal.h"
#include "ObjectXML.h"
#include <algorithm>
#include <set>

using namespace std;

namespace
{
bool digest(const string& value)
{
    return value.size() == 64 && all_of(value.begin(), value.end(), [](unsigned char c)
    { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool bounded_text(const string& value, size_t limit, bool required)
{
    if (value.size() > limit || (required && value.empty())) return false;
    if (required && (isspace(static_cast<unsigned char>(value.front())) ||
                     isspace(static_cast<unsigned char>(value.back())))) return false;
    return all_of(value.begin(), value.end(), [](unsigned char c)
    { return c >= 32 || c == '\n' || c == '\t'; });
}
bool canonical_identifier(const string& value)
{
    const auto alnum = [](unsigned char c)
    { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    return !value.empty() && value.size() <= 128 && alnum(value.front()) &&
        all_of(value.begin(), value.end(), [&](unsigned char c)
        { return alnum(c) || c == '_' || c == '.' || c == ':' || c == '-'; });
}
bool canonical_uuid(const string& value)
{
    if (value.size() != 36 || value == "00000000-0000-0000-0000-000000000000") return false;
    for (size_t i = 0; i < value.size(); ++i)
    {
        if (i == 8 || i == 13 || i == 18 || i == 23)
        { if (value[i] != '-') return false; }
        else if (!((value[i] >= '0' && value[i] <= '9') || (value[i] >= 'a' && value[i] <= 'f')))
            return false;
    }
    return true;
}
// The scoped maintenance contract is live-only. Keep vendor ordinary
// rescheduling configuration independent; do not silently convert a
// reviewed live evacuation to cold migration.
bool live_maintenance_configured()
{
    int live = 0;
    Nebula::instance().get_configuration_attribute("LIVE_RESCHEDS",live);
    return live == 1;
}
bool direct_recovery_configured()
{
    string guardian;
    Nebula::instance().get_configuration_attribute("LAYERSENTRY_SCHED_DISPATCH_GUARD",guardian);
    return guardian.empty();
}
bool configured_adoption_realm(string& value)
{
    value.clear();
    Nebula::instance().get_configuration_attribute("ONE_DRS_INSTALLATION_UUID", value);
    return canonical_uuid(value) && value != "00000000-0000-0000-0000-000000000000";
}
bool tenant_digest(const string& value)
{
    return value.size() == 16 && all_of(value.begin(), value.end(), [](unsigned char c)
    { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
bool deploy_identity(const string& value)
{
    return !value.empty() && value.size() <= 256 && all_of(value.begin(), value.end(), [](unsigned char c)
    { return c >= 0x20 && c <= 0x7e; });
}
string tag(const string& name, const string& value)
{
    return '<' + name + '>' + one_util::escape_xml(value) + "</" + name + '>';
}
string receipt_xml(const string& nonce, const string& action, const string& reason)
{
    return "<ONEDRS_OPERATOR_REQUEST>" + tag("NONCE", nonce) +
        tag("ACTION", action) + tag("REASON", reason) + "</ONEDRS_OPERATOR_REQUEST>";
}
void stamp_group(VMGroup& group, const string& nonce, const string& action, const string& reason)
{
    auto va = new VectorAttribute("ONEDRS_OPERATOR_REQUEST");
    va->replace("NONCE", nonce); va->replace("ACTION", action); va->replace("REASON", reason);
    group.remove_template_attribute("ONEDRS_OPERATOR_REQUEST");
    group.set_template_attribute(va);
}
bool stamp_vm(VirtualMachine& vm, const string& nonce, const string& action,
              const string& reason, bool admin, string& error)
{
    const string body = "<TEMPLATE>" + receipt_xml(nonce, action, reason) + "</TEMPLATE>";
    if (vm.append_template(body, !admin, error) != 0) return false;
    auto copy = vm.clone_user_template();
    const VectorAttribute* va = copy->get("ONEDRS_OPERATOR_REQUEST");
    return va && va->vector_value("NONCE") == nonce && va->vector_value("ACTION") == action &&
        va->vector_value("REASON") == reason;
}
bool vm_digest(const VirtualMachine& vm, string& result, string& error)
{
    string body, material;
    vm.to_xml(body);
    if (!one_drs_material::project("vm_pool", body, material, error)) return false;
    result = one_util::sha256_digest(material);
    return digest(result);
}
Request::ErrorCode current_authorization(PoolObjectSQL& object, AuthRequest::Operation operation,
                                          RequestAttributes& att)
{
    PoolObjectAuth permissions;
    object.get_permissions(permissions);
    AuthRequest ar(att.uid, att.group_ids);
    ar.add_auth(operation, permissions);
    if (UserPool::authorize(ar) != 0)
    {
        att.resp_msg = ar.message;
        return Request::AUTHORIZATION;
    }
    return Request::SUCCESS;
}
bool request_identity(const string& nonce, const string& reason, RequestAttributes& att)
{
    if (digest(nonce) && bounded_text(reason, 2048, true)) return true;
    att.resp_msg = "OneDRS operator request requires a lowercase64 nonce and a bounded nonempty reason";
    return false;
}
bool group_condition(VMGroup& group, const string& expected, RequestAttributes& att)
{
    if (!digest(expected) || group.placement_sha256() != expected)
    {
        att.resp_msg = "Native VMGroup changed after operator review";
        return false;
    }
    return true;
}
bool vm_condition(VirtualMachine& vm, const string& expected, RequestAttributes& att)
{
    if(!one_drs_move::idle(vm.get_oid()))
    {att.resp_msg="The original native explicit move remains unresolved";return false;}
    string actual;
    if (!digest(expected) || !vm_digest(vm, actual, att.resp_msg) || actual != expected)
    {
        att.resp_msg = "Native VM changed after operator review";
        return false;
    }
    if (vm.driver_request_pending() || vm.capacity_admission_pending() ||
        vm.get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING)
    {
        att.resp_msg = "Native VM operator changes are blocked during unresolved placement or driver work";
        return false;
    }
    int host = -1;
    return VMGroup::placement_host(vm, host, att.resp_msg) == 0;
}

enum class GroupAction { CAPABILITIES, INFO, CREATE, UPDATE, DELETE, ROLE_ADD, ROLE_UPDATE, ROLE_DELETE };
enum class VMAction { INFO, MEMBER_ADD, MEMBER_REMOVE, RECONCILE, BLOCK, RESCHED, ADOPT, RECOVER };

class VMExplicitMove : public RequestXRPC, public VirtualMachineAPI
{
public:
    VMExplicitMove(const string& name,const string& signature,int phase,size_t count):
        RequestXRPC(name,"Native explicit destination checked move",signature),
        VirtualMachineAPI(static_cast<Request&>(*this)),phase(phase),arguments(count)
    {request.auth_op(AuthRequest::MANAGE);}
    void request_execute(xmlrpc_c::paramList const& params,RequestAttributesXRPC& att) override
    {
        if(params.size()!=arguments)
        {att.resp_msg="Unexpected native checked move arguments";response(Request::RPC_API,-1,att);return;}
        const int vid=params.getInt(1);
        att.set_auth_op(VMActions::MIGRATE_ACTION);
        const auto auth=vm_authorization(vid,0,0,att,0,0,0);
        if(auth!=Request::SUCCESS){response(auth,vid,att);return;}
        string body;bool ok=false,rejected_before_claim=false;
        if(phase==0)ok=one_drs_move::preflight(vid,params.getInt(2),params.getBoolean(3),att,body,att.resp_msg);
        else if(phase==1)ok=one_drs_move::checked(vid,params.getString(2),params.getString(3),att,att.resp_msg,rejected_before_claim);
        else ok=one_drs_move::readback(vid,params.getString(2),att,body,att.resp_msg);
        if(phase==1)response(ok?Request::SUCCESS:(rejected_before_claim?Request::ONEDRS_NO_DISPATCH:Request::ACTION),vid,att);
        else response(ok?Request::SUCCESS:Request::ACTION,body,att);
    }
private:
    int phase;
    size_t arguments;
};

bool template_input(const string& raw, Template& tmpl, bool create, bool role,
                     RequestAttributes& att)
{
    if (!one_drs_operator::template_shape(raw,create,role,att.resp_msg) ||
        tmpl.parse_str_or_xml(raw, att.resp_msg) != 0)
    {
        att.resp_msg = "Invalid bounded native operator template";
        return false;
    }
    string xml; tmpl.to_xml(xml);
    ObjectXML doc;
    if (doc.update_from_str(xml) != 0) return false;
    const string allowed = role ?
        "/TEMPLATE/*[not(self::ROLE)]" :
        (create ? "/TEMPLATE/*[not(self::NAME or self::DESCRIPTION or self::AFFINED or self::ANTI_AFFINED or self::ROLE)]" :
                  "/TEMPLATE/*[not(self::DESCRIPTION or self::AFFINED or self::ANTI_AFFINED)]");
    if (doc.count_nodes(allowed) != 0 ||
        doc.count_nodes("/TEMPLATE/NAME") > 1 || doc.count_nodes("/TEMPLATE/DESCRIPTION") > 1 ||
        doc.count_nodes("/TEMPLATE/AFFINED|/TEMPLATE/ANTI_AFFINED") > 1024 ||
        doc.count_nodes("/TEMPLATE/ROLE") > 32 ||
        (role && doc.count_nodes("/TEMPLATE/ROLE") != 1) ||
        (create && (doc.count_nodes("/TEMPLATE/NAME") != 1 || doc.count_nodes("/TEMPLATE/ROLE") < 1)) ||
        doc.count_nodes("/TEMPLATE/ROLE/*[not(self::NAME or self::POLICY or self::HOST_AFFINED or self::HOST_ANTI_AFFINED)]") != 0)
    {
        att.resp_msg = "Native operator template contains unsupported or duplicate fields";
        return false;
    }
    vector<VectorAttribute*> roles;
    tmpl.get("ROLE", roles);
    if (roles.size() != static_cast<size_t>(doc.count_nodes("/TEMPLATE/ROLE")))
    {
        att.resp_msg = "Native operator ROLE must be a vector";
        return false;
    }
    for (const auto va : roles)
    {
        const auto name = va->vector_value("NAME");
        const auto policy = va->vector_value("POLICY");
        if (!bounded_text(name, 128, true) || name.find_first_of(",\n\r\t/\\") != string::npos ||
            (policy != "NONE" && policy != "AFFINED" && policy != "ANTI_AFFINED"))
        {
            att.resp_msg = "Native operator role name or policy is invalid";
            return false;
        }
    }
    return true;
}

class GroupOperator : public RequestXRPC, public VMGroupAllocateAPI
{
public:
    GroupOperator(const string& name, const string& signature, GroupAction a, size_t count):
        RequestXRPC(name, "Native conditional OneDRS VMGroup operator", signature),
        VMGroupAllocateAPI(static_cast<Request&>(*this)), action(a), arguments(count)
    {
        request.auth_op(a == GroupAction::CREATE ? AuthRequest::CREATE :
            (a == GroupAction::INFO || a == GroupAction::CAPABILITIES ? AuthRequest::USE_NO_LCK : AuthRequest::MANAGE));
        if (a == GroupAction::INFO || a == GroupAction::CAPABILITIES)
        { request.leader_only(false); request.zone_disabled(true); }
    }
    void request_execute(xmlrpc_c::paramList const& params, RequestAttributesXRPC& att) override
    {
        if (params.size() != arguments) { att.resp_msg = "Unexpected conditional operator arguments"; response(Request::RPC_API, -1, att); return; }
        if (action == GroupAction::CAPABILITIES)
        {
            response(Request::SUCCESS, string(
                "<ONE_DRS_OPERATOR_CAPABILITIES><VERSION>2</VERSION>"
                "<GROUP>NATIVE_LOCKED_SNAPSHOT_CAS</GROUP>"
                "<MEMBERSHIP>NATIVE_VM_GROUP_CAS</MEMBERSHIP>"
                "<MEMBERSHIP_RECOVERY>NATIVE_RECORDED_DELTA_CAS</MEMBERSHIP_RECOVERY>"
                "<BLOCK>NATIVE_VM_SNAPSHOT_CAS_REASON</BLOCK>"
                "<CREATE>NATIVE_ALLOCATE_NONCE</CREATE></ONE_DRS_OPERATOR_CAPABILITIES>"), att);
            return;
        }
        if (action == GroupAction::INFO)
        {
            string xml;
            auto ec = info(params.getInt(1), false, xml, att);
            if (ec == Request::SUCCESS)
            {
                const auto end = xml.rfind("</VM_GROUP>");
                if (end == string::npos) ec = Request::INTERNAL;
                else
                {
                    one_drs_operator::Journal journal;
                    if (!journal.ready()) { att.resp_msg="Native operator journal is unavailable"; ec=Request::INTERNAL; }
                    else
                    {
                        string extra=tag("OPERATOR_SHA256",one_util::sha256_digest(xml))+
                            "<OPERATOR_CAS>NATIVE_LOCKED_SNAPSHOT_CAS_V1</OPERATOR_CAS>";
                        if (const auto publication=journal.for_group(params.getInt(1))) extra+=publication->to_xml();
                        xml.insert(end,extra);
                    }
                }
            }
            response(ec, xml, att);
            return;
        }
        const string nonce = params.getString(arguments - 2), reason = params.getString(arguments - 1);
        if (!request_identity(nonce, reason, att)) { response(Request::RPC_API, -1, att); return; }
        if (action == GroupAction::CREATE)
        {
            Template tmpl;
            int oid = -1;
            if (!template_input(params.getString(1), tmpl, true, false, att))
            { response(Request::RPC_API, oid, att); return; }
            auto va = new VectorAttribute("ONEDRS_OPERATOR_REQUEST");
            va->replace("NONCE", nonce); va->replace("ACTION", "VMGROUP_CREATE"); va->replace("REASON", reason);
            tmpl.set(va);
            string xml; tmpl.to_xml(xml);
            // Native UNIQUE(name,uid) is the creation boundary. Never retry
            // uncertain allocation or choose a different name automatically.
            auto ec = allocate(xml, ClusterPool::NONE_CLUSTER_ID, oid, att);
            response(ec, oid, att);
            return;
        }
        const int oid = params.getInt(1);
        const string expected = params.getString(2);
        auto ec = basic_authorization(oid, att);
        if (ec != Request::SUCCESS) { response(ec, oid, att); return; }
        auto group = vmgpool->get(oid);
        if (!group) { att.resp_id = oid; response(Request::NO_EXISTS, oid, att); return; }
        ec = current_authorization(*group, att.auth_op, att);
        if (ec != Request::SUCCESS) { response(ec, oid, att); return; }
        auto journal=make_unique<one_drs_operator::Journal>();
        if (!journal->idle(-1,oid))
        { att.resp_msg="Native group has unresolved membership publication or unavailable journal"; response(Request::ACTION,oid,att);return; }
        if (!group_condition(*group, expected, att) || group->check_membership_change(-1, att.resp_msg) != 0)
        { response(Request::ACTION, oid, att); return; }
        if (action == GroupAction::DELETE)
        {
            for(auto role:group->roles())if(role->size_vms()>0)
            {att.resp_msg="Native populated VMGroup cannot be deleted";response(Request::ACTION,oid,att);return;}
            group->to_xml(att.extra_xml);
            const int rc = vmgpool->drop(group.get(), att.resp_msg);
            group.reset(); // ACL lock is acquired after the native object and journal locks.
            journal.reset();
            if (rc == 0) Nebula::instance().get_aclm()->del_resource_rules(oid, PoolObjectSQL::VMGROUP);
            response(rc == 0 ? Request::SUCCESS : Request::ACTION, oid, att);
            return;
        }
        string opname;
        int rc = -1;
        Template requested;
        if (action == GroupAction::UPDATE)
        {
            if (!template_input(params.getString(3), requested, false, false, att))
            { response(Request::RPC_API, oid, att); return; }
            string existing;
            group->template_to_xml(existing);
            Template full;
            if (full.parse_str_or_xml(existing, att.resp_msg) != 0)
            { response(Request::INTERNAL, oid, att); return; }
            full.erase("DESCRIPTION"); full.erase("AFFINED"); full.erase("ANTI_AFFINED");
            string requested_xml; requested.to_xml(requested_xml);
            // Preserve all unrelated native template attributes and roles.
            full.merge(&requested);
            string merged; full.to_xml(merged);
            rc = group->replace_template(merged, !att.is_admin(), att.resp_msg);
            opname = "VMGROUP_UPDATE";
        }
        else if (action == GroupAction::ROLE_ADD || action == GroupAction::ROLE_UPDATE)
        {
            const int index = action == GroupAction::ROLE_ADD ? 3 : 4;
            if (!template_input(params.getString(index), requested, false, true, att))
            { response(Request::RPC_API, oid, att); return; }
            VectorAttribute* role = requested.get("ROLE");
            rc = action == GroupAction::ROLE_ADD ? group->add_role(role, att.resp_msg) :
                group->update_role(params.getInt(3), role, att.resp_msg);
            opname = action == GroupAction::ROLE_ADD ? "VMGROUP_ROLE_ADD" : "VMGROUP_ROLE_UPDATE";
        }
        else
        {
            rc = group->del_role(params.getInt(3), att.resp_msg);
            opname = "VMGROUP_ROLE_DELETE";
        }
        if (rc != 0) { response(Request::ACTION, oid, att); return; }
        for (auto role : group->roles())
            if (role->id() < 0 || role->id() >= VMGroupRoles::MAX_ROLES)
            { att.resp_msg = "Native VMGroup role identifier capacity is exhausted"; response(Request::ACTION, oid, att); return; }
        stamp_group(*group, nonce, opname, reason);
        if (vmgpool->update(group.get()) != 0)
        { att.resp_msg = "Native conditional VMGroup persistence is unresolved"; response(Request::INTERNAL, oid, att); return; }
        response(Request::SUCCESS, oid, att);
    }
private:
    GroupAction action;
    size_t arguments;
};

class VMOperator : public RequestXRPC, public VirtualMachineAPI
{
public:
    VMOperator(const string& name, const string& signature, VMAction a, size_t count):
        RequestXRPC(name, "Native conditional OneDRS VM operator", signature),
        VirtualMachineAPI(static_cast<Request&>(*this)), action(a), arguments(count)
    {
        if (a == VMAction::INFO)
        { request.auth_op(AuthRequest::USE_NO_LCK); request.leader_only(false); request.zone_disabled(true); }
    }
    void request_execute(xmlrpc_c::paramList const& params, RequestAttributesXRPC& att) override
    {
        if (params.size() != arguments) { att.resp_msg = "Unexpected conditional operator arguments"; response(Request::RPC_API, -1, att); return; }
        const int vid = params.getInt(1);
        if (action == VMAction::INFO)
        {
            // The same selected VM owns authorization, response and the
            // exact conditional digest. The standard extended info XML
            // includes all History and expanded scheduled actions; hashing
            // that instead of vm_digest() rejects valid operations after
            // the first migration even when native material has not changed.
            string xml, before, after, custody, material_sha;
            const bool coherent = one_drs_admission::read_only_snapshot_token(before);
            auto current = vmpool->get_ro(vid);
            if (!current)
            {
                att.resp_id = vid;
                response(Request::NO_EXISTS, vid, att);
                return;
            }
            auto ec = current_authorization(*current, att.auth_op, att);
            if (ec != Request::SUCCESS)
            {
                response(ec, vid, att);
                return;
            }
            current->to_xml_operator(xml);
            const auto end = xml.rfind("</VM>");
            if (end == string::npos || !vm_digest(*current, material_sha, att.resp_msg))
                ec = Request::INTERNAL;
            else
            {
                string realm;
                string extra = tag("OPERATOR_SHA256", material_sha) +
                    "<OPERATOR_CAS>NATIVE_VM_MATERIAL_CAS_V1</OPERATOR_CAS>"
                    "<OPERATOR_ADOPT_CAS>NATIVE_UNOWNED_VM_MATERIAL_CAS_V1</OPERATOR_ADOPT_CAS>";
                if (direct_recovery_configured())
                    extra += "<OPERATOR_RECOVERY_CAS>NATIVE_RECOVERY_HISTORY_CAS_V1</OPERATOR_RECOVERY_CAS>";
                if (live_maintenance_configured())
                    extra += "<OPERATOR_RESCHED_CAS>NATIVE_DISABLED_SOURCE_VM_MATERIAL_CAS_V1</OPERATOR_RESCHED_CAS>";
                if (configured_adoption_realm(realm)) extra += tag("OPERATOR_ADOPT_REALM_UUID", realm);
                const auto shared = one_drs_shared_security::fence_projection(*current, custody, att.resp_msg);
                if (shared == one_drs_shared_security::INVALID) ec = Request::ACTION;
                else if (shared == one_drs_shared_security::PRESENT)
                {
                    if (!coherent || !one_drs_admission::read_only_snapshot_token(after) || before != after)
                    {
                        att.resp_msg = "Shared-state writer custody changed during native operator inventory";
                        ec = Request::ACTION;
                    }
                    else extra += custody;
                }
                if (ec == Request::SUCCESS) xml.insert(end, extra);
            }
            response(ec, xml, att);
            return;
        }
        const string expected = params.getString(2);
        const string nonce = params.getString(arguments - 2), reason = params.getString(arguments - 1);
        if (!request_identity(nonce, reason, att)) { response(Request::RPC_API, vid, att); return; }
        if (action == VMAction::RECOVER)
        {
            // This is the original administrative direct migration envelope,
            // not a replacement for the protected scheduler/guardian route.
            if (!att.is_admin())
            { response(Request::AUTHORIZATION,vid,att); return; }
            if (!direct_recovery_configured())
            { att.resp_msg="Native protected scheduler owns recovery dispatch"; response(Request::ACTION,vid,att); return; }
            const int source_id=params.getInt(3), target_id=params.getInt(4);
            const int cid=params.getInt(5), dsid=params.getInt(6), seq=params.getInt(7);
            const bool live=params.getBoolean(8);
            if (source_id<0 || target_id<0 || source_id==target_id || cid<0 || dsid<0 ||
                seq<0 || !digest(expected))
            { response(Request::RPC_API,vid,att); return; }
            auto validate=[&](const VirtualMachine& vm)
            {
                auto& nd=Nebula::instance();
                if (current_authorization(const_cast<VirtualMachine&>(vm),AuthRequest::MANAGE,att)!=Request::SUCCESS ||
                    !one_drs_move::idle(vid) || !vm.hasHistory() || !vm.is_history_open() ||
                    vm.is_previous_history_open() || vm.driver_request_pending() ||
                    vm.capacity_admission_pending() || vm.cleanup_pending() || vm.is_resched() ||
                    vm.get_lock_state()!=PoolObjectSQL::ST_NONE ||
                    vm.get_state()!=VirtualMachine::ACTIVE ||
                    vm.get_lcm_state()!=(live?VirtualMachine::RUNNING:VirtualMachine::UNKNOWN) ||
                    vm.get_hid()!=source_id || vm.get_cid()!=cid || vm.get_ds_id()!=dsid ||
                    vm.history_sequence()!=seq || one_drs_production::migration_blocked(vm)) return false;
                string material;
                if (!vm_digest(vm,material,att.resp_msg) || material!=expected) return false;
                one_drs_operator::Journal journal;
                if (!journal.idle(vid,-1)) return false;
                auto source=nd.get_hpool()->get_ro(source_id);
                auto target=nd.get_hpool()->get_ro(target_id);
                auto cluster=nd.get_clpool()->get_ro(cid);
                auto ds=nd.get_dspool()->get_ro(dsid);
                if (!source || !target || !cluster || !ds ||
                    source->get_cluster_id()!=cid || target->get_cluster_id()!=cid ||
                    source->get_state()!=(live?Host::DISABLED:Host::ERROR) ||
                    !source->get_vm_ids().count(vid) || target->get_vm_ids().count(vid) ||
                    ds->get_type()!=Datastore::SYSTEM_DS || !ds->is_shared() ||
                    !one_drs_production::scheduled_target(vm,*target,*cluster,!live,att.resp_msg)) return false;
                HostShareCapacity capacity;
                vm.get_capacity(capacity);
                if (vm.is_pinned() || !capacity.nodes.empty() || !capacity.pci.empty()) return false;
                // The conditional legacy path is not a way around enrollment
                // guardian policy. Enrolled hosts keep native scheduler custody.
                for (const auto* host : {source.get(),target.get()})
                    for (const auto* key : {"LAYERSENTRY_ENROLLMENT_ID","LAYERSENTRY_SITE",
                         "LAYERSENTRY_MACHINE_ID","LAYERSENTRY_CONFIG_SHA256","LAYERSENTRY_PROMOTION_STATE",
                         "LAYERSENTRY_PROMOTED_CLUSTER_ID","LAYERSENTRY_NETWORK_MODE"})
                    {
                        std::vector<const SingleAttribute*> scalar;
                        std::vector<const VectorAttribute*> vector;
                        host->get_template_attribute(key,scalar);
                        host->get_template_attribute(key,vector);
                        if (!scalar.empty() || !vector.empty()) return false;
                    }
                return true;
            };
            att.recovery_attempt_nonce=nonce;
            // The original API holds the VM lock across validate and add_history.
            // UNKNOWN recovery still consumes native fence/security evidence.
            auto ec=migrate(vid,target_id,live,true,-1,live?0:2,att,validate);
            response(ec,vid,att);
            return;
        }
        if (action == VMAction::RESCHED) att.set_auth_op(VMActions::RESCHED_ACTION);
        if (action == VMAction::MEMBER_ADD) att.set_auth_op(VMActions::VMGROUP_ADD_ACTION);
        if (action == VMAction::MEMBER_REMOVE) att.set_auth_op(VMActions::VMGROUP_DEL_ACTION);
        if (action == VMAction::RECONCILE)
        {
            const auto original=params.getString(5);
            if(original=="VMGROUP_MEMBER_ADD")att.set_auth_op(VMActions::VMGROUP_ADD_ACTION);
            else if(original=="VMGROUP_MEMBER_REMOVE")att.set_auth_op(VMActions::VMGROUP_DEL_ACTION);
            else {att.resp_msg="Invalid original membership action";response(Request::RPC_API,vid,att);return;}
        }
        auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0);
        if (ec != Request::SUCCESS) { response(ec, vid, att); return; }
        auto vm = vmpool->get(vid);
        if (!vm) { att.resp_id = vid; response(Request::NO_EXISTS, vid, att); return; }
        ec = current_authorization(*vm, att.auth_op, att);
        if (ec != Request::SUCCESS) { response(ec, vid, att); return; }
        if (!vm_condition(*vm, expected, att)) { response(Request::ACTION, vid, att); return; }
        if (action == VMAction::ADOPT)
        {
            const int expected_uid = params.getInt(3), expected_gid = params.getInt(4);
            const string os_uuid = params.getString(5), deploy_id = params.getString(6);
            const int source_hid = params.getInt(7), source_cid = params.getInt(8);
            const int dsid = params.getInt(9), sequence = params.getInt(10);
            const string resource_id = params.getString(11), tenant_hash = params.getString(12);
            const string environment = params.getString(13), realm_uuid = params.getString(14);
            const string grant_sha = params.getString(15);
            if (expected_uid <= 0 || expected_gid <= 0 || source_hid < 0 || source_cid < 0 ||
                dsid < 0 || sequence < 0 || !canonical_uuid(os_uuid) || !deploy_identity(deploy_id) ||
                !canonical_identifier(resource_id) || !tenant_digest(tenant_hash) ||
                !canonical_identifier(environment) || !canonical_uuid(realm_uuid) || !digest(grant_sha))
            { att.resp_msg = "Checked adoption requires bounded exact native and resource identities"; response(Request::RPC_API, vid, att); return; }
            string configured_realm;
            if (!configured_adoption_realm(configured_realm) || configured_realm != realm_uuid)
            { att.resp_msg = "Native adoption realm is unconfigured or differs from the approved realm"; response(Request::ACTION, vid, att); return; }
            const auto os = vm->get_template_attribute("OS");
            if (vm->get_state() != VirtualMachine::ACTIVE || vm->get_lcm_state() != VirtualMachine::RUNNING ||
                vm->is_resched() || vm->get_lock_state() != PoolObjectSQL::ST_NONE ||
                !vm->hasHistory() || !vm->is_history_open() ||
                vm->get_uid() != expected_uid || vm->get_gid() != expected_gid ||
                !os || os->vector_value("UUID") != os_uuid || vm->get_deploy_id() != deploy_id ||
                vm->get_hid() != source_hid || vm->get_cid() != source_cid ||
                vm->get_ds_id() != dsid || vm->history_sequence() != sequence)
            { att.resp_msg = "Native adoption source or owner changed or is not a settled running VM"; response(Request::ACTION, vid, att); return; }
            auto owner = Nebula::instance().get_upool()->get_ro(expected_uid);
            if (!owner || !owner->isEnabled() || !owner->get_groups().count(expected_gid) ||
                !Nebula::instance().get_gpool()->get_ro(expected_gid))
            { att.resp_msg = "Native adoption owner or group is unavailable, disabled or inconsistent"; response(Request::ACTION, vid, att); return; }
            string before_xml;
            vm->to_xml(before_xml);
            ObjectXML before;
            if (before.update_from_str(before_xml) != 0 || before.count_nodes(
                    "/VM/TEMPLATE//*[starts-with(name(),'LAYERSENTRY_')]|"
                    "/VM/USER_TEMPLATE//*[starts-with(name(),'LAYERSENTRY_')]") != 0)
            { att.resp_msg = "Native VM already has LayerSentry markers or has ambiguous adoption material"; response(Request::ACTION, vid, att); return; }
            const vector<pair<string, string>> claims = {
                {"LAYERSENTRY_RESOURCE_ID", resource_id},
                {"LAYERSENTRY_TENANT_HASH", tenant_hash},
                {"LAYERSENTRY_ENVIRONMENT", environment},
                {"LAYERSENTRY_AUTONOMY_RESOURCE_CLASS", "NORMAL_VM"},
                {"LAYERSENTRY_QGA_REQUIRED", "NO"},
                {"LAYERSENTRY_WORKLOAD_AGENT_REQUIRED", "NO"},
                {"LAYERSENTRY_ADOPTION_REALM_UUID", realm_uuid},
                {"LAYERSENTRY_ADOPTION_GRANT_SHA256", grant_sha},
                {"LAYERSENTRY_ADOPTION_BASE_SHA256", expected},
                {"LAYERSENTRY_ADOPTION_NONCE", nonce}
            };
            auto source = Nebula::instance().get_hpool()->get(source_hid);
            if (!source || source->get_cluster_id() != source_cid)
            { att.resp_msg = "Native adoption source host changed cluster or is unavailable"; response(Request::ACTION, vid, att); return; }
            one_drs_operator::Journal journal;
            if (!journal.idle(vid, -1))
            { att.resp_msg = "Native VM has unresolved membership publication or unavailable journal"; response(Request::ACTION, vid, att); return; }
            string claim_xml = "<TEMPLATE>";
            for (const auto& claim : claims) claim_xml += tag(claim.first, claim.second);
            claim_xml += "</TEMPLATE>";
            if (vm->append_template(claim_xml, !att.is_admin(), att.resp_msg) != 0 ||
                !stamp_vm(*vm, nonce, "VM_ADOPT", reason, att.is_admin(), att.resp_msg))
            { response(Request::ACTION, vid, att); return; }
            for (const auto& claim : claims)
            {
                string actual;
                vm->get_user_template_attribute(claim.first, actual);
                if (actual != claim.second)
                { att.resp_msg = "Native restricted adoption fields did not accept the exact claim"; response(Request::ACTION, vid, att); return; }
            }
            // The VM lock binds authorization, the approved material and source
            // to this one-row claim. Adoption never sets resched or triggers work.
            if (vmpool->update(vm.get()) != 0)
            { att.resp_msg = "Native conditional adoption persistence is unresolved; inspect native readback"; response(Request::INTERNAL, vid, att); return; }
            response(Request::SUCCESS, vid, att);
            return;
        }
        if (action == VMAction::RESCHED)
        {
            if (!live_maintenance_configured())
            { att.resp_msg = "Checked maintenance requires native LIVE_RESCHEDS=1"; response(Request::ACTION, vid, att); return; }
            const int source_hid = params.getInt(3), source_cid = params.getInt(4);
            const int dsid = params.getInt(5), sequence = params.getInt(6);
            if (source_hid < 0 || source_cid < 0 || dsid < 0 || sequence < 0)
            { att.resp_msg = "Checked reschedule requires exact native source identities"; response(Request::RPC_API, vid, att); return; }
            if (vm->get_state() != VirtualMachine::ACTIVE || vm->get_lcm_state() != VirtualMachine::RUNNING ||
                vm->is_resched() || vm->get_lock_state() != PoolObjectSQL::ST_NONE ||
                !vm->hasHistory() || !vm->is_history_open() ||
                vm->get_hid() != source_hid || vm->get_cid() != source_cid ||
                vm->get_ds_id() != dsid || vm->history_sequence() != sequence)
            { att.resp_msg = "Native maintenance source changed or is not a settled running VM"; response(Request::ACTION, vid, att); return; }
            HostShareCapacity capacity;
            vm->get_capacity(capacity);
            if (vm->is_pinned() || !capacity.nodes.empty() || !capacity.pci.empty())
            { att.resp_msg = "Checked maintenance supports unpinned VMs without NUMA or PCI passthrough"; response(Request::ACTION, vid, att); return; }
            auto owner = Nebula::instance().get_upool()->get_ro(vm->get_uid());
            if (!owner || !owner->isEnabled() || !Nebula::instance().get_gpool()->get_ro(vm->get_gid()))
            { att.resp_msg = "Native maintenance VM owner is unavailable or disabled"; response(Request::ACTION, vid, att); return; }
            if (one_drs_production::migration_blocked(*vm))
            { att.resp_msg = "Native VM migration exclusion is active or ambiguous"; response(Request::ACTION, vid, att); return; }
            // Recompute the ordinary native placement requirements while the VM
            // remains locked. A failure changes no durable row and dispatches none.
            set<int> cluster_ids;
            if (vm->automatic_requirements(cluster_ids, att.resp_msg) != 0)
            { response(Request::ACTION, vid, att); return; }
            {
                // Existing lock direction is VM -> Host. Retain the source lock
                // through the one-row flag/receipt write, so re-enabling or moving
                // the host cannot race the reviewed maintenance boundary.
                auto source = Nebula::instance().get_hpool()->get(source_hid);
                if (!source || source->get_state() != Host::DISABLED || source->get_cluster_id() != source_cid)
                { att.resp_msg = "Native maintenance source is no longer disabled in the approved cluster"; response(Request::ACTION, vid, att); return; }
                one_drs_operator::Journal journal;
                if (!journal.idle(vid, -1))
                { att.resp_msg = "Native VM has unresolved membership publication or unavailable journal"; response(Request::ACTION, vid, att); return; }
                if (!stamp_vm(*vm, nonce, "VM_RESCHED", reason, att.is_admin(), att.resp_msg))
                { response(Request::ACTION, vid, att); return; }
                vm->set_resched(true);
                if (vmpool->update(vm.get()) != 0)
                { att.resp_msg = "Native conditional reschedule persistence is unresolved; inspect native readback"; response(Request::INTERNAL, vid, att); return; }
            }
            vm.reset();
            Nebula::instance().get_sm()->trigger_place();
            response(Request::SUCCESS, vid, att);
            return;
        }
        if (action == VMAction::BLOCK)
        {
            one_drs_operator::Journal journal;
            if(!journal.idle(vid,-1))
            {att.resp_msg="Native VM has unresolved membership publication or unavailable journal";response(Request::ACTION,vid,att);return;}
            const bool blocked = params.getBoolean(3);
            const string body = "<TEMPLATE>" + tag("ONEDRS_BLOCKED", blocked ? "YES" : "NO") +
                tag("ONEDRS_BLOCK_REASON", reason) + receipt_xml(nonce, blocked ? "VM_BLOCK" : "VM_UNBLOCK", reason) + "</TEMPLATE>";
            if (vm->append_template(body, !att.is_admin(), att.resp_msg) != 0)
            { response(Request::ACTION, vid, att); return; }
            string actual, actual_reason;
            vm->get_user_template_attribute("ONEDRS_BLOCKED", actual);
            vm->get_user_template_attribute("ONEDRS_BLOCK_REASON", actual_reason);
            if (actual != (blocked ? "YES" : "NO") || actual_reason != reason ||
                !stamp_vm(*vm, nonce, blocked ? "VM_BLOCK" : "VM_UNBLOCK", reason, att.is_admin(), att.resp_msg))
            { att.resp_msg = "Native restricted VM operator fields did not accept this request"; response(Request::ACTION, vid, att); return; }
            if (vmpool->update(vm.get()) != 0)
            { att.resp_msg = "Native conditional VM block persistence is unresolved"; response(Request::INTERNAL, vid, att); return; }
            response(Request::SUCCESS, vid, att);
            return;
        }
        const int gid = params.getInt(3);
        const string group_expected = params.getString(4);
        auto groups = Nebula::instance().get_vmgrouppool();
        auto group = groups->get(gid); // Existing order: VM -> native VMGroup.
        if (!group) { att.resp_id = gid; att.resp_obj = PoolObjectSQL::VMGROUP; response(Request::NO_EXISTS, vid, att); return; }
        ec = current_authorization(*group, AuthRequest::USE, att);
        if (ec != Request::SUCCESS) { response(ec, vid, att); return; }
        one_drs_operator::Journal journal;
        if(!journal.ready())
        {att.resp_msg="Native membership journal is unavailable";response(Request::INTERNAL,vid,att);return;}
        if (!group_condition(*group, group_expected, att) ||
            group->check_membership_change(vid, att.resp_msg) != 0)
        { response(Request::ACTION, vid, att); return; }

        ostringstream authority;
        authority << att.uid << ':' << att.gid;
        for(int id:att.group_ids)authority << ':' << id;
        const string authority_sha=one_util::sha256_digest(authority.str());
        if(action==VMAction::RECONCILE)
        {
            const auto stored=journal.for_group(gid);
            if(!stored||stored->state!="PREPARED"||stored->vm_id!=vid||
               stored->nonce!=params.getString(6)||stored->action!=params.getString(5)||
               stored->actor_uid!=att.uid||stored->authority!=authority_sha)
            {att.resp_msg="Native membership publication or original actor authority changed";response(Request::ACTION,vid,att);return;}
            const auto record=*stored;
            const bool vm_before=expected==record.vm_before,group_before=group_expected==record.group_before;
            if((!vm_before&&expected!=record.vm_after)||(!group_before&&group_expected!=record.group_after))
            {att.resp_msg="Native resources no longer match the exact recorded publication delta";response(Request::ACTION,vid,att);return;}
            const bool adding=record.action=="VMGROUP_MEMBER_ADD";
            int host=-1;
            if(VMGroup::placement_host(*vm,host,att.resp_msg)!=0||
               (adding&&host>=0&&group->check_placement(vid,host,record.role,att.resp_msg,-1,false)!=0))
            {response(Request::ACTION,vid,att);return;}
            if(group_before)
            {
                if((adding?group->add_vm(record.role,vid):group->del_vm(record.role,vid))!=0)
                {att.resp_msg="Recorded native role is unavailable";response(Request::ACTION,vid,att);return;}
                stamp_group(*group,record.nonce,record.action,record.reason);
            }
            if(vm_before)
            {
                if(!stamp_vm(*vm,record.nonce,record.action,record.reason,att.is_admin(),att.resp_msg))
                {response(Request::ACTION,vid,att);return;}
                if(adding)
                {auto va=new VectorAttribute("VMGROUP");va->replace("VMGROUP_ID",gid);va->replace("ROLE",record.role);vm->set_template_attribute(va);}
                else vm->remove_template_attribute("VMGROUP");
            }
            string after;
            if(!vm_digest(*vm,after,att.resp_msg)||after!=record.vm_after||group->placement_sha256()!=record.group_after)
            {att.resp_msg="Reconstructed native publication differs from the durable approved delta";response(Request::ACTION,vid,att);return;}
            // Each original row has its own durable intent. A reconciliation
            // barrier forces a fresh object reload before any missing row can
            // be written. No unrelated UNKNOWN state or old lease is cleared.
            one_drs_admission::MutationScope publication;
            if (!publication.ready())
            {publication.finish(0);att.resp_msg="Native membership authority requires fresh canonical readback";response(Request::INTERNAL,vid,att);return;}
            {
                one_drs_admission::OperatorWriteScope exact(*vm, gid, record.to_xml(), journal.persisted_body());
                if((group_before&&groups->update(group.get())!=0)||(vm_before&&vmpool->update(vm.get())!=0))
                {publication.finish(-1);att.resp_msg="Native membership reconciliation remains unresolved";response(Request::INTERNAL,vid,att);return;}
            }
            auto actual_group=groups->get_ro(gid);auto actual_vm=vmpool->get_ro(vid);
            string actual_vm_sha;
            if(!actual_group||!actual_vm||actual_group->placement_sha256()!=record.group_after||
               !vm_digest(*actual_vm,actual_vm_sha,att.resp_msg)||actual_vm_sha!=record.vm_after)
            {publication.finish(-1);att.resp_msg="Native reconciled row readback is unavailable or changed";response(Request::INTERNAL,vid,att);return;}
            if(publication.finish(0)!=0)
            {att.resp_msg="Native row persistence acknowledged but reserve metadata remains unresolved";response(Request::INTERNAL,vid,att);return;}
            if(!journal.acknowledge(record.nonce,nonce,reason,att.resp_msg))
            {response(Request::INTERNAL,vid,att);return;}
            response(Request::SUCCESS,vid,att);
            return;
        }
        if(!journal.idle(vid,gid))
        {att.resp_msg="An existing native membership publication must be reconciled first";response(Request::ACTION,vid,att);return;}
        auto membership = vm->get_template_attribute("VMGROUP");
        string role;
        int current_host = -1;
        if (VMGroup::placement_host(*vm, current_host, att.resp_msg) != 0)
        { response(Request::ACTION, vid, att); return; }
        const bool adding = action == VMAction::MEMBER_ADD;
        if (adding)
        {
            role = params.getString(5);
            if (membership || !bounded_text(role, 128, true))
            { att.resp_msg = "VM already belongs to a native group, or role is invalid"; response(Request::ACTION, vid, att); return; }
            for (auto existing : group->roles())
                if (existing->name() != role && existing->get_vms().count(vid) != 0)
                { att.resp_msg = "Native group records the VM in another role"; response(Request::ACTION, vid, att); return; }
            if (current_host >= 0 && group->check_placement(vid, current_host, role, att.resp_msg, -1, false) != 0)
            { response(Request::ACTION, vid, att); return; }
        }
        else
        {
            int actual_gid = -1;
            if (!membership || membership->vector_value("VMGROUP_ID", actual_gid) != 0 || actual_gid != gid)
            { att.resp_msg = "Native VM membership changed after operator review"; response(Request::ACTION, vid, att); return; }
            role = membership->vector_value("ROLE");
        }
        const string opname = adding ? "VMGROUP_MEMBER_ADD" : "VMGROUP_MEMBER_REMOVE";
        if (!stamp_vm(*vm, nonce, opname, reason, att.is_admin(), att.resp_msg))
        { att.resp_msg = "Native restricted operator receipt was refused"; response(Request::ACTION, vid, att); return; }
        if ((adding ? group->add_vm(role, vid) : group->del_vm(role, vid)) != 0)
        { att.resp_msg = "Native VMGroup role does not exist"; response(Request::ACTION, vid, att); return; }
        stamp_group(*group, nonce, opname, reason);
        if (adding)
        {
            auto va = new VectorAttribute("VMGROUP");
            va->replace("VMGROUP_ID", gid); va->replace("ROLE", role);
            vm->set_template_attribute(va);
        }
        else vm->remove_template_attribute("VMGROUP");
        // No native locks or ACL calls are acquired below this point. A failed
        // second row remains an explicitly unresolved native membership, which
        // the existing reverse-consistency guard excludes from placement.
        one_drs_admission::MutationScope publication;
        if (!publication.ready())
        { publication.finish(0); att.resp_msg = "Native membership publication metadata is unresolved"; response(Request::INTERNAL, vid, att); return; }
        one_drs_operator::Publication record;
        record.vm_id=vid;record.group_id=gid;record.actor_uid=att.uid;record.authority=authority_sha;
        record.nonce=nonce;record.action=opname;record.reason=reason;record.role=role;
        record.vm_before=expected;record.group_before=group_expected;record.group_after=group->placement_sha256();
        if(!vm_digest(*vm,record.vm_after,att.resp_msg)||!journal.prepare(record,att.resp_msg))
        {publication.finish(0);response(Request::INTERNAL,vid,att);return;}
        {
            one_drs_admission::OperatorWriteScope exact(*vm, gid, record.to_xml(), journal.persisted_body());
            if (groups->update(group.get()) != 0 || vmpool->update(vm.get()) != 0)
            { publication.finish(-1); att.resp_msg = "Native membership publication is unresolved; reconcile native readback before any retry"; response(Request::INTERNAL, vid, att); return; }
        }
        auto actual_group=groups->get_ro(gid);auto actual_vm=vmpool->get_ro(vid);
        string actual_vm_sha;
        if(!actual_group||!actual_vm||actual_group->placement_sha256()!=record.group_after||
           !vm_digest(*actual_vm,actual_vm_sha,att.resp_msg)||actual_vm_sha!=record.vm_after)
        {publication.finish(-1);att.resp_msg="Native membership rows do not match the recorded publication";response(Request::INTERNAL,vid,att);return;}
        if (publication.finish(0) != 0)
        { att.resp_msg = "Native membership epoch persistence is unresolved"; response(Request::INTERNAL, vid, att); return; }
        if(!journal.erase(nonce,att.resp_msg))
        {response(Request::INTERNAL,vid,att);return;}
        response(Request::SUCCESS, vid, att);
    }
private:
    VMAction action;
    size_t arguments;
};
}

void register_onedrs_operator_methods(const OneDRSMethodRegistrar& add_method)
{
    add_method("one.vm.onedrsmovepreflight",xmlrpc_c::methodPtr(
        new VMExplicitMove("one.vm.onedrsmovepreflight","A:siib",0,4)));
    add_method("one.vm.onedrsmovechecked",xmlrpc_c::methodPtr(
        new VMExplicitMove("one.vm.onedrsmovechecked","A:siss",1,4)));
    add_method("one.vm.onedrsmovereadback",xmlrpc_c::methodPtr(
        new VMExplicitMove("one.vm.onedrsmovereadback","A:sis",2,3)));
    const auto group = [&](const char* name, const char* signature, GroupAction action, size_t count)
    { add_method(name, xmlrpc_c::methodPtr(new GroupOperator(name, signature, action, count))); };
    group("one.vmgroup.operatorcapabilities", "A:s", GroupAction::CAPABILITIES, 1);
    group("one.vmgroup.operatorinfo", "A:si", GroupAction::INFO, 2);
    group("one.vmgroup.allocatechecked", "A:ssss", GroupAction::CREATE, 4);
    group("one.vmgroup.updatechecked", "A:sissss", GroupAction::UPDATE, 6);
    group("one.vmgroup.deletechecked", "A:sisss", GroupAction::DELETE, 5);
    group("one.vmgroup.roleaddchecked", "A:sissss", GroupAction::ROLE_ADD, 6);
    group("one.vmgroup.roleupdatechecked", "A:sisisss", GroupAction::ROLE_UPDATE, 7);
    group("one.vmgroup.roledeletechecked", "A:sisiss", GroupAction::ROLE_DELETE, 6);
    const auto vm = [&](const char* name, const char* signature, VMAction action, size_t count)
    { add_method(name, xmlrpc_c::methodPtr(new VMOperator(name, signature, action, count))); };
    vm("one.vm.onedrsoperatorinfo", "A:si", VMAction::INFO, 2);
    vm("one.vm.reschedchecked", "A:sisiiiiss", VMAction::RESCHED, 9);
    vm("one.vm.onedrsrecoverchecked", "A:sisiiiiibss", VMAction::RECOVER, 11);
    vm("one.vm.onedrsadoptchecked", "A:sisiissiiiisssssss", VMAction::ADOPT, 18);
    vm("one.vm.vmgroupaddchecked", "A:sisissss", VMAction::MEMBER_ADD, 8);
    vm("one.vm.vmgroupdelchecked", "A:sisisss", VMAction::MEMBER_REMOVE, 7);
    vm("one.vm.onedrsblockchecked", "A:sisbss", VMAction::BLOCK, 6);
    vm("one.vm.vmgroupreconcilechecked", "A:sisisssss", VMAction::RECONCILE, 9);
}
