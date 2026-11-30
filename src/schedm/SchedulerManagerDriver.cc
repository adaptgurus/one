/* -------------------------------------------------------------------------- */
/* Copyright 2002-2026, OpenNebula Project, OpenNebula Systems                */
/*                                                                            */
/* Licensed under the Apache License, Version 2.0 (the "License"); you may    */
/* not use this file except in compliance with the License. You may obtain    */
/* a copy of the License at                                                   */
/*                                                                            */
/* http://www.apache.org/licenses/LICENSE-2.0                                 */
/*                                                                            */
/* Unless required by applicable law or agreed to in writing, software        */
/* distributed under the License is distributed on an "AS IS" BASIS,          */
/* WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.   */
/* See the License for the specific language governing permissions and        */
/* limitations under the License.                                             */
/* -------------------------------------------------------------------------- */

#include "OneDRSSharedSecurity.h"
#include "SchedulerManagerDriver.h"
#include "SchedulerHostContext.h"
#include "OneDRSEligibility.h"
#include "OneDRSAdmission.h"
#include "OneDRSQuality.h"
#include "OneDRSQualifiedDriver.h"
#include "OneDRSMove.h"
#include "OneDRSMaterial.h"
#include "OneDRSFencedRecovery.h"
#include "OneDRSProduction.h"
#include "HostShareCapacity.h"
#include "VirtualMachineManager.h"
#include "VirtualMachineManagerDriver.h"
#include "PlanManager.h"
#include "PlanPool.h"
#include "SchedulerManagerMatch.h"

#include "AclManager.h"
#include "VMGroupPool.h"
#include "ClusterPool.h"
#include "Nebula.h"

#include <set>

SchedulerManagerDriver::SchedulerManagerDriver(const std::string& c,
        const std::string& a, int ct): Driver(c, a, ct)
{
    if (one_drs_qualified_driver::fixed_request(c, a))
    {
        auto launch = one_drs_qualified_driver::bind();
        fixed_spawn_(one_drs_qualified_driver::arguments(), one_drs_qualified_driver::environment(),
            [launch](std::string& error) { return launch->prepare(error); },
            [launch](pid_t child, std::string& error) { return launch->spawned(child, error); },
            [launch](pid_t child, std::string& error) { return launch->initialized(child, error); },
            [launch]() { launch->invalidate(); });
    }
    auto& nebula = Nebula::instance();

    vmpool = nebula.get_vmpool();
    hpool  = nebula.get_hpool();
    dspool = nebula.get_dspool();
    vnpool = nebula.get_vnpool();
    upool  = nebula.get_upool();
    clpool = nebula.get_clpool();
    vmgpool= nebula.get_vmgrouppool();
};

/* -------------------------------------------------------------------------- */

void SchedulerManagerDriver::place() const
{
    // All PLACE entry points share the native plan lock. Keep it through
    // input publication so an applying plan cannot race a second planner.
    // Pool observations below never acquire a cluster lock; the existing
    // native order remains plan -> VM/host -> admission.
    auto plan = Nebula::instance().get_planpool()->get(-1);
    if (!plan || plan->state() == PlanState::APPLYING || plan->generating()) return;
    std::string epoch, admission_error;
    if (one_drs_admission::capture_start(epoch, admission_error) != one_drs_admission::OK) return;
    SchedRequest sr(vmpool, hpool, dspool, vnpool, upool, clpool);

    if ( setup_place_pools(sr) == -1 )
    {
        return;
    }

    match(sr, "Cannot dispatch VM: ");
    if (!sr.reserve_error.empty()) return;

    // Protected PLACE must include the resident commitments in the same
    // matched clusters. They are context, never newly selected workload.
    std::set<int> clusters;
    bool protected_input = false;
    for (int hid : sr.match.match_host)
    {
        auto host = sr.hpool.get(hid);
        if (!host) return;
        clusters.insert(host->get_cluster_id());
        auto cluster = sr.clpool.get(host->get_cluster_id());
        if (!cluster) return;
        const int protection = one_drs_admission::protection_policy(*cluster, admission_error);
        if (protection != one_drs_admission::OK && protection != one_drs_admission::UNPROTECTED)
        { NebulaLog::info("SCM", admission_error); return; }
        protected_input = protected_input || protection == one_drs_admission::OK;
    }
    if (protected_input)
    {
        std::set<int> selected(sr.vmpool.ids.begin(), sr.vmpool.ids.end());
        std::set<int> all = selected;
        for (int cid : clusters)
        {
            std::vector<int> resident;
            if (vmpool->get_cluster_vms(-1, -1, cid, resident) != 0) return;
            for (int vid : resident)
            {
                // A nonselected UNKNOWN VM with exact current physical fence
                // custody remains a commitment on its failed source, but is
                // not surviving demand. Serialize it separately for native
                // reserve reconciliation; never silently discard its capacity.
                if (sr.reserve_recovery_only && !selected.count(vid))
                {
                    auto vm = sr.vmpool.get(vid);
                    auto cluster = sr.clpool.get(cid);
                    bool only = false;
                    if (!vm || !cluster || !one_drs_production::policy(*cluster, only, admission_error)) return;
                    if (only && vm->get_state() == VirtualMachine::ACTIVE &&
                        vm->get_lcm_state() == VirtualMachine::UNKNOWN)
                    {
                        // Group expansion is inventory, never authorization to
                        // recover an unselected member. Retain its canonical
                        // membership while removing only optimizer demand.
                        if (sr.match.requirements.count(vid))
                        {
                            NebulaLog::info("SCM", "Stranded resident overlaps native recovery requirements");
                            return;
                        }
                        int source_hid = -1;
                        one_drs_fence_proof::Proof proof;
                        if (one_drs_fenced_recovery::known_source(*vm, source_hid, admission_error, -1, &proof) != one_drs_fenced_recovery::KNOWN ||
                            !proof.survivor_scope) return;
                        auto source = sr.hpool.get(source_hid);
                        if (!source || source->get_state() != Host::ERROR || source->get_cluster_id() != cid ||
                            !source->get_vm_ids().count(vid)) return;
                        sr.reserve_stranded.insert(vid);
                        sr.match.vms.erase(vid);
                        if (vm->vmgroup_id() >= 0)
                            sr.match.match_vmgroups.insert(vm->vmgroup_id());
                        continue;
                    }
                }
                all.insert(vid);
                if (!selected.count(vid)) sr.reserve_background.insert(vid);
            }
        }
        sr.vmpool.ids.assign(all.begin(), all.end());
        match(sr, "Protected placement context: ");
        if (!sr.reserve_error.empty()) return;
        for (int vid : sr.reserve_background)
        {
            if (!sr.match.is_host_matched(vid) || !sr.match.is_ds_matched(vid) || !sr.match.is_net_matched(vid))
            {
                log_vm(vid, "Protected placement cannot prove complete resident eligibility");
                return;
            }
        }
    }

    if (sr.match.vms.empty())
    {
        return;
    }
    // Canonical groups are serialized separately. A stranded member must
    // never become a selected action or an optimizer capacity requirement.
    for (int vid : sr.reserve_stranded)
        if (sr.match.vms.count(vid) || sr.match.requirements.count(vid))
            return;

    std::ostringstream oss;

    if (scheduler_message(sr, oss) != 0)
    {
        return;
    }

    one_drs_admission::InputBinding binding;
    if (one_drs_admission::bind_input("PLACE", -1, epoch, oss.str(), binding, admission_error) != one_drs_admission::OK)
    { NebulaLog::info("SCM", admission_error); return; }
    auto message = oss.str();
    const auto close = message.rfind("</SCHEDULER_DRIVER_ACTION>");
    if (close == std::string::npos) return;
    message.insert(close, binding.to_xml());
    oss.str(""); oss.clear(); oss << message;
    place(oss);
}

