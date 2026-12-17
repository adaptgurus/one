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

#include "PlanManager.h"
#include "Nebula.h"
#include "NebulaLog.h"
#include "RaftManager.h"
#include "SchedulerManager.h"
#include "VirtualMachinePool.h"
#include "Request.h"
#include "RequestAttributes.h"
#include "ClusterPool.h"
#include "PlanPool.h"
#include "Plan.h"
#include "VirtualMachineAPI.h"
#include "LifeCycleManager.h"
#include "HostPool.h"
#include "OneDRSEligibility.h"
#include "VMGroupPool.h"
#include "OneDRSAdmission.h"
#include "OneDRSMove.h"
#include "OneDRSSharedSecurity.h"
#include "OneDRSFencedRecovery.h"
#include "OneDRSProduction.h"
#include <algorithm>
#include <stdexcept>
#include "SchedulerDispatchGuard.h"
#include "DatastorePool.h"
#include "VirtualNetworkPool.h"

using namespace std;

namespace
{
bool protected_proof(const Plan& plan)
{
    return plan.admission_proof().present() &&
           plan.admission_proof().protection != "UNPROTECTED";
}

// Read-only shape gate before any action. API/LCM revalidate current eligibility.
int preflight_protected_shape(const Plan& plan, string& error, bool checked = false,
                              const one_drs_move::Record* move = nullptr)
{
    const bool protected_plan = protected_proof(plan);
    if (!protected_plan && !checked) return 0;
    auto& nd = Nebula::instance();
    set<int> seen;
    map<int, map<int, int>> group_prefix;
    for (const auto& action : plan.actions())
    {
        auto vm = nd.get_vmpool()->get_ro(action.vm_id());
        auto host = nd.get_hpool()->get_ro(action.host_id());
        if (!vm || !host || host->get_state() != Host::MONITORED ||
            (protected_plan && action.ds_id() < 0) || !seen.insert(action.vm_id()).second)
        {
            error = "Protected native plan has an unavailable target, unresolved datastore or repeated VM";
            return -1;
        }
        auto cluster = nd.get_clpool()->get_ro(host->get_cluster_id());
        const bool selective = plan.cid() >= 0 ||
            plan.admission_proof().protection == "DEGRADED_RECOVERY";
        if (!cluster || !one_drs_production::scheduled_target(*vm,*host,*cluster,selective,error))
        {
            if (error.empty()) error = "Native destination policy unavailable";
            return -1;
        }
        if (plan.cid()>=0 && action.operation()=="migrate" &&
            one_drs_production::migration_blocked(*vm))
        {
            error="Native OneDRS migration exclusion is active or ambiguous";
            return -1;
        }
        HostShareCapacity capacity;
        vm->get_capacity(capacity);
        if (protected_plan && (vm->is_pinned() || !capacity.nodes.empty() || !capacity.pci.empty() ||
            vm->capacity_admission_pending() || vm->driver_request_pending()))
        {
            error = "Protected native plan requires settled unpinned VMs without PCI or NUMA admission";
            return -1;
        }
        if (protected_plan && action.operation() == "migrate")
        {
            const bool recovery = plan.admission_proof().protection == "DEGRADED_RECOVERY" &&
                                  vm->get_lcm_state() == VirtualMachine::UNKNOWN;
            if (!vm->hasHistory() || vm->get_state() != VirtualMachine::ACTIVE ||
                (vm->get_lcm_state() != VirtualMachine::RUNNING && !recovery) ||
                vm->is_previous_history_open() || vm->get_hid() == action.host_id() ||
                vm->get_cid() != host->get_cluster_id() || vm->get_ds_id() != action.ds_id())
            {
                error = "Protected migration requires a settled same-datastore cross-host native placement";
                return -1;
            }
            // Protected automatic DRS and checked manual plans use the same
            // managed-move gate for RUNNING guests. UNKNOWN recovery retains
            // its separate native signed fencing and security-state checks.
            if (!recovery && !vm->checked_migration_supported(action.host_id(),
                    host->get_cluster_id(), action.ds_id(), error,
                    plan.cid() == -1 && !checked))
                return -1;
        }
        else if (protected_plan && action.operation() == "deploy")
        {
            vector<VectorAttribute*> disks;
            vm->get_template_attribute("DISK", disks);
            bool volatile_disk = false;
            for (auto disk : disks)
            {
                const auto type = disk->vector_value("TYPE");
                volatile_disk = volatile_disk || type == "SWAP" || type == "FS";
            }
            if ((vm->get_state() != VirtualMachine::HOLD && vm->get_state() != VirtualMachine::PENDING) ||
                vm->get_lcm_state() != VirtualMachine::LCM_INIT || vm->is_history_open() ||
                vm->get_template_attribute("NIC_AUTO") || !action.nics().empty() || volatile_disk)
            {
                error = "Protected initial placement currently requires unplaced HOLD/PENDING, fixed NICs and nonvolatile disks";
                return -1;
            }
        }
        else if (protected_plan)
        {
            error = "Protected native plans support only deploy and migrate actions";
            return -1;
        }
        if (auto membership = vm->get_template_attribute("VMGROUP"))
        {
            int gid = -1, limit = -1;
            if (membership->vector_value("VMGROUP_ID", gid) != 0)
            {
                error = "Protected native VMGroup identity is malformed";
                return -1;
            }
            auto group = nd.get_vmgrouppool()->get_ro(gid);
            if (!group || (action.operation() == "migrate" &&
                nd.get_vmgrouppool()->migration_limit(host->get_cluster_id(), limit, error) != 0))
                return -1;
            auto& prefix = group_prefix[gid];
            std::vector<VMGroup::PlacementViolation> findings;
            if (group->check_placement(action.vm_id(), action.host_id(), membership->vector_value("ROLE"),
                                       error, limit, true, &prefix, move ? &findings : nullptr) != 0) return -1;
            if (move)
            {
                std::set<std::string> actual;
                for (const auto& finding : findings)
                    actual.insert(one_drs_move::violation_id(*group,action.vm_id(),action.host_id(),
                                                            finding.code,finding.peer_vm_id));
                if (move->snapshot.vm_id!=action.vm_id()||move->group_sha!=group->placement_sha256()||
                    actual!=move->request.waive)
                {error="Native placement findings changed before checked move admission";return -1;}
            }
            prefix[action.vm_id()] = action.host_id();
        }
    }
    return 0;
}

void fail_ready_actions(Plan& plan, const string& error)
{
    while (auto action = plan.get_next_action())
    {
        action->state(PlanState::ERROR);
        action->timestamp(time(nullptr));
        one_drs_move::action_result(plan,*action,false);
    }
    plan.check_completed();
    NebulaLog::error("PLM", error);
}

void finish_native_plan(Plan& plan)
{
    if (!protected_proof(plan) || plan.state() == PlanState::APPLYING ||
        plan.state() == PlanState::READY) return;
    string error;
    if (one_drs_admission::finish_plan(plan.cid(), plan.generation(),
            plan.state() == PlanState::DONE, error) != one_drs_admission::OK &&
        plan.state() == PlanState::DONE)
    {
        plan.state(PlanState::ERROR);
        NebulaLog::error("PLM", "Native terminal state has no valid reserve completion: " + error);
    }
}
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

PlanManager::PlanManager(time_t timer,
                         int    _max_actions_per_host,
                         int    _max_actions_per_cluster,
                         int    _live_resched,
                         int    _cold_migrate_mode,
                         int    _timeout,
                         int    _drs_interval,
                         const std::string& _dispatch_guard)
    : max_actions_per_host(_max_actions_per_host)
    , max_actions_per_cluster(_max_actions_per_cluster)
    , live_resched(_live_resched == 1)
    , cold_migrate_mode(_cold_migrate_mode)
    , action_timeout(_timeout)
    , drs_interval(_drs_interval)
    , drs_last(time(0))
{
    if (!_dispatch_guard.empty() && _dispatch_guard != "v1")
        throw std::runtime_error("Unsupported LAYERSENTRY_SCHED_DISPATCH_GUARD");
    dispatch_guard = _dispatch_guard == "v1";
    NebulaLog::info("PLM", dispatch_guard ? "LayerSentry dispatch guard required" :
                    "LayerSentry dispatch guard not configured; marked enrollment hosts held");
    NebulaLog::info("PLM", "Staring Plan Manager...");
    Plan identity;
    if (identity.renew_generation()) planning_instance = identity.generation();

    auto& nd = Nebula::instance();

    cluster_pool = nd.get_clpool();
    plan_pool    = nd.get_planpool();
    vm_pool      = nd.get_vmpool();

    if (_max_actions_per_host <= 0)
    {
        max_actions_per_host = 1;
    }

    if (_max_actions_per_cluster <= 0)
    {
        max_actions_per_cluster = 1;
    }

    if (cold_migrate_mode < 0 || cold_migrate_mode >2)
    {
        cold_migrate_mode = 0;
    }
    // No timer can observe partially initialized dispatch configuration.
    timer_thread.start(timer, [this]() {timer_action();});
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void PlanManager::finalize()
{
    NebulaLog::info("PLM", "Stopping Plan Manager...");

    timer_thread.stop();
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void PlanManager::add_plan(const string& xml)
{
    NebulaLog::ddebug("PLM", [&](std::ostream& log)
    {
        log << "Adding new plan:" << xml;
    });

    Plan plan;

    if (plan.from_xml(xml) != 0)
    {
        NebulaLog::error("PLM", "Error parsing plan XML:" + xml);
        return;
    }

    for (const auto& action : plan.actions())
    {
        if (action.state()!=PlanState::READY)
        {
            NebulaLog::error("PLM","Optimizer response contains a non-READY native action");
            return;
        }
    }

    if (plan.actions().empty() && plan.response_nonce().empty())
    {
        NebulaLog::debug("PLM", "Legacy plan has no actions, skipping...");
        return;
    }

    {
        // Cluster -> plan is the common order used by checked execution and deletion.
        // Hold both through policy validation and persistence of a computed plan.
        auto cluster = plan.cid() >= 0 ? cluster_pool->get(plan.cid()) : nullptr;
        if (plan.cid() >= 0 && !cluster)
        {
            NebulaLog::error("PLM", "Optimization plan for non-existent cluster " + to_string(plan.cid()));
            return;
        }
        auto cplan = plan_pool->get(plan.cid());
        if (!cplan)
        {
            NebulaLog::error("PLM", "Plan not found, unable to update plan for cluster " + to_string(plan.cid()));
            return;
        }
        if (cplan->execution_pending())
        {
            NebulaLog::info("PLM", "Cannot add plan. A plan is already in progress.");
            return;
        }
        std::string original_move_error;
        if(!one_drs_move::settle_completed(*cplan,original_move_error))
        {
            NebulaLog::info("PLM","Retaining original explicit move completion witness: "+original_move_error);
            return;
        }
        if (cplan->has_request() || !plan.response_nonce().empty())
        {
            if (!cplan->generating() || plan.response_nonce() != cplan->request().nonce)
            {
                NebulaLog::info("PLM", "Discarding unbound or stale checked optimizer response");
                return;
            }
            std::string automation_error;
            if (!cluster || !cluster->recommendations_qualified(automation_error) ||
                cluster->template_sha256() != cplan->request().template_sha256 ||
                plan.template_sha256() != cplan->request().template_sha256)
                cplan->generation_error("Cluster policy changed while generating recommendations");
            else if (!plan.response_error().empty())
                cplan->generation_error("Native optimizer could not produce recommendations");
            else if (!cplan->accept_generated(plan))
                cplan->generation_error("Unable to initialize generated recommendation identity");
            if (plan_pool->update(cplan.get()) != 0)
                NebulaLog::error("PLM", "Unable to persist checked generation result");
            // Checked Generate only publishes a result. It never dispatches actions.
            return;
        }
        std::string automation_error;
        if (cluster && !cluster->automation_qualified(automation_error))
        {
            NebulaLog::error("PLM", automation_error);
            return;
        }
        if (cluster && !plan.template_sha256().empty() &&
            plan.template_sha256() != cluster->template_sha256())
        {
            NebulaLog::error("PLM", "Discarding optimization plan computed against a stale cluster template");
            return;
        }
        if (cplan->from_xml(xml) != 0 || !cplan->renew_generation())
        {
            NebulaLog::error("PLM", "Unable to initialize generated plan identity");
            return;
        }
        const bool automatic = plan.cid() == -1 || cluster->automation() == Cluster::DrsAutomation::FULL;
        cplan->state(automatic ? PlanState::APPLYING : PlanState::READY);
        if (automatic)
        {
            string error;
            if (preflight_protected_shape(*cplan, error) != 0) fail_ready_actions(*cplan, error);
        }
        if (plan_pool->update(cplan.get()) != 0)
        {
            NebulaLog::error("PLM", "Unable to persist new plan");
            return;
        }
    }

    // Clear previous scheduling messages for all VM actions
    for (const auto& action : plan.actions())
    {
        if (auto vm = vm_pool->get(action.vm_id()))
        {
            string sched_message;

            vm->get_user_template_attribute("SCHED_MESSAGE", sched_message);

            if (sched_message.empty())
            {
                continue;
            }

            vm->set_template_error_message("SCHED_MESSAGE", "");

            vm_pool->update(vm.get());
        }
    }

    execute_plans();
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
static int start_check_plan(Plan& p, std::string& error)
{
    if(p.execution_pending())
    {error="Original native action custody remains unresolved";return -1;}
    if(!p.explicit_move_nonce().empty())
    {error="Explicit native move requires its original one-shot checked authorization";return -1;}
    if (p.has_request())
    {
        error = "Checked recommendation lifecycle requires planexecutechecked";
        return -1;
    }
    switch(p.state())
    {
        case PlanState::NONE:
            error = "Plan is not ready";
            return -1;
        case PlanState::APPLYING:
            error = "Plan is already applying";
            return -1;
        case PlanState::DONE:
            error = "Plan is already done";
            return -1;
        case PlanState::TIMEOUT:
            error = "Timed-out native plan requires original outcome reconciliation";
            return -1;
        case PlanState::ERROR:
            error = "Plan is in error state";
            return -1;
        default:
            break;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */

int PlanManager::start_plan(int cid, std::string& error)
{
    if (cid >= 0)
    {
        auto cluster = cluster_pool->get_ro(cid);
        if (!cluster || !cluster->automation_qualified(error))
        {
            if (error.empty()) error = "Native cluster automation authority is unavailable";
            return -1;
        }
    }
    if (auto plan = plan_pool->get(cid))
    {
        if (start_check_plan(*plan, error) == -1)
        {
            return -1;
        }

        if (preflight_protected_shape(*plan, error) != 0) return -1;
        const int admission = one_drs_admission::acquire_plan(*plan, error);
        if (admission != one_drs_admission::OK && admission != one_drs_admission::UNPROTECTED)
            return -1;
        plan->state(PlanState::APPLYING);
        if (plan_pool->update(plan.get()) != 0)
        {
            if (admission == one_drs_admission::OK)
            {
                string ignored;
                one_drs_admission::finish_plan(cid, plan->generation(), false, ignored);
            }
            error = "Unable to persist native plan execution";
            return -1;
        }
    }
    else
    {
        error = "Plan not found";
        return -1;
    }

    execute_plans();

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int PlanManager::start_plan_checked(int cid, const std::string& expected_plan_sha256,
                                    const std::string& expected_template_sha256,
                                    std::string& error)
{
    {
        // Match PlanDelete's lock order. The cluster stays locked through the
        // durable READY -> APPLYING transition, so policy and plan checks are atomic.
        auto cluster = cluster_pool->get(cid);
        if (!cluster)
        {
            error = "Cluster not found";
            return -1;
        }
        if (cluster->template_sha256() != expected_template_sha256)
        {
            error = "Cluster template changed; refresh and approve the current policy";
            return -1;
        }
        if (!cluster->recommendations_qualified(error)) return -1;
        auto plan = plan_pool->get(cid);
        if (!plan)
        {
            error = "Plan not found";
            return -1;
        }
        if (plan->template_sha256() != expected_template_sha256)
        {
            error = "Plan was not computed against the approved cluster template";
            return -1;
        }
        if (plan->validate_checked(expected_plan_sha256, error) != 0) return -1;
        std::set<int> vm_ids;
        for (const auto& action : plan->actions())
        {
            if (!vm_ids.insert(action.vm_id()).second)
            {
                error = "Checked migration plan contains repeated VM actions";
                return -1;
            }
            // Read-only preflight avoids taking VM locks under the cluster lock.
            // The API repeats this check under its VM lock before any mutation.
            auto vm = vm_pool->get_ro(action.vm_id());
            auto host = Nebula::instance().get_hpool()->get_ro(action.host_id());
            if (!vm || !host || !one_drs_move::idle(action.vm_id()) || host->get_cluster_id() != cid ||
                host->get_state() != Host::MONITORED)
            {
                error = "Checked migration plan VM/target host is unavailable in the approved cluster";
                return -1;
            }
            std::unique_ptr<VMGroup> group;
            if (auto membership = vm->get_template_attribute("VMGROUP"))
            {
                int gid = -1;
                if (membership->vector_value("VMGROUP_ID", gid) == 0)
                    group = Nebula::instance().get_vmgrouppool()->get_ro(gid);
            }
            if (!vm->checked_migration_supported(action.host_id(), cid, action.ds_id(), error) ||
                !one_drs_eligibility::validate(*vm, *host, *cluster,
                    action.eligibility_sha256(), false, error, nullptr, group.get()))
            {
                return -1;
            }
        }
        if (preflight_protected_shape(*plan, error, true) != 0) return -1;
        const int admission = one_drs_admission::acquire_plan(*plan, error);
        if (admission != one_drs_admission::OK && admission != one_drs_admission::UNPROTECTED)
            return -1;
        if (plan->start_checked(expected_plan_sha256, error) != 0)
        {
            if (admission == one_drs_admission::OK)
            {
                string ignored;
                one_drs_admission::finish_plan(cid, plan->generation(), false, ignored);
            }
            return -1;
        }
        if (plan_pool->update(plan.get()) != 0)
        {
            if (admission == one_drs_admission::OK)
            {
                string ignored;
                one_drs_admission::finish_plan(cid, plan->generation(), false, ignored);
            }
            error = "Unable to persist approved plan execution";
            return -1;
        }
    }
    execute_plans();
    return 0;
}

void PlanManager::finish_generate(int cid, const std::string& nonce, bool noop,
                                  const std::string& error)
{
    auto cluster = cluster_pool->get(cid);
    if (!cluster) return;
    auto plan = plan_pool->get(cid);
    if (!plan || !plan->generating() || plan->request().nonce != nonce) return;
    std::string automation_error;
    if (noop && cluster->recommendations_qualified(automation_error) &&
        cluster->template_sha256() == plan->request().template_sha256)
    {
        Plan response;
        const auto xml = "<PLAN><ID>" + std::to_string(cid) + "</ID><TEMPLATE_SHA256>" +
            plan->request().template_sha256 + "</TEMPLATE_SHA256><REQUEST_NONCE>" +
            nonce + "</REQUEST_NONCE></PLAN>";
        if (response.from_xml(xml) != 0 || !plan->accept_generated(response))
            plan->generation_error("Unable to persist an empty native recommendation");
    }
    else plan->generation_error(error.empty() ? "Native recommendation generation failed" : error);
    if (plan_pool->update(plan.get()) != 0)
        NebulaLog::error("PLM", "Unable to persist checked generation completion");
}

int PlanManager::start_explicit_move(const one_drs_move::Record& record,
                                    const std::string& token,const std::string& base,
                                    const std::string& xml,std::string& error)
{
    {
        // The same cluster -> plan order and existing native reserve owner as
        // ordinary checked APPLY. No new VM lock is acquired under these locks.
        auto cluster=cluster_pool->get(record.snapshot.cluster);
        auto plan=plan_pool->get(record.snapshot.cluster);
        Plan proposed;
        if(!cluster||!plan||proposed.from_xml(xml)!=0||
           proposed.cid()!=record.snapshot.cluster||proposed.actions().size()!=1||
           cluster->template_sha256()!=proposed.template_sha256()||
           !cluster->recommendations_qualified(error)||
           proposed.validate_checked(proposed.sha256(),error)!=0)
        {if(error.empty())error="Native move plan or current policy is unavailable";return -1;}
        const auto& action=proposed.actions().front();
        auto vm=vm_pool->get_ro(action.vm_id());
        auto host=Nebula::instance().get_hpool()->get_ro(action.host_id());
        std::unique_ptr<VMGroup> group;
        if(vm)if(auto member=vm->get_template_attribute("VMGROUP"))
        {
            int gid=-1;
            if(member->vector_value("VMGROUP_ID",gid)==0)
                group=Nebula::instance().get_vmgrouppool()->get_ro(gid);
        }
        if(!vm||!host||action.vm_id()!=record.snapshot.vm_id||action.host_id()!=record.snapshot.target||
           action.ds_id()!=record.snapshot.datastore||
           !vm->checked_migration_supported(action.host_id(),record.snapshot.cluster,action.ds_id(),error)||
           !one_drs_eligibility::validate(*vm,*host,*cluster,action.eligibility_sha256(),false,error,nullptr,group.get())||
           preflight_protected_shape(proposed,error,true,&record)!=0||
           !one_drs_move::publish_authority(record,token,base,*plan,proposed,error))return -1;
    }
    execute_plans();
    return 0;
}

void PlanManager::recover_generating_requests()
{
    std::vector<int> clusters;
    if (cluster_pool->list(clusters) != 0) return;
    for (int cid : clusters)
    {
        auto observed = plan_pool->get_ro(cid);
        if(!observed)continue;
        if(!observed->explicit_move_nonce().empty()&&observed->state()==PlanState::DONE)
        {
            auto cluster=cluster_pool->get(cid);
            auto plan=cluster?plan_pool->get(cid):nullptr;
            std::string error;
            if(plan&&!one_drs_move::settle_completed(*plan,error))
                NebulaLog::info("PLM","Original explicit move terminal journal remains held: "+error);
        }
        if (!observed->generating()) continue;
        const auto request = observed->request();
        const bool restarted = request.instance != planning_instance;
        const bool expired = time(nullptr) - request.started_at >= 600;
        if (restarted || expired)
            finish_generate(cid, request.nonce, false, restarted
                ? "Native planner restarted before generation completed; submit a new approved request"
                : "Native optimizer response timed out; submit a new approved request");
    }
}

void PlanManager::timer_action()
{
    auto& nd = Nebula::instance();
    RaftManager * raftm = nd.get_raftm();

    if (!ready.load() || !raftm || (!raftm->is_leader() && !raftm->is_solo()))
    {
        return;
    }

    NebulaLog::info("PLM", "Starting Plan Manager timer action...");

    recover_generating_requests();
    one_drs_move::reconcile_undispatched();
    execute_plans();

    // Periodically run DRS (Cluster optimization) for all clusters
    if (drs_interval > 0 && time(0) - drs_last >= drs_interval)
    {
        drs_last = time(0);

        vector<int> clusters;
        cluster_pool->list(clusters);

        for (auto cid : clusters)
        {
            if (auto cluster = cluster_pool->get_ro(cid))
            {
                std::string automation_error;
                if (cluster->automation() == Cluster::DrsAutomation::MANUAL ||
                    !cluster->automation_qualified(automation_error))
                {
                    continue;
                }

                if (auto plan = plan_pool->get_ro(cid))
                {
                    if (plan->execution_pending())
                    {
                        continue;
                    }

                    nd.get_sm()->trigger_optimize(cid);
                }
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

namespace {
std::string dispatch_host(int id)
{
    if (id < 0) return "null";
    auto host = Nebula::instance().get_hpool()->get_ro(id);
    if (!host) throw std::runtime_error("dispatch host disappeared");
    std::string templ;
    host->template_to_xml(templ);
    auto q = SchedulerDispatchGuard::quote;
    return "{\"id\":"+std::to_string(id)+",\"name\":"+q(host->get_name())+
        ",\"cluster_id\":"+std::to_string(host->get_cluster_id())+
        ",\"state\":"+std::to_string(host->get_state())+
        ",\"im_mad\":"+q(host->get_im_mad())+",\"vm_mad\":"+q(host->get_vmm_mad())+
        ",\"template_xml\":"+q(templ)+",\"native_incarnation\":"+q(host->get_fence_incarnation())+"}";
}

std::string dispatch_resources(const std::set<int>& datastore_ids,const std::set<int>& network_ids)
{
    auto q=SchedulerDispatchGuard::quote;
    std::ostringstream out;out<<"{\"datastores\":[";
    bool comma=false;
    for(int id:datastore_ids)
    {
        auto ds=Nebula::instance().get_dspool()->get_ro(id);
        if(!ds) throw std::runtime_error("selected datastore disappeared");
        std::string xml,templ;ds->to_xml(xml);ds->template_to_xml(templ);
        ObjectXML object(xml);int state=-1;object.xpath(state,"/DATASTORE/STATE",-1);
        if(state<0) throw std::runtime_error("datastore state is absent");
        if(comma) out<<",";
        comma=true;
        out<<"{\"id\":"<<id<<",\"name\":"<<q(ds->get_name())<<",\"owner_id\":"<<ds->get_uid()
           <<",\"group_id\":"<<ds->get_gid()<<",\"state\":"<<state<<",\"type\":"<<ds->get_type()
           <<",\"ds_mad\":"<<q(ds->get_ds_mad())<<",\"tm_mad\":"<<q(ds->get_tm_mad())
           <<",\"base_path\":"<<q(ds->get_base_path())<<",\"template_xml\":"<<q(templ)<<",\"clusters\":[";
        bool sep=false;for(int cid:ds->get_cluster_ids()){if(sep)out<<",";sep=true;out<<cid;}
        out<<"]}";
    }
    out<<"],\"vnets\":[";comma=false;
    for(int id:network_ids)
    {
        auto net=Nebula::instance().get_vnpool()->get_ro(id);
        if(!net) throw std::runtime_error("selected network disappeared");
        std::string xml,templ,driver,bridge,bridge_type;
        net->to_xml(xml);net->template_to_xml(templ);ObjectXML object(xml);
        object.xpath(driver,"/VNET/VN_MAD",std::string(""));
        object.xpath(bridge,"/VNET/BRIDGE",std::string(""));
        object.xpath(bridge_type,"/VNET/BRIDGE_TYPE",std::string(""));
        if(comma) out<<",";
        comma=true;
        out<<"{\"id\":"<<id<<",\"name\":"<<q(net->get_name())<<",\"owner_id\":"<<net->get_uid()
           <<",\"group_id\":"<<net->get_gid()<<",\"state\":"<<net->get_state()
           <<",\"parent\":"<<net->get_parent()<<",\"driver\":"<<q(driver)<<",\"bridge\":"<<q(bridge)
           <<",\"bridge_type\":"<<q(bridge_type)<<",\"template_xml\":"<<q(templ)<<",\"clusters\":[";
        bool sep=false;for(int cid:net->get_cluster_ids()){if(sep)out<<",";sep=true;out<<cid;}
        out<<"]}";
    }
    out<<"]}";return out.str();
}
std::string dispatch_action(int plan_id,const PlanAction& action,const VirtualMachine* locked=nullptr, const std::string& generation="", bool fenced_source=false)
{
    std::unique_ptr<VirtualMachine> snapshot;
    if (!locked) {snapshot=Nebula::instance().get_vmpool()->get_ro(action.vm_id());locked=snapshot.get();}
    const auto* vm=locked;
    if (!vm) throw std::runtime_error("dispatch VM disappeared");
    auto q = SchedulerDispatchGuard::quote;
    int source = vm->hasHistory() ? vm->get_hid() : -1;
    int source_ds = vm->hasHistory() ? vm->get_ds_id() : -1;
    std::set<int> datastore_ids,network_ids;
    if(action.ds_id()>=0)datastore_ids.insert(action.ds_id());
    if(source_ds>=0)datastore_ids.insert(source_ds);
    for(const auto& nic:action.nics())if(nic.second>=0)network_ids.insert(nic.second);
    std::ostringstream out;
    out<<"{\"plan_id\":"<<plan_id<<",\"action_id\":"<<action.id()<<",\"operation\":"<<q(action.operation())
       <<",\"generation\":"<<q(generation)<<",\"fenced_source\":"<<(fenced_source?"true":"false")<<",\"vm_id\":"<<action.vm_id()<<",\"datastore_id\":"<<action.ds_id()<<",\"nics\":[";
    bool comma=false;
    for (const auto& n:action.nics()) { if(comma) out<<",";
        comma=true;out<<"["<<n.first<<","<<n.second<<"]"; }
    out<<"],\"vm\":{\"name\":"<<q(vm->get_name())<<",\"state\":"<<vm->get_state()
       <<",\"lcm_state\":"<<vm->get_lcm_state()<<",\"source_host_id\":"<<source
       <<",\"source_datastore_id\":"<<source_ds<<",\"history_sequence\":"<<vm->history_sequence()
       <<",\"deploy_id\":"<<q(vm->get_deploy_id())<<",\"networks\":[";
    std::vector<const VectorAttribute*> networks;
    vm->get_template_attribute("NIC", networks);
    // Native aliases own distinct NIC_IDs and can reference additional
    // networks; include them (and PCI NICs) in the complete read set.
    std::vector<const VectorAttribute*> aliases, pci;
    vm->get_template_attribute("NIC_ALIAS", aliases);
    networks.insert(networks.end(), aliases.begin(), aliases.end());
    vm->get_template_attribute("PCI", pci);
    for (const auto* item : pci)
    {
        std::string type;
        if (item->vector_value("TYPE",type)==0 && type=="NIC") networks.push_back(item);
    }
    comma=false;
    for (const auto* nic:networks)
    {
        int id=-1, network=-1;
        if(nic->vector_value("NIC_ID",id) != 0) id=-1;
        if(nic->vector_value("NETWORK_ID",network) != 0) network=-1;
        if(network>=0)network_ids.insert(network);
        if(comma) out<<",";
        comma=true;
        out<<"["<<id<<","<<network<<"]";
    }
    out<<"],\"disks\":[";
    std::vector<const VectorAttribute*> disks;
    vm->get_template_attribute("DISK", disks);
    comma=false;
    for (const auto* disk:disks)
    {
        int image=-1, datastore=-1;std::string type,source_path;
        if(disk->vector_value("IMAGE_ID",image) != 0) image=-1;
        if(disk->vector_value("DATASTORE_ID",datastore) != 0) datastore=-1;
        if(datastore>=0)datastore_ids.insert(datastore);
        disk->vector_value("TYPE",type);
        bool source_present=disk->vector_value("SOURCE",source_path) == 0;
        if(comma) out<<",";
        comma=true;
        out<<"{\"image_id\":"<<image<<",\"datastore_id\":"<<datastore
           <<",\"type\":"<<q(type)<<",\"source_present\":"<<(source_present?"true":"false")<<"}";
    }
    out<<"]},\"source_host\":"<<dispatch_host(source)
       <<",\"target_host\":"<<dispatch_host(action.host_id())
       <<",\"resources\":"<<dispatch_resources(datastore_ids,network_ids)<<"}";
    return out.str();
}
}

namespace {
bool host_requires_enrollment_guard(int id)
{
    if (id < 0) return false;
    auto h = Nebula::instance().get_hpool()->get_ro(id);
    if (!h) return true;
    return one_drs_production::enrollment_guard_required(*h);
}
bool verified_guarded_fenced_source(const Plan& plan, const PlanAction& a,
                                    const VirtualMachine* locked=nullptr)
{
    if (plan.admission_proof().protection != "DEGRADED_RECOVERY" ||
        a.operation() != "migrate") return false;
    std::unique_ptr<VirtualMachine> snapshot;
    if (!locked) { snapshot=Nebula::instance().get_vmpool()->get_ro(a.vm_id()); locked=snapshot.get(); }
    if (!locked || !locked->hasHistory() || locked->get_state()!=VirtualMachine::ACTIVE ||
        locked->get_lcm_state()!=VirtualMachine::UNKNOWN || locked->get_hid()==a.host_id() ||
        locked->get_ds_id()!=a.ds_id() || !one_drs_production::selected(*locked)) return false;
    auto host=Nebula::instance().get_hpool()->get_ro(locked->get_hid());
    if (!host || host->get_state()!=Host::ERROR) return false;
    auto cluster=Nebula::instance().get_clpool()->get_ro(host->get_cluster_id());
    bool production=false;
    int source=-1;std::string error;
    one_drs_fence_proof::Proof proof;
    return cluster && one_drs_production::policy(*cluster,production,error) && production &&
        one_drs_fenced_recovery::security_supported(*locked,a.host_id(),error) &&
        one_drs_fenced_recovery::known_source(*locked,source,error,a.host_id(),&proof)==one_drs_fenced_recovery::KNOWN &&
        source==locked->get_hid() && proof.survivor_scope && !proof.physical_evidence_sha256.empty();
}
bool dispatch_footprint(const Plan& plan, const PlanAction& a,
                        one_drs_dispatch::Footprint& result,
                        const VirtualMachine* locked=nullptr, bool started=false)
{
    auto& nd=Nebula::instance();
    auto target=nd.get_hpool()->get_ro(a.host_id());
    if (!target || a.vm_id()<0) return false;
    result={a.vm_id(),-1,-1,a.host_id(),target->get_cluster_id()};
    std::unique_ptr<VirtualMachine> snapshot;
    if (!locked)
    {
        snapshot=nd.get_vmpool()->get_ro(a.vm_id());
        locked=snapshot.get();
    }
    if (!locked) return false;
    if (a.operation()=="migrate")
    {
        if (!locked->hasHistory()) return false;
        const bool published=started && locked->plan_id()==plan.cid() &&
            locked->action_id()==a.id() &&
            locked->plan_action_generation()==plan.generation() &&
            locked->get_hid()==a.host_id();
        if (published)
        {
            if (!locked->hasPreviousHistory()) return false;
            result.source=locked->get_previous_hid();
            result.source_cluster=locked->get_previous_cid();
        }
        else
        {
            // Before target History publication (or after rollback), the
            // current native host is the source. A foreign generation
            // already on the target is not a proven original source.
            if (started && locked->get_hid()==a.host_id()) return false;
            result.source=locked->get_hid();
            result.source_cluster=locked->get_cid();
        }
        auto source=nd.get_hpool()->get_ro(result.source);
        if (!source || source->get_cluster_id()!=result.source_cluster) return false;
    }
    else if (a.operation()!="deploy") return false;
    return result.valid() && (plan.cid()<0 || plan.cid()==result.target_cluster);
}

bool action_requires_enrollment_guard(const PlanAction& a, const VirtualMachine* locked=nullptr)
{
    std::unique_ptr<VirtualMachine> snapshot;
    if (!locked) { snapshot=Nebula::instance().get_vmpool()->get_ro(a.vm_id()); locked=snapshot.get(); }
    if (!locked) return true;
    return host_requires_enrollment_guard(a.host_id()) ||
        (locked->hasHistory() && host_requires_enrollment_guard(locked->get_hid()));
}
}

bool PlanManager::start_action(Plan& plan, PlanAction& action, const one_drs_dispatch::Footprint& footprint)
{
    const int plan_id = plan.cid();
    bool action_live=live_resched;
    std::string move_error;
    if(!one_drs_move::action_authority(plan,action,action_live,move_error))
    {
        action.state(PlanState::ERROR);
        plan_pool->update(&plan);
        one_drs_move::action_result(plan,action,false);
        NebulaLog::error("PLM",move_error);
        return false;
    }
    // A restarted native process must not resume unqualified legacy automatic
    // work, even if its old plan was already APPLYING. Global PLACE remains the
    // native initial-placement/recovery path with its separate reserve proof.
    if (plan_id >= 0)
    {
        auto cluster = cluster_pool->get_ro(plan_id);
        std::string error;
        if (!cluster || !cluster->automation_qualified(error))
        {
            action.state(PlanState::ERROR);
            plan_pool->update(&plan);
            NebulaLog::error("PLM", error.empty() ? "Native automation authority is unavailable" : error);
            return false;
        }
    }
    const string& aname = action.operation();
    VMActions::Action vm_action = VMActions::NONE_ACTION;
    VMActions::action_from_str(aname, vm_action);

    // Join the original Add Node authority BEFORE publishing any native
    // dispatch action. Denial leaves READY and the existing loop breaks.
    // With no configured guardian, only legacy unmarked hosts may proceed.
    SchedulerDispatchGuard guard(dispatch_guard);
    std::string authorized;
    const bool degraded = plan.admission_proof().protection == "DEGRADED_RECOVERY";
    if (vm_action == VMActions::MIGRATE_ACTION && !degraded)
    {
        auto vm=vm_pool->get_ro(action.vm_id());
        auto source=vm && vm->hasHistory() ? Nebula::instance().get_hpool()->get_ro(vm->get_hid()) : nullptr;
        if (source && source->get_state()==Host::DISABLED)
        {
            auto target=Nebula::instance().get_hpool()->get_ro(action.host_id());
            std::string reason;
            if (plan_id!=-1 || !action_live || !target ||
                !vm->checked_migration_supported(action.host_id(),target->get_cluster_id(),
                    action.ds_id(),reason,true))
            {
                action.state(PlanState::ERROR);
                plan_pool->update(&plan);
                NebulaLog::error("PLM","Disabled source requires exact native live maintenance reschedule");
                return false;
            }
        }
    }
    if (!dispatch_guard && action_requires_enrollment_guard(action))
    {
        action.state(PlanState::ERROR);
        plan_pool->update(&plan);
        NebulaLog::error("PLM", "Enrollment host requires configured original dispatch guardian");
        return false;
    }
    if (dispatch_guard)
    {
        if (vm_action != VMActions::DEPLOY_ACTION && vm_action != VMActions::MIGRATE_ACTION)
        {
            action.state(PlanState::ERROR);
            plan_pool->update(&plan);
            NebulaLog::error("PLM", "No qualified original dispatch adapter for action");
            return false;
        }
        try
        {
            if (!one_drs_eligibility::valid_sha256(plan.generation()) ||
                (degraded && !verified_guarded_fenced_source(plan,action))) return false;
            authorized = dispatch_action(plan_id, action, nullptr, plan.generation(),degraded);
            if (!guard.admit(authorized)) return false;
        }
        catch (...) { return false; }
    }
    auto validate = [&](const VirtualMachine& vm) {
        try
        {
            if (plan_id>=0 && vm_action==VMActions::MIGRATE_ACTION &&
                one_drs_production::migration_blocked(vm)) return false;
            one_drs_dispatch::Footprint current;
            if (!dispatch_footprint(plan,action,current,&vm) || !(current==footprint)) return false;
            auto target=Nebula::instance().get_hpool()->get_ro(action.host_id());
            auto cluster=target ? Nebula::instance().get_clpool()->get_ro(target->get_cluster_id()) : nullptr;
            std::string policy_error;
            if (!target || !cluster ||
                !one_drs_production::scheduled_target(vm,*target,*cluster,
                    plan_id>=0 || degraded,policy_error)) return false;
            return dispatch_guard ? (!degraded || verified_guarded_fenced_source(plan,action,&vm)) &&
                dispatch_action(plan_id, action, &vm, plan.generation(),degraded) == authorized :
                !action_requires_enrollment_guard(action, &vm);
        }
        catch (...) { return false; }
    };

    Request::ErrorCode rc = Request::SUCCESS;

    RequestAttributes ra(AuthRequest::ADMIN,
                         UserPool::ONEADMIN_ID,
                         GroupPool::ONEADMIN_ID,
                         PoolObjectSQL::VM);

    ra.set_auth_op(vm_action);
    ra.plan_action = {plan_id, action.id(), plan.generation()};
    if (plan.checked_execution())
    {
        ra.checked_plan_id = plan_id;
        ra.checked_action_id = action.id();
        ra.checked_plan_generation = plan.generation();
        ra.checked_eligibility_sha256 = action.eligibility_sha256();
        ra.checked_plan_term = Nebula::instance().get_raftm()->get_term();
        ra.explicit_move_nonce = plan.explicit_move_nonce();
    }

    // Every native scheduler action owns a durable generation before any
    // asynchronous VM or driver dispatch can begin.
    action.timestamp(time(nullptr));
    action.state(PlanState::APPLYING);
    if (plan_pool->update(&plan) != 0)
    {
        action.state(PlanState::ERROR);
        NebulaLog::error("PLM", "Cannot persist native plan action admission");
        return false;
    }

    one_drs_admission::Context context;
    context.plan_id = plan_id;
    context.action_id = action.id();
    context.generation = plan.generation();
    context.vm_id = action.vm_id();
    context.target_host_id = action.host_id();
    context.datastore_id = action.ds_id();
    context.operation = aname;
    if (aname == "migrate")
    {
        if (auto vm = vm_pool->get_ro(action.vm_id()))
            context.source_host_id = vm->hasHistory() ? vm->get_hid() : -1;
    }
    string admission_error;
    const int admission = one_drs_admission::begin_action(context, admission_error);
    if (admission == one_drs_admission::BUSY)
    {
        action.timestamp(0);
        action.state(PlanState::READY);
        if (plan_pool->update(&plan) != 0) action.state(PlanState::ERROR);
        return false;
    }
    if (admission != one_drs_admission::OK && admission != one_drs_admission::UNPROTECTED)
    {
        action.state(PlanState::ERROR);
        NebulaLog::error("PLM", admission_error);
        return false;
    }

    if(!one_drs_move::action_dispatch(plan,action,admission_error))
    {
        action.state(PlanState::ERROR);
        if(admission==one_drs_admission::OK && plan.explicit_move_nonce().empty())
        {
            context.transition=one_drs_admission::Transition::CLEANUP;
            std::string ignored;one_drs_admission::finish_action(context,false,ignored);
        }
        // Explicit moves retain the exact unused action until their journal
        // and canonical no-History evidence are reconciled by the owner.
        plan_pool->update(&plan);
        NebulaLog::error("PLM",admission_error);
        return false;
    }

    Request request("internal action");
    VirtualMachineAPI api(request);
    std::unique_ptr<one_drs_admission::ContextScope> owner;
    if (admission == one_drs_admission::OK)
        owner.reset(new one_drs_admission::ContextScope(context));

    // Early native admission failures above cancel the accepted guardian
    // receipt via RAII. After API entry, only an actual return is reported.
    guard.begin_api();
    if (vm_action == VMActions::DEPLOY_ACTION)
    {
        ostringstream extra;

        auto nics = action.nics();

        for (auto nic : nics)
        {
            extra << "NIC=[NIC_ID=\"" << nic.first
                  << "\", NETWORK_MODE=\"auto\" , NETWORK_ID=\"" << nic.second
                  << "\"]";
        }

        rc = api.deploy(action.vm_id(),
                        action.host_id(),
                        true,
                        action.ds_id(),
                        extra.str(),
                        ra, validate);
    }
    else if (vm_action == VMActions::MIGRATE_ACTION)
    {
        rc = api.migrate(action.vm_id(),
                         action.host_id(),
                         action_live,
                         true,
                         action.ds_id(),
                         cold_migrate_mode,
                         ra, validate);
    }
    else
    {
        rc = api.action(action.vm_id(), aname, ra);
    }

    owner.reset(); // End identity before later planner/error writes.
    // The native API may fail after a History write. Only the explicit
    // pre-History boundary attests that no asynchronous dispatch began.
    const bool no_dispatch = rc != Request::SUCCESS &&
        (vm_action == VMActions::DEPLOY_ACTION || vm_action == VMActions::MIGRATE_ACTION) &&
        !ra.scheduler_history_attempted;
    guard.complete(static_cast<int>(no_dispatch ? Request::ONEDRS_NO_DISPATCH : rc));
    one_drs_move::action_result(plan,action,rc==Request::SUCCESS,true);
    action.timestamp(time(nullptr));

    if (rc != Request::SUCCESS)
    {
        if (admission == one_drs_admission::OK)
        {
            // Only a proved pre-history refusal can retire admission here.
            // Canonical published history must go through native recovery.
            auto vm = vm_pool->get_ro(action.vm_id());
            const bool published = vm && vm->hasHistory() &&
                vm->plan_id() == context.plan_id && vm->action_id() == context.action_id &&
                vm->plan_action_generation() == context.generation &&
                vm->get_hid() == context.target_host_id && vm->get_ds_id() == context.datastore_id;
            if (no_dispatch && vm && !published && plan.explicit_move_nonce().empty())
            {
                context.transition = one_drs_admission::Transition::CLEANUP;
                string ignored;
                one_drs_admission::finish_action(context, false, ignored);
            }
            else one_drs_admission::invalidate("NATIVE_API_ADMISSION_REQUIRES_RECONCILIATION", false);
        }
        if (no_dispatch && ra.group_placement_busy && admission == one_drs_admission::UNPROTECTED &&
            plan.explicit_move_nonce().empty())
        {
            // This flag is set only before API admission writes. A queued LCM
            // failure must never return to READY or replay a guest operation.
            action.timestamp(0);
            action.state(PlanState::READY);
            if (plan_pool->update(&plan) != 0) action.state(PlanState::ERROR);
            return false;
        }
        // Preserve uncertain asynchronous work under the original plan
        // generation. A generic API failure after attempted History cannot
        // release capacity or admit another native action.
        action.state(no_dispatch ? PlanState::ERROR : PlanState::TIMEOUT);

        auto error_msg = Request::failure_message(rc, ra, aname, ra.resp_obj);

        NebulaLog::info("PLM", error_msg);

        if (auto vm = vm_pool->get(action.vm_id()))
        {
            // Preserve the refusal in the manager log. The next accepted
            // plan clears SCHED_MESSAGE. Never clear a VM lifecycle error.
            if (no_dispatch && plan_id == -1 && rc == Request::ONEDRS_NO_DISPATCH &&
                admission == one_drs_admission::OK && vm_action == VMActions::DEPLOY_ACTION &&
                vm->get_state() == VirtualMachine::PENDING && !vm->hasHistory())
                vm->set_template_error_message("SCHED_MESSAGE", error_msg);
            else
                vm->set_template_error_message(error_msg);

            vm_pool->update(vm.get());
        }

        return false;
    }

    action.state(PlanState::APPLYING);

    return true;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void PlanManager::action_finished(int plan_id, int action_id, PlanState state,
                                  const std::string& generation)
{
    auto plan = plan_pool->get(plan_id);

    if (!plan)
    {
        return;
    }

    if (plan->generation() != generation)
    {
        NebulaLog::info("PLM", "Ignoring completion for a superseded native plan generation");
        return;
    }

    bool trigger_placement = false;

    if (plan->action_finished(action_id, state))
    {
        plan->check_completed();
        finish_native_plan(*plan);

        if (plan_pool->update(plan.get()) == 0)
        {
            trigger_placement = plan_id == -1 && plan->state() == PlanState::DONE;
            one_drs_move::action_finished(*plan, plan->state() == PlanState::DONE);
        }
        else
            NebulaLog::error("PLM", "Native terminal plan persistence is unresolved");
    }

    // place_finished can immediately call place(), which locks plan -1.
    // Publish the terminal state first and release the non-recursive lock.
    plan.reset();

    if (trigger_placement)
    {
        Nebula::instance().get_sm()->place_finished();
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool PlanManager::reconcile_fenced_poweroff(int vid, int plan_id, int action_id,
                                          const std::string& generation, const std::string& identity,
                                          std::string& error)
{
    if (plan_id < -1 && action_id == -1 && generation.empty()) return true;
    if (plan_id < -1 || action_id < 0 || !one_drs_eligibility::valid_sha256(generation))
    { error = "Original physical closure has no exact native plan generation"; return false; }
    auto plan = plan_pool->get(plan_id);
    if (!plan) { error = "Original native plan cannot be read"; return false; }
    auto vm = Nebula::instance().get_vmpool()->get_ro(vid);
    if (!vm || !one_drs_shared_security::fenced_poweroff_plan_ready(*vm, identity, error) ||
        vm->plan_id()!=plan_id || vm->action_id()!=action_id || vm->plan_action_generation()!=generation)
    { error = "Original physical accounting no longer owns this native plan"; return false; }
    vm.reset();
    const bool same = plan->generation() == generation;
    std::string nonce;
    bool failure = !same;
    bool trigger_placement = false;
    if (same)
    {
        nonce = plan->explicit_move_nonce();
        const auto& actions = plan->actions();
        const auto found = std::find_if(actions.begin(), actions.end(), [&](const PlanAction& a) {
            return a.id() == action_id && a.vm_id() == vid;
        });
        if (found == actions.end())
        { error = "Native plan action does not identify the physically closed VM"; return false; }
        // A real historical DONE must remain immutable. Physical closure does
        // not synthesize successful execution or revoke a proven past result.
        if (found->state() != PlanState::DONE)
        {
            failure = true;
            if (found->state() != PlanState::ERROR)
            {
                if (!plan->action_finished(action_id, PlanState::ERROR))
                { error = "Native action is not a durably started or failed action"; return false; }
                plan->check_completed();
                if (plan_pool->update(plan.get()) != 0)
                { error = "Physical native plan failure publication is unresolved"; return false; }
            }
            auto persisted = plan_pool->get_ro(plan_id);
            if (!persisted || persisted->generation()!=generation || persisted->sha256()!=plan->sha256())
            { error = "Native plan failure readback differs from its durable action"; return false; }
        }
        trigger_placement = plan_id == -1 && plan->state() != PlanState::APPLYING;
    }
    if (failure)
    {
        // STALE means the exact old lease no longer exists; never invalidate
        // a replacement generation. Other failures must be retried.
        const int rc = one_drs_admission::finish_plan(plan_id, generation, false, error);
        if (rc != one_drs_admission::OK && rc != one_drs_admission::STALE) return false;
    }
    if (!one_drs_move::reconcile_physical_closure(vid,plan_id,action_id,generation,nonce,identity,error))
        return false;
    plan.reset();
    if (trigger_placement) Nebula::instance().get_sm()->place_finished();
    error.clear(); return true;
}

/* -------------------------------------------------------------------------- */

void PlanManager::execute_plan(Plan& plan, one_drs_dispatch::Budget& budget)
{
    if (plan.state() != PlanState::APPLYING)
    {
        if (plan.execution_pending())
        {
            // Preserve legacy timeout/error rows instead of allowing
            // replacement of unresolved old actions. No new dispatch.
            plan.state(PlanState::APPLYING);
            fail_ready_actions(plan,"Historical native action awaits original reconciliation");
        }
        return;
    }

    string admission_error;
    const int admission = one_drs_admission::acquire_plan(plan, admission_error);
    if (admission == one_drs_admission::BUSY) return;
    if (admission != one_drs_admission::OK && admission != one_drs_admission::UNPROTECTED)
    {
        fail_ready_actions(plan, admission_error);
        finish_native_plan(plan);
        return;
    }

    plan.timeout_actions(action_timeout);
    for (const auto& action : plan.actions())
    {
        if (action.state() == PlanState::TIMEOUT)
        {
            if (admission == one_drs_admission::OK)
                one_drs_admission::invalidate("NATIVE_PROTECTED_ACTION_TIMED_OUT", false);
            fail_ready_actions(plan, "Native action outcome unresolved after deadline; retain original action custody");
            return;
        }
    }

    // The shared budget includes all active native plans, not just this
    // cluster's optimization plan. Global PLACE counts by actual cluster.
    while (auto action = plan.get_next_action())
    {
        one_drs_dispatch::Footprint footprint;
        if (!dispatch_footprint(plan,*action,footprint))
        {
            // This is a pre-dispatch source/target identity failure.
            action->state(PlanState::ERROR);
            action->timestamp(time(nullptr));
            one_drs_move::action_result(plan,*action,false);
            break;
        }
        if (!budget.allows(footprint,max_actions_per_host,max_actions_per_cluster))
            break;

        const bool accepted=start_action(plan,*action,footprint);
        if (accepted || action->state()==PlanState::APPLYING || action->state()==PlanState::TIMEOUT)
        {
            // Even an uncertain publication owns its original slots.
            if (!budget.include(footprint))
            {
                fail_ready_actions(plan,"Native dispatch budget identity became unresolved");
                break;
            }
        }
        if (action->state()==PlanState::TIMEOUT)
        {
            fail_ready_actions(plan,"Native API outcome is unresolved; no later action is admitted");
            break;
        }
        if (!accepted && (action->state()==PlanState::READY || action->state()==PlanState::APPLYING))
            break;
    }

    plan.check_completed();
    finish_native_plan(plan);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void PlanManager::execute_plans()
{
    if (!ready.load()) return;
    std::lock_guard<std::mutex> execution_lock(execution_mutex);
    auto& nd = Nebula::instance();
    auto raftm = nd.get_raftm();
    if (!raftm || (!raftm->is_leader() && !raftm->is_solo())) return;

    const auto term = raftm->get_term();
    const bool new_epoch = recovered_term != term;
    // First dispatch in every leader epoch cancels requests that never reached a
    // driver. Later passes retry storage failures or a stalled admission queue.
    if (!nd.get_lcm()->recover_checked_migrations(new_epoch, term)) return;
    recovered_term = term;
    vector<int> plans;
    if (plan_pool->get_active_plans(plans) != 0)
    {
        NebulaLog::error("PLM","Unable to read the complete native active-plan budget");
        return;
    }

    one_drs_dispatch::Budget budget;
    for (int id : plans)
    {
        auto plan=plan_pool->get_ro(id);
        if (!plan)
        {
            NebulaLog::error("PLM","Native active-plan identity changed during budget observation");
            return;
        }
        // A callback may have completed the plan since the list read.
        if (!plan->execution_pending()) continue;
        for (const auto& action : plan->actions())
        {
            if (action.state()!=PlanState::APPLYING && action.state()!=PlanState::TIMEOUT) continue;
            one_drs_dispatch::Footprint footprint;
            if (!dispatch_footprint(*plan,action,footprint,nullptr,true) || !budget.include(footprint))
            {
                NebulaLog::error("PLM","Unresolved original native action footprint; new dispatch held");
                return;
            }
        }
    }

    NebulaLog::info("PLM", "Found " + to_string(plans.size()) + " active plans");

    for (auto plan_id : plans)
    {
        auto plan = plan_pool->get(plan_id);
        if (!plan)
        {
            NebulaLog::error("PLM", "Active native plan disappeared before locked execution");
            continue;
        }

        if (!plan->execution_pending()) continue;
        execute_plan(*plan,budget);

        if (plan_pool->update(plan.get()) != 0)
        {
            NebulaLog::error("PLM", "Native plan execution persistence is unresolved");
            continue;
        }
        // Only advance the queue immediately on success. A refused placement
        // must wait for the scheduler retry window to avoid a tight loop.
        if (plan_id == -1 && plan->state() == PlanState::DONE)
        {
            // PLACE will lock the global plan to capture a fresh input.
            plan.reset();
            nd.get_sm()->place_finished();
        }
    }
}