void SchedulerManagerDriver::optimize(int cluster_id, const std::string& request_nonce,
                                       const std::string& expected_template) const
{
    const bool checked = !request_nonce.empty();
    auto planm = Nebula::instance().get_planm();
    const auto complete = [&](bool noop, const std::string& error)
    {
        if (checked) planm->finish_generate(cluster_id, request_nonce, noop, error);
    };
    if (checked)
    {
        auto plan = Nebula::instance().get_planpool()->get_ro(cluster_id);
        if (!plan || !plan->generating() || plan->request().nonce != request_nonce ||
            plan->request().template_sha256 != expected_template) return;
    }
    std::string epoch, admission_error;
    if (one_drs_admission::capture_start(epoch, admission_error) != one_drs_admission::OK)
    { complete(false, admission_error); return; }
    SchedRequest sr(vmpool, hpool, dspool, vnpool, upool, clpool);
    const int setup = setup_optimize_pools(cluster_id, sr);
    if (setup != 0)
    {
        complete(setup == 1, "Native optimizer could not load the approved cluster resources");
        return;
    }
    auto policy_cluster = sr.clpool.get(cluster_id);
    if (!policy_cluster) { complete(false, "Native cluster policy is unavailable"); return; }
    const int protection = one_drs_admission::protection_policy(*policy_cluster, admission_error);
    if (protection != one_drs_admission::OK && protection != one_drs_admission::UNPROTECTED)
    { complete(false, admission_error); return; }
    match(sr, "Optimize: ");
    if (!sr.reserve_error.empty()) { complete(false, sr.reserve_error); return; }
    if (sr.match.vms.empty())
    {
        complete(false, "Native input has no eligible workload and destination matching the approved policy");
        return;
    }
    std::ostringstream oss;
    if (scheduler_message(sr, oss) != 0)
    {
        complete(false, "Native scheduler could not construct an authoritative optimizer input");
        return;
    }
    if (checked)
    {
        auto cluster = sr.clpool.get(cluster_id);
        if (!cluster || cluster->template_sha256() != expected_template)
        {
            complete(false, "Native cluster policy changed before optimizer dispatch");
            return;
        }
        // This nonce came from the durable checked request, never a late readback.
        auto message = oss.str();
        const std::string close = "</SCHEDULER_DRIVER_ACTION>";
        const auto pos = message.rfind(close);
        if (pos == std::string::npos)
        {
            complete(false, "Native optimizer input is malformed");
            return;
        }
        message.insert(pos, "<ONE_DRS_REQUEST><NONCE>" + request_nonce +
            "</NONCE><CLUSTER_ID>" + std::to_string(cluster_id) +
            "</CLUSTER_ID><TEMPLATE_SHA256>" + expected_template +
            "</TEMPLATE_SHA256></ONE_DRS_REQUEST>");
        oss.str(""); oss.clear(); oss << message;
    }
    std::string automation_context, qualification_sha256;
    if (!policy_cluster->optimizer_qualification_context(automation_context,
            qualification_sha256, admission_error))
    { complete(false, admission_error); return; }
    if (!automation_context.empty())
    {
        auto message = oss.str();
        const auto close = message.rfind("</SCHEDULER_DRIVER_ACTION>");
        if (close == std::string::npos)
        { complete(false, "Native optimizer input is malformed"); return; }
        message.insert(close, automation_context);
        oss.str(""); oss.clear(); oss << message;
    }
    one_drs_admission::InputBinding binding;
    if (one_drs_admission::bind_input("OPTIMIZE", cluster_id, epoch, oss.str(), binding,
            admission_error, qualification_sha256) != one_drs_admission::OK)
    { complete(false, admission_error); return; }
    // Retain the exact native bytes before transport binding insertion. The
    // optimizer may only complete this private, once-only record; it cannot
    // create native input custody from a later poll or a caller-built payload.
    if (!one_drs_quality::Store().prepare(oss.str(), binding, request_nonce,
                                         policy_cluster->template_sha256(), admission_error))
    {
        one_drs_admission::abandon_input(binding);
        complete(false, admission_error);
        return;
    }
    auto message = oss.str();
    const auto close = message.rfind("</SCHEDULER_DRIVER_ACTION>");
    if (close == std::string::npos) { complete(false, "Native optimizer input is malformed"); return; }
    message.insert(close, binding.to_xml());
    oss.str(""); oss.clear(); oss << message;
    optimize(cluster_id, oss);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void SchedulerManagerDriver::explicit_move(int cluster_id, int vm_id, int target, bool live,
                                           const std::string& nonce, const std::string& policy) const
{
    const auto refuse = [&](const std::string& error)
    { one_drs_move::scheduler_failed(nonce, error); };
    std::string epoch, error, token;
    if (!one_drs_admission::read_only_snapshot_token(token) ||
        one_drs_admission::capture_start(epoch,error)!=one_drs_admission::OK)
    { refuse("Native material authority is unavailable or busy"); return; }
    SchedRequest sr(vmpool,hpool,dspool,vnpool,upool,clpool);
    if (setup_optimize_pools(cluster_id,sr,true)!=0)
    { refuse("Native fixed-move inventory is unavailable"); return; }
    auto cluster=sr.clpool.get(cluster_id);
    if (!cluster || cluster->template_sha256()!=policy)
    { refuse("Native fixed-move policy changed"); return; }
    const int protection=one_drs_admission::protection_policy(*cluster,error);
    if (protection!=one_drs_admission::OK && protection!=one_drs_admission::UNPROTECTED)
    { refuse(error); return; }
    match(sr,"",true);
    const auto selected=sr.match.requirements.find(vm_id);
    if (!sr.reserve_error.empty() || !sr.match.vms.count(vm_id) ||
        selected==sr.match.requirements.end() || !selected->second.host_ids.count(target))
    { refuse("Fixed destination is outside the complete native hard matching input"); return; }
    std::ostringstream input;
    if (scheduler_message(sr,input)!=0)
    { refuse("Native fixed-move input could not be constructed"); return; }
    auto message=input.str();
    const auto close=message.rfind("</SCHEDULER_DRIVER_ACTION>");
    if (close==std::string::npos) { refuse("Invalid native scheduler envelope"); return; }
    message.insert(close,"<ONE_DRS_REQUEST><NONCE>"+nonce+"</NONCE><CLUSTER_ID>"+
        std::to_string(cluster_id)+"</CLUSTER_ID><TEMPLATE_SHA256>"+policy+
        "</TEMPLATE_SHA256></ONE_DRS_REQUEST><ONE_DRS_FIXED_MOVE><NONCE>"+nonce+
        "</NONCE><VM_ID>"+std::to_string(vm_id)+"</VM_ID><TARGET_HOST_ID>"+
        std::to_string(target)+"</TARGET_HOST_ID><LIVE>"+(live?"1":"0")+
        "</LIVE></ONE_DRS_FIXED_MOVE>");
    std::string closing_token;
    if (!one_drs_admission::read_only_snapshot_token(closing_token) || closing_token!=token ||
        !one_drs_move::scheduler_input(nonce,message,error))
    { refuse(error.empty()?"Native material changed during fixed-move capture":error); return; }
    one_drs_admission::InputBinding binding;
    if (one_drs_admission::bind_input("OPTIMIZE",cluster_id,epoch,message,binding,error)!=one_drs_admission::OK)
    { refuse(error); return; }
    message.insert(message.rfind("</SCHEDULER_DRIVER_ACTION>"),binding.to_xml());
    input.str("");input.clear();input<<message;
    // The normal, packaged native scheduler MAD computes the existing proof.
    // Its correlated result is intercepted before ordinary plan publication.
    optimize(cluster_id,input);
}

int SchedulerManagerDriver::scheduler_message(SchedRequest& sr, std::ostringstream& oss) const
{
    std::string temp;
    std::string context_error;
    std::set<int> context_host_ids;
    std::set<int> matched_cluster_ids;

    // Rescheduling/requirements filter destinations, not cluster membership.
    // Reuse the same authoritative cached pool; never add destinations to the
    // per-VM REQUIREMENTS produced by native authorization/match-making.
    const auto cluster_for = [&sr](int id)
    {
        auto host = sr.hpool.get(id);
        return host == nullptr ? -1 : host->get_cluster_id();
    };

    if (!scheduler_host_context(sr.hpool.ids, sr.match.match_host,
                                cluster_for, context_host_ids,
                                matched_cluster_ids, context_error))
    {
        NebulaLog::error("SCM", context_error);
        return -1;
    }

    oss << "<SCHEDULER_DRIVER_ACTION>";
    auto inventory_vms = sr.match.vms;
    inventory_vms.insert(sr.reserve_stranded.begin(), sr.reserve_stranded.end());
    // Reconcile both directions before hashing this native snapshot. In
    // particular, an unselected member on a fenced source is still a member
    // of exactly one canonical role; no policy or role is removed to make a
    // degraded placement feasible.
    std::map<int, std::unique_ptr<VMGroup>> input_groups;
    for (int gid : sr.match.match_vmgroups)
    {
        auto group = vmgpool->get_ro(gid);
        if (!group || group->check_consistency(context_error) != 0) return -1;
        std::set<int> members;
        for (auto role : group->roles())
        {
            for (int vid : role->get_vms())
            {
                if (!members.insert(vid).second || !inventory_vms.count(vid)) return -1;
                auto vm = sr.vmpool.get(vid);
                auto membership = vm ? vm->get_template_attribute("VMGROUP") : nullptr;
                int actual_gid = -1;
                if (!membership || membership->vector_value("VMGROUP_ID", actual_gid) != 0 ||
                    actual_gid != gid || membership->vector_value("ROLE") != role->name()) return -1;
            }
        }
        for (int vid : inventory_vms)
        {
            auto vm = sr.vmpool.get(vid);
            if (!vm) return -1;
            if (vm->vmgroup_id() == gid && !members.count(vid)) return -1;
        }
        input_groups.emplace(gid, std::move(group));
    }
    for (int vid : inventory_vms)
    {
        auto vm = sr.vmpool.get(vid);
        if (!vm) return -1;
        if (vm->get_template_attribute("VMGROUP") &&
            (vm->vmgroup_id() < 0 || !input_groups.count(vm->vmgroup_id()))) return -1;
        if (vm->get_template_attribute("VMGROUP") && !sr.match.requirements.count(vid) &&
            !sr.reserve_stranded.count(vid))
        {
            int hid = -1;
            if (VMGroup::placement_host(*vm, hid, context_error) != 0) return -1;
            if (hid < 0) sr.reserve_unplaced_groups.insert(vid);
        }
    }
    sr.vmpool.to_xml(oss, inventory_vms);
    sr.hpool.to_xml(oss, context_host_ids);

    // Include Image and System datastores to compute SELF LN/CP methods.
    dspool->dump(temp, "", 0, -1, false);
    oss << temp;
    sr.vnpool.to_xml(oss, sr.match.match_net);

    // Cluster policy identities remain bounded by actual matching candidates.
    sr.clpool.ids.assign(matched_cluster_ids.begin(), matched_cluster_ids.end());

    if ( sr.match.match_vmgroups.empty() )
    {
        oss << "<VM_GROUP_POOL/>";
    }
    else
    {
        oss << "<VM_GROUP_POOL>";

        for (int id: sr.match.match_vmgroups)
        {
            const auto found = input_groups.find(id);
            if (found != input_groups.end())
            {
                std::string grp_s;
                oss << found->second->to_xml(grp_s);
            }
            else return -1;
        }

        oss << "</VM_GROUP_POOL>";
    }

    sr.clpool.to_xml(oss);

    sr.match.to_xml(oss);

    // Bind each candidate to the same cached VM, target and policy objects
    // serialized above. The optimizer may only echo a native candidate token.
    oss << "<ONE_DRS_ELIGIBILITY>";
    for (const auto& entry : sr.match.requirements)
    {
        auto vm = sr.vmpool.get(entry.first);
        if (!vm || !vm->hasHistory()) continue;
        for (int hid : entry.second.host_ids)
        {
            auto host = sr.hpool.get(hid);
            auto cluster = host ? sr.clpool.get(host->get_cluster_id()) : nullptr;
            if (!host || !cluster) return -1;
            const VMGroup* group = nullptr;
            if (auto membership = vm->get_template_attribute("VMGROUP"))
            {
                int gid = -1;
                if (membership->vector_value("VMGROUP_ID", gid) != 0) return -1;
                const auto found = input_groups.find(gid);
                if (found == input_groups.end()) return -1;
                group = found->second.get();
            }
            const auto digest = one_drs_eligibility::identity(*vm, *host, *cluster, false, group);
            if (digest.empty()) return -1;
            oss << "<CANDIDATE><VM_ID>" << entry.first << "</VM_ID><HOST_ID>" << hid
                << "</HOST_ID><SHA256>" << digest << "</SHA256></CANDIDATE>";
        }
    }
    oss << "</ONE_DRS_ELIGIBILITY>";
    oss << "<ONE_DRS_CONTEXT><RECOVERY_ONLY>" << (sr.reserve_recovery_only ? 1 : 0)
        << "</RECOVERY_ONLY><BACKGROUND_VMS>";
    for (int vid : sr.reserve_background) oss << "<ID>" << vid << "</ID>";
    oss << "</BACKGROUND_VMS>";
    oss << "<LIVE_PINNED_VMS>";
    for (const auto& item : sr.match.requirements)
    {
        const auto vm = sr.vmpool.get(item.first);
        std::string custody_error;
        if (vm && vm->get_state() == VirtualMachine::ACTIVE && vm->get_lcm_state() == VirtualMachine::RUNNING &&
            !one_drs_shared_security::action_allowed(*vm, "MIGRATE", custody_error))
            oss << "<ID>" << item.first << "</ID>";
    }
    oss << "</LIVE_PINNED_VMS>";
    if (!sr.reserve_stranded.empty())
    {
        if (!sr.reserve_recovery_only) return -1;
        oss << "<STRANDED_VMS>";
        for (int vid : sr.reserve_stranded)
        {
            auto vm = sr.vmpool.get(vid);
            if (!vm || sr.match.requirements.count(vid) || sr.match.vms.count(vid) ||
                !context_host_ids.count(vm->get_hid())) return -1;
            HostShareCapacity demand;
            vm->get_capacity(demand);
            if (demand.cpu <= 0 || demand.mem <= 0) return -1;
            oss << "<VM><ID>" << vid << "</ID><HOST_ID>" << vm->get_hid()
                << "</HOST_ID><CPU_UNITS>" << demand.cpu << "</CPU_UNITS><MEM_KIB>"
                << demand.mem << "</MEM_KIB></VM>";
        }
        oss << "</STRANDED_VMS>";
    }
    if (!sr.reserve_unplaced_groups.empty())
    {
        oss << "<UNPLACED_GROUP_VMS>";
        for (int vid : sr.reserve_unplaced_groups) oss << "<ID>" << vid << "</ID>";
        oss << "</UNPLACED_GROUP_VMS>";
    }
    oss << "</ONE_DRS_CONTEXT>";

    std::vector<const VirtualMachine*> fence_vms;
    for (int vid : inventory_vms)
    {
        auto vm = sr.vmpool.get(vid);
        if (!vm) return -1;
        fence_vms.push_back(vm);
    }
    std::string fence_xml, fence_error;
    if (one_drs_fenced_recovery::snapshot(fence_vms, fence_xml, fence_error, sr.reserve_stranded) != one_drs_fenced_recovery::KNOWN)
    { NebulaLog::error("SCM", fence_error); return -1; }
    // This is inside the exact native message before bind_input hashes it.
    oss << fence_xml;

    oss << "</SCHEDULER_DRIVER_ACTION>";

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void SchedulerManagerDriver::log_vm(int id, const std::string& msg) const
{
    if (auto vm = vmpool->get(id))
    {
        vm->set_template_error_message("SCHED_MESSAGE", msg);

        vm->log("SCM", Log::ERROR, msg);

        vmpool->update(vm.get());
    }
}

void SchedulerManagerDriver::log_cluster(int cluster_id, const std::string& msg) const
{
    if (auto cluster = clpool->get(cluster_id))
    {
        cluster->set_error_message("SCM", "SCHED_MESSAGE", msg);

        clpool->update(cluster.get());
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int SchedulerManagerDriver::setup_place_pools(SchedRequest &sr) const
{
    // -------------------------------------------------------------------------
    // Setup VM pool with pending VMs
    // -------------------------------------------------------------------------
    if ( vmpool->get_pending(sr.vmpool.ids) != 0 || sr.vmpool.ids.empty() )
    {
        return -1;
    }

    // -------------------------------------------------------------------------
    // Host matching
    // -------------------------------------------------------------------------
    // Health inventory includes failed hosts. match_hosts independently keeps
    // the exact enabled destination classifier; this never widens candidates.
    int rc = hpool->list(sr.hpool.ids);

    if ( rc != 0 )
    {
        NebulaLog::error("SCM", "Error getting host list.");
        return -1;
    }
    else if ( sr.hpool.ids.empty() )
    {
        sr.vmpool.each_id([this](int id) {
            log_vm(id, "Cannot dispatch VM: No hosts enabled to run VMs");
        });
        return -1;
    }

    std::vector<int> recovery, ordinary;
    for (int vid : sr.vmpool.ids)
    {
        auto vm = sr.vmpool.get(vid);
        if (!vm) return -1;
        if (vm->get_state() == VirtualMachine::ACTIVE && vm->get_lcm_state() == VirtualMachine::UNKNOWN)
        {
            int source_hid = -1;
            std::string fence_error;
            if (!vm->is_resched() || one_drs_fenced_recovery::known_source(*vm, source_hid, fence_error) != one_drs_fenced_recovery::KNOWN)
            {
                log_vm(vid, "Fenced recovery is not admitted: " + fence_error);
                continue; // Never put an unverified UNKNOWN VM in ordinary PLACE.
            }
            auto source = sr.hpool.get(source_hid);
            if (!source || source->get_state() != Host::ERROR) return -1;
            auto cluster = clpool->get_ro(source->get_cluster_id());
            if (!cluster || !one_drs_production::eligible(*vm, *cluster, fence_error))
            {
                log_vm(vid, "Production recovery is held: " + fence_error);
                continue;
            }
            bool production = false;
            if (!one_drs_production::policy(*cluster, production, fence_error)) return -1;
            if (production && !one_drs_fenced_recovery::security_supported(*vm, -1, fence_error))
            {
                // Keep the VM in native UNKNOWN; a sibling with supported
                // security state may still recover using explicit stranded
                // accounting. Do not weaken the driver security gate.
                log_vm(vid, "Production recovery security state is held: " + fence_error);
                continue;
            }
            recovery.push_back(vid);
        }
        else ordinary.push_back(vid);
    }
    if (!recovery.empty())
    {
        sr.vmpool.ids = std::move(recovery);
        sr.reserve_recovery_only = true;
    }
    else sr.vmpool.ids = std::move(ordinary);
    if (sr.vmpool.ids.empty()) return -1;
    sr.merge_cluster_to_host();

    // -------------------------------------------------------------------------
    // Datastore matching (only for system ds)
    // -------------------------------------------------------------------------
    rc = dspool->list(sr.dspool.ids);

    if ( rc != 0 )
    {
        NebulaLog::error("SCM", "Error getting dastore list.");
        return -1;
    }

    for (auto it = sr.dspool.ids.begin(); it != sr.dspool.ids.end(); )
    {
        auto ds = dspool->get_ro(*it);

        if (!ds ||
            (ds->get_type() != Datastore::SYSTEM_DS) ||
            (ds->is_shared() && !ds->is_monitored())||
            (!ds->is_enabled()))
        {
            it = sr.dspool.ids.erase(it);
            continue;
        }
        else
        {
            sr.dspool.set(*it, std::move(ds));
            ++it;
        }
    }

    if ( sr.dspool.ids.empty() )
    {
        sr.vmpool.each_id([this](int id) {
            log_vm(id, "Cannot dispatch VM: No system datastores found to run VMs");
        });
        return -1;
    }

    // -------------------------------------------------------------------------
    // Virtual Network matching (only for NETWORK_MODE = auto)
    // -------------------------------------------------------------------------
    rc = vnpool->list(sr.vnpool.ids);

    if ( rc != 0 )
    {
        NebulaLog::error("SCM", "Error getting virtual network list.");
        return -1;
    }

    return 0;
}

int SchedulerManagerDriver::setup_optimize_pools(int cluster_id, SchedRequest& sr, bool read_only) const
{
    // -------------------------------------------------------------------------
    // Setup VM pool with pending VMs
    // -------------------------------------------------------------------------
    if (vmpool->get_cluster_vms(-1, -1, cluster_id, sr.vmpool.ids) != 0) return -1;
    if (sr.vmpool.ids.empty()) return 1; // authoritative empty workload set

    // -------------------------------------------------------------------------
    // Host matching
    // -------------------------------------------------------------------------
    std::string filter = "cid = " + std::to_string(cluster_id);

    if ( hpool->search(sr.hpool.ids, filter) != 0 )
    {
        NebulaLog::error("SCM", "Optimize: error getting host list.");
        return -1;
    }
    else if ( sr.hpool.ids.empty() )
    {
        if (!read_only) log_cluster(cluster_id, "Optimize: No hosts enabled in cluster");
        return -1;
    }

    sr.merge_cluster_to_host();

    // -------------------------------------------------------------------------
    // Datastore matching (only for system ds)
    // -------------------------------------------------------------------------
    if (dspool->list(sr.dspool.ids) != 0)
    {
        NebulaLog::error("SCM", "Optimize: error getting dastore list.");
        return -1;
    }

    for (auto it = sr.dspool.ids.begin(); it != sr.dspool.ids.end(); )
    {
        auto ds = dspool->get_ro(*it);

        if (!ds ||
            (ds->get_type() != Datastore::SYSTEM_DS) ||
            (ds->is_shared() && !ds->is_monitored()) ||
            (!ds->is_enabled()) ||
            (ds->get_cluster_ids().count(cluster_id) == 0))
        {
            it = sr.dspool.ids.erase(it);
            continue;
        }
        else
        {
            sr.dspool.set(*it, std::move(ds));
            ++it;
        }
    }

    if ( sr.dspool.ids.empty() )
    {
        if (!read_only) log_cluster(cluster_id, "Optimize: No system datastores found in cluster");
        return -1;
    }

    // -------------------------------------------------------------------------
    // Virtual Network matching (only for NETWORK_MODE = auto)
    // -------------------------------------------------------------------------
    if (vnpool->list(sr.vnpool.ids) != 0)
    {
        NebulaLog::error("SCM", "Optimize: error getting virtual network list.");
        return -1;
    }

    sr.clpool.ids.push_back(cluster_id);

    return 0;
}

// -----------------------------------------------------------------------------
// -----------------------------------------------------------------------------
// Match-making functions for hosts, system ds and vnets
// -----------------------------------------------------------------------------
// -----------------------------------------------------------------------------

static std::string * build_requirements(std::string& ar, std::string& r)
{
    std::string *req = &r;

    if (!r.empty())
    {
        if (!ar.empty())
        {
            std::ostringstream oss;

            oss << ar << " & ( " << r << " )";

            r = oss.str();
        }
    }
    else if (!ar.empty())
    {
        req = &ar;
    }

    return req;
}

// -----------------------------------------------------------------------------

static int authorize(VirtualMachine * vm,
                      PoolObjectSQL *obj,
                      AuthRequest::Operation op,
                      SchedPool<UserPool, User>& upool)
{
    static auto aclm = Nebula::instance().get_aclm();

    if (vm->get_uid() == 0 || vm->get_gid() == 0 )
    {
        return 1;
    }

    PoolObjectAuth perms;

    obj->get_permissions(perms);

    User * user = upool.get(vm->get_uid());

    if (user == nullptr)
    {
        return 2;
    }

    if(!aclm->authorize(vm->get_uid(), user->get_groups(), perms, op))
    {
        return 0;
    }

    return 1;
}

// -----------------------------------------------------------------------------
// -----------------------------------------------------------------------------

static int match_hosts(SchedRequest& sr, VirtualMachine * vm, std::string& error);

static int match_system_ds(SchedRequest& sr, VirtualMachine * vm, std::string& error);

static int match_networks(SchedRequest& sr, VirtualMachine * vm, std::string& error);

static AuthRequest::Operation get_vm_auth_op(VMActions::Action action);

void SchedulerManagerDriver::match(SchedRequest& sr, const std::string& ebase, bool read_only) const
{
    int rc;
    std::string error;

    for(int vm_id: sr.vmpool.ids)
    {
        VirtualMachine * vm = sr.vmpool.get(vm_id);

        if ( vm == nullptr )
        {
            continue;
        }

        auto action = vm->is_resched() ? VMActions::MIGRATE_ACTION : VMActions::DEPLOY_ACTION;
        auto auth_op = get_vm_auth_op(action);
        auto lock_state = static_cast<int>(vm->get_lock_state());

        // Skip VM if it is locked, respecting the auth_op
        if (lock_state > 0 && lock_state <= auth_op)
        {
            continue;
        }

        rc = match_hosts(sr, vm, error);

        if ( rc == -1 )
        {
            if (!read_only && !error.empty())
            {
                log_vm(vm_id, ebase + error);
            }

            continue;
        }

        rc = match_system_ds(sr, vm, error);

        if ( rc == -1 )
        {
            if (!read_only && !error.empty())
            {
                log_vm(vm_id, ebase + error);
            }

            continue;
        }

        rc = match_networks(sr, vm, error);

        if ( rc == -1 )
        {
            if (!read_only && !error.empty())
            {
                log_vm(vm_id, ebase + error);
            }

            continue;
        }

        int gid = vm->vmgroup_id();

        if ( gid != -1 )
        {
            sr.match.match_vmgroups.insert(gid);
        }
    }

    // Add all matched VMs to the match.vms set
    for (auto vid : sr.vmpool.ids)
    {
        if (sr.match.is_host_matched(vid) &&
            sr.match.is_ds_matched(vid) &&
            sr.match.is_net_matched(vid))
        {
            sr.match.vms.insert(vid);
        }
    }

    // Add all VMs in the VM groups to the match vms set
    for (auto gid : sr.match.match_vmgroups)
    {
        if (auto grp = vmgpool->get_ro(gid))
        {
            for (const auto r : grp->roles())
            {
                const auto& vms = r->get_vms();
                for (int vid : vms)
                    if (!sr.reserve_stranded.count(vid)) sr.match.vms.insert(vid);
            }
        }
    }
}

// -----------------------------------------------------------------------------
// -----------------------------------------------------------------------------
int match_hosts(SchedRequest& sr, VirtualMachine * vm, std::string& error)
{
    int n_auth  = 0;
    int n_match = 0;

    error.clear();
    one_drs_fence_proof::Proof recovery_proof;
    if (sr.reserve_recovery_only && vm->get_state() == VirtualMachine::ACTIVE &&
        vm->get_lcm_state() == VirtualMachine::UNKNOWN)
    {
        int source_hid = -1;
        if (one_drs_fenced_recovery::known_source(*vm, source_hid, error, -1, &recovery_proof) !=
            one_drs_fenced_recovery::KNOWN || source_hid != vm->get_hid())
        {
            if (error.empty()) error = "Native recovery proof no longer identifies the source";
            return -1;
        }
    }

    // -------------------------------------------------------------------------
    // Prepare VM requirements expression for Host matching
    // -------------------------------------------------------------------------
    std::string areqs, reqs;

    vm->get_user_template_attribute("SCHED_REQUIREMENTS", reqs);
    vm->get_template_attribute("AUTOMATIC_REQUIREMENTS", areqs);

    std::string *requirements = build_requirements(areqs, reqs);

    for (int host_id: sr.hpool.ids)
    {
        Host * host = sr.hpool.get(host_id);

        if (host == nullptr || host->get_state() != Host::MONITORED)
        {
            continue;
        }
        auto cluster = sr.clpool.get(host->get_cluster_id());
        bool production = false;
        std::string policy_error;
        if (!cluster || !one_drs_production::policy(*cluster, production, policy_error) ||
            !one_drs_production::host_ready(*host, production)) continue;

        // A C3 proof covers the source cluster, not another cluster with an
        // apparently identical policy. Keep production recovery in that scope.
        if (sr.reserve_recovery_only && vm->get_state() == VirtualMachine::ACTIVE &&
            vm->get_lcm_state() == VirtualMachine::UNKNOWN)
        {
            auto source_cluster = sr.clpool.get(vm->get_cid());
            bool source_production = false;
            if (!source_cluster || !one_drs_production::policy(*source_cluster, source_production, policy_error) ||
                (source_production && (host->get_cluster_id() != vm->get_cid() ||
                                      !one_drs_production::host_ready(*host, true)))) continue;
        }

        if (recovery_proof.survivor_scope)
        {
            if (!one_drs_fenced_recovery::target_permitted(recovery_proof, *host)) continue;
            auto driver = Nebula::instance().get_vmm()->get(host->get_vmm_mad());
            if (!driver || !driver->fenced_recovery_security_supported(vm, host, cluster, policy_error))
                continue;
        }

        // Qualified shared-state VMs retain cold recovery destinations while
        // their running allocation is pinned separately for live optimization.
        if (one_drs_shared_security::security_supported(*vm, host_id, policy_error) ==
            one_drs_shared_security::INVALID) continue;

        //VM cannot be migrated to its current Host
        if (vm->is_resched() &&
               (vm->hasHistory() && (vm->get_hid() == host->get_oid())))
        {
            continue;
        }

        // ---------------------------------------------------------------------
        // Check if user is authorized to deploy on the host
        // ---------------------------------------------------------------------
        int auth = authorize(vm, host, AuthRequest::MANAGE, sr.upool);

        if (auth == 0)
        {
            continue;
        }
        else if (auth == 2)
        {
            return -1; //user does not exists. stop host matching
        }

        n_auth++;

        // ---------------------------------------------------------------------
        // Check if user is authorized to deploy on the host
        // ---------------------------------------------------------------------
        if (!requirements->empty())
        {
            char * estr = nullptr;
            bool   matched;

            one_drs_material::RequirementTrace trace(*host);
            const int evaluated = host->eval_bool(*requirements, matched, &estr);
            std::string provenance_error;
            auto policy = sr.clpool.get(host->get_cluster_id());
            std::string protected_flag;
            if (policy) policy->xpath(protected_flag, "/CLUSTER/TEMPLATE/ONE_DRS/ENABLED", "");
            one_util::toupper(protected_flag);
            if ((protected_flag == "YES" || protected_flag == "TRUE" || protected_flag == "1") && !trace.supported(provenance_error))
            {
                if (estr) free(estr);
                error = sr.reserve_error = provenance_error;
                return -1;
            }
            if ( evaluated != 0 )
            {
                std::ostringstream oss;

                oss << "Error in SCHED_REQUIREMENTS: '" << *requirements
                    << "', error: " << estr;

                error = oss.str();

                free(estr);
                return -1;
            }

            if (matched == false)
            {
                continue;
            }
        }

        sr.match.add_host(vm->get_oid(), host_id);

        n_match++;
    }

    if (n_auth == 0)
    {
        error = "User is not authorized to use any host";
        return -1;
    }
    else if (n_match == 0)
    {
        error = "No host meets SCHED_REQUIREMENTS";
        return -1;
    }

    return 0;
}

// -----------------------------------------------------------------------------

static int protected_requirement(SchedRequest& sr, int vmid, std::string& error)
{
    const auto found = sr.match.requirements.find(vmid);
    if (found == sr.match.requirements.end()) return -1;
    bool protected_input = false;
    for (int hid : found->second.host_ids)
    {
        auto host = sr.hpool.get(hid);
        auto cluster = host ? sr.clpool.get(host->get_cluster_id()) : nullptr;
        if (!cluster) { error = sr.reserve_error = "Native destination cluster policy is unavailable"; return -1; }
        const int result = one_drs_admission::protection_policy(*cluster, error);
        if (result != one_drs_admission::OK && result != one_drs_admission::UNPROTECTED)
        { sr.reserve_error = error; return -1; }
        protected_input = protected_input || result == one_drs_admission::OK;
    }
    return protected_input ? 1 : 0;
}

int match_system_ds(SchedRequest& sr, VirtualMachine * vm, std::string& error)
{
    int n_auth  = 0;
    int n_match = 0;

    error.clear();

    if (vm->is_resched())
    {
        if (vm->hasHistory())
        {
            sr.match.add_ds(vm->get_oid(), vm->get_ds_id());
        }

        return 0;
    }

    // -------------------------------------------------------------------------
    // Prepare VM requirements expression for Host matching
    // -------------------------------------------------------------------------
    std::string areqs, reqs;

    vm->get_user_template_attribute("SCHED_DS_REQUIREMENTS", reqs);
    vm->get_template_attribute("AUTOMATIC_DS_REQUIREMENTS", areqs);

    std::string *requirements = build_requirements(areqs, reqs);

    for (int ds_id: sr.dspool.ids)
    {
        Datastore * ds = sr.dspool.get(ds_id);

        if (ds == nullptr)
        {
            continue;
        }

        // ---------------------------------------------------------------------
        // Check if user is authorized
        // ---------------------------------------------------------------------
        int auth = authorize(vm, ds, AuthRequest::USE, sr.upool);

        if (auth == 0)
        {
            continue;
        }
        else if (auth == 2)
        {
            return -1; //user does not exists. stop host matching
        }

        n_auth++;

        // ---------------------------------------------------------------------
        // Evaluate VM requirements
        // ---------------------------------------------------------------------
        if (!requirements->empty())
        {
            char * estr = nullptr;
            bool   matched;

            one_drs_material::RequirementTrace trace(*ds);
            const int evaluated = ds->eval_bool(*requirements, matched, &estr);
            const int protection = protected_requirement(sr, vm->get_oid(), error);
            std::string provenance_error;
            if (protection < 0 || (protection > 0 && !trace.supported(provenance_error)))
            {
                if (estr) free(estr);
                if (!provenance_error.empty()) error = sr.reserve_error = provenance_error;
                return -1;
            }
            if ( evaluated != 0 )
            {
                std::ostringstream oss;

                oss << "Error in SCHED_DS_REQUIREMENTS: '" << requirements
                    << "', error: " << estr;

                error = oss.str();

                free(estr);
                return -1;
            }

            if (matched == false)
            {
                continue;
            }
        }

        sr.match.add_ds(vm->get_oid(), ds_id);

        n_match++;
    }

    if (n_auth == 0)
    {
        error = "User is not authorized to use any system datastore";
        return -1;
    }
    else if (n_match == 0)
    {
        error = "No system datastore meets SCHED_DS_REQUIREMENTS";
        return -1;
    }

    return 0;
}

// -----------------------------------------------------------------------------

int match_networks(SchedRequest& sr, VirtualMachine * vm, std::string& error)
{
    error.clear();

    std::set<int> auto_ids;

    if ( vm->get_auto_nics(auto_ids) == 0 || vm->is_resched() )
    {
        return 0;
    }

    sr.match.init_net(vm->get_oid(), auto_ids);

    // -------------------------------------------------------------------------
    // Prepare VM requirements expression for VirtualNetwork matching
    // -------------------------------------------------------------------------
    std::string areqs;

    vm->get_template_attribute("AUTOMATIC_NIC_REQUIREMENTS", areqs);

    for (auto nic_id : auto_ids)
    {
        int n_auth  = 0;
        int n_match = 0;

        auto nic = vm->get_nic(nic_id);

        if ( nic == nullptr )
        {
            continue;
        }

        std::string reqs = nic->vector_value("SCHED_REQUIREMENTS");

        std::string *requirements = build_requirements(areqs, reqs);

        for (int net_id: sr.vnpool.ids)
        {
            VirtualNetwork * net = sr.vnpool.get(net_id);

            // -----------------------------------------------------------------
            // Check if user is authorized
            // -----------------------------------------------------------------
            int auth = authorize(vm, net, AuthRequest::USE, sr.upool);

            if (auth == 0)
            {
                continue;
            }
            else if (auth == 2)
            {
                return -1; //user does not exists. stop host matching
            }

            n_auth++;

            // -----------------------------------------------------------------
            // Evaluate VM requirements
            // -----------------------------------------------------------------
            if (!requirements->empty())
            {
                char * estr = nullptr;
                bool   matched;

                one_drs_material::RequirementTrace trace(*net);
                const int evaluated = net->eval_bool(*requirements, matched, &estr);
                const int protection = protected_requirement(sr, vm->get_oid(), error);
                std::string provenance_error;
                if (protection < 0 || (protection > 0 && !trace.supported(provenance_error)))
                {
                    if (estr) free(estr);
                    if (!provenance_error.empty()) error = sr.reserve_error = provenance_error;
                    return -1;
                }
                if ( evaluated != 0 )
                {
                    std::ostringstream oss;

                    oss << "Error in SCHED_NIC_REQUIREMENTS in NIC " << nic_id
                        << ": '" << requirements << "', error: " << estr;

                    error = oss.str();

                    free(estr);
                    return -1;
                }

                if (matched == false)
                {
                    continue;
                }
            }

            sr.match.add_net(vm->get_oid(), nic_id, net_id);

            n_match++;
        }

        if (n_auth == 0)
        {
            error = "User is not authorized to use any virtual network for NIC "
                    + std::to_string(nic_id);
            return -1;
        }
        else if (n_match == 0)
        {
            error = "No virtual network meets SCHED_NIC_REQUIREMENTS for NIC "
                    + std::to_string(nic_id);
            return -1;
        }

    }

    return 0;
}

// -----------------------------------------------------------------------------

static AuthRequest::Operation get_vm_auth_op(VMActions::Action action)
{
    auto& nd = Nebula::instance();

    AuthRequest::Operation auth_op;

    if (auto user = nd.get_upool()->get_ro(0))
    {
        auth_op = user->get_vm_auth_op(action);

        if (auth_op != AuthRequest::NONE)
        {
            return auth_op;
        }
    }

    if (auto group = nd.get_gpool()->get_ro(0))
    {
        auth_op = group->get_vm_auth_op(action);

        if (auth_op != AuthRequest::NONE)
        {
            return auth_op;
        }
    }

    auth_op = nd.get_vm_auth_op(action);

    if (auth_op != AuthRequest::NONE)
    {
        return auth_op;
    }

    return AuthRequest::ADMIN;
}

