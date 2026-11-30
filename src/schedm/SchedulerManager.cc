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

#include "Nebula.h"
#include "PlanManager.h"
#include "RaftManager.h"
#include "SchedulerManager.h"
#include "OneDRSMove.h"
#include "OneDRSAdmission.h"
#include "OneDRSFencedRecovery.h"
#include "OneDRSQualifiedDriver.h"
#include "Plan.h"
#include "ClusterPool.h"
#include "VirtualMachinePool.h"

#include <vector>

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

SchedulerManager::SchedulerManager(
        time_t       _max_wnd_time,
        unsigned int _max_wnd_length,
        time_t       _retry_time,
        const std::string& mad_location)
        : DriverManager(mad_location)
        , Listener("Scheduler Manager")
        , wnd_start(0)
        , wnd_length(0)
        , last_place(time(nullptr))
        , max_wnd_time(_max_wnd_time)
        , max_wnd_length(_max_wnd_length)
        , retry_time(_retry_time)
{
}

int SchedulerManager::start()
{
    /**
     *  Register protocol actions
     */
    register_action(SchedulerManagerMessages::PLACE, [this](auto msg) {
            this->_place(std::move(msg));});

    register_action(SchedulerManagerMessages::OPTIMIZE, [this](auto msg) {
            this->_optimize(std::move(msg));});

    register_action(SchedulerManagerMessages::LOG,
            &SchedulerManager::_log);

    register_action(SchedulerManagerMessages::UNDEFINED,
            &SchedulerManager::_undefined);

    /**
     *  Start Driver
     */
    std::string error;

    if ( DriverManager::start(error) != 0 )
    {
        NebulaLog::error("SCM", error);
        return -1;
    }

    /**
     *  Start timer
     */
    timer_thread.reset(new Timer(timer_period, [this]() {timer_action();}));

    /**
     *  Start Listener
     */
    NebulaLog::log("SCM", Log::INFO, "Starting Scheduler Manager...");

    Listener::start();

    return 0;
}

int SchedulerManager::load_drivers(const std::vector<const VectorAttribute*>& _mads)
{
    std::vector<one_drs_qualified_driver::Configuration> actual;
    for (const auto* mad : _mads)
        actual.push_back(mad ? mad->value() : one_drs_qualified_driver::Configuration{});
    std::string selection_error;
    if (one_drs_qualified_driver::select(actual, selection_error) == one_drs_qualified_driver::Selection::INVALID)
    {
        NebulaLog::error("SCM", selection_error);
        return -1;
    }
    const VectorAttribute * vattr = nullptr;

    NebulaLog::info("SCM", "Loading Scheduler Manager drivers.");

    if ( _mads.size() > 0 )
    {
        vattr = static_cast<const VectorAttribute *>(_mads[0]);
    }

    if ( vattr == nullptr )
    {
        NebulaLog::error("SCM", "Failed to load Scheduler Manager driver.");
        return -1;
    }

    VectorAttribute sched_conf("SCHED_MAD", vattr->value());

    sched_conf.replace("NAME", driver_name);

    if ( load_driver(&sched_conf) != 0 )
    {
        NebulaLog::error("SCM", "Unable to load Scheduler Manager driver");
        return -1;
    }

    NebulaLog::log("SCM", Log::INFO, "\tScheduler Manager loaded");

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
/*  MANAGER EVENTS. Triggered by other OpenNebula components to place or      */
/*  optimize cluster workloads.                                               */
/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
void SchedulerManager::trigger_place()
{
    trigger([&]
    {
        RaftManager * raftm = Nebula::instance().get_raftm();

        if (!raftm || (!raftm->is_leader() && !raftm->is_solo()))
        {
            return;
        }

        // --------------------------------------------------------------------
        // Check and update the scheduler window
        // --------------------------------------------------------------------
        {
            std::lock_guard<std::mutex> lock(wnd_mtx);

            time_t the_time = time(nullptr);

            if ( wnd_start == 0 )
            {
                wnd_start = the_time;
            }

            ++wnd_length;

            NebulaLog::ddebug("SCM", [&](std::ostream& log)
            {
                log << "Scheduler window length " << the_time - wnd_start
                    << "s and " << wnd_length << " VMs";
            });

            if (the_time < (wnd_start + max_wnd_time) &&
                    wnd_length < max_wnd_length)
            {
                return;
            }

            // The driver checks the canonical placement plan under its lock
            // before emitting an input. Reset this coalescing window.
            last_place = the_time;
            wnd_start  = 0;
            wnd_length = 0;
        }

        auto scheduler = get();

        if (scheduler == nullptr)
        {
            return;
        }

        scheduler->place();
    });
}

void SchedulerManager::trigger_optimize(int cluster_id, const std::string& request_nonce,
                                        const std::string& expected_template)
{
    trigger([this, cluster_id, request_nonce, expected_template]
    {
        RaftManager * raftm = Nebula::instance().get_raftm();

        if (!raftm || (!raftm->is_leader() && !raftm->is_solo()))
        {
            return;
        }

        auto scheduler = get();

        if (scheduler == nullptr)
        {
            if (!request_nonce.empty())
                Nebula::instance().get_planm()->finish_generate(cluster_id, request_nonce, false,
                    "Native optimizer driver is unavailable");
            return;
        }

        scheduler->optimize(cluster_id, request_nonce, expected_template);
    });
}

void SchedulerManager::place_finished()
{
    RaftManager * raftm = Nebula::instance().get_raftm();

    if (!raftm || (!raftm->is_leader() && !raftm->is_solo()))
    {
        return;
    }

    std::vector<int> vmids;

    Nebula::instance().get_vmpool()->get_pending(vmids);

    if ( vmids.empty() )
    {
        return;
    }

    {
        std::lock_guard<std::mutex> lock(wnd_mtx);

        if (wnd_start != 0)
        {
            return;
        }

        last_place = time(nullptr);
    }

    auto scheduler = get();

    if (scheduler == nullptr)
    {
        return;
    }

    scheduler->place();
}

void SchedulerManager::trigger_explicit_move(int cluster_id,int vm_id,int target,bool live,
                                            const std::string& nonce,const std::string& policy)
{
    trigger([this,cluster_id,vm_id,target,live,nonce,policy]
    {
        auto raft=Nebula::instance().get_raftm();
        auto scheduler=get();
        if (!raft || (!raft->is_leader()&&!raft->is_solo()) || !scheduler)
        { one_drs_move::scheduler_failed(nonce,"Native scheduler owner is unavailable"); return; }
        scheduler->explicit_move(cluster_id,vm_id,target,live,nonce,policy);
    });
}

void SchedulerManager::timer_action()
{
    static int mark    = 0;
    static auto vmpool = Nebula::instance().get_vmpool();

    std::vector<int> vmids;

    mark += timer_period;

    if ( mark >= 600 )
    {
        NebulaLog::log("SCM", Log::INFO, "--Mark--");
        mark = 0;
    }

    RaftManager * raftm = Nebula::instance().get_raftm();

    if (!raftm || (!raftm->is_leader() && !raftm->is_solo()))
    {
        return;
    }

    // An idle leader must publish its current process/term admission epoch even
    // when there is no placement work. Reuse the normal native lifecycle before
    // taking the scheduler window lock; unresolved/owned admission stays closed.
    std::string epoch, admission_error;
    const int admission = one_drs_admission::capture_start(epoch, admission_error);
    if (admission != one_drs_admission::OK && admission != one_drs_admission::BUSY)
        return;

    // A terminal physical closure must not wait for the busy marker that
    // it is responsible for retiring. Each member still enters its own
    // exact terminal or ordinary placement guard. No new placement is
    // allowed unless the following capture_start succeeds.
    const bool repaired_recovery = one_drs_fenced_recovery::reconcile_pending();
    if (one_drs_admission::capture_start(epoch, admission_error) != one_drs_admission::OK)
        return;

    // Check the scheduler window & waiting times
    {
        std::lock_guard<std::mutex> lock(wnd_mtx);

        time_t the_time = time(nullptr);

        vmpool->get_pending(vmids);

        bool expired = ((wnd_start > 0) && (the_time >= (wnd_start + max_wnd_time)))
                       || (wnd_length >= max_wnd_length);

        bool pending = (vmids.size() > 0) &&
                       (repaired_recovery || the_time >= last_place + retry_time);

        time_t wt = (wnd_start == 0) ? 0 : (the_time - wnd_start);
        time_t rt = last_place + retry_time - the_time;

        rt = (rt < 0) ? 0 : rt;

        NebulaLog::ddebug("SCMT", [&](std::ostream& log)
        {
            log << "Scheduler window length " << wt << "s and " << wnd_length
                << " VMs. Pending VMs: " << vmids.size()
                << " time to retry: " << rt;
        });

        // SchedulerManagerDriver::place checks the applying plan under the
        // native plan lock for timer, trigger and completion entry points.

        if (!expired && !pending)
        {
            return;
        }

        last_place = the_time;
        wnd_start  = 0;
        wnd_length = 0;
    }

    auto scheduler = get();

    if (scheduler == nullptr)
    {
        return;
    }

    scheduler->place();
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
/*  PROTOCOL ACTIONS. Executed for each type of driver message received from  */
/*  from the scheduler                                                        */
/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
static void log_msg(scheduler_msg_t *msg)
{
    NebulaLog::ddebug("SCM", [&](std::ostream& log)
    {
        log << "Message received: ";
        msg->write_to(log);
    });
}

void SchedulerManager::_undefined(std::unique_ptr<scheduler_msg_t> msg)
{
    NebulaLog::warn("SCM", "Received UNDEFINED msg: " + msg->payload());
}

void SchedulerManager::_log(std::unique_ptr<scheduler_msg_t> msg)
{
    auto vmpool = Nebula::instance().get_vmpool();

    if (msg->oid() < 0)
    {
        NebulaLog::log("SCM", log_type(msg->status()[0]), msg->payload());
    }
    else if (auto vm = vmpool->get(msg->oid()))
    {
        auto lt = log_type(msg->status()[0]);

        vm->log("VMM", lt, msg->payload());

        if ( lt == Log::ERROR )
        {
            vm->set_template_error_message("SCHED_MESSAGE", msg->payload());

            vmpool->update(vm.get());
        }
    }
}

void SchedulerManager::_place(std::unique_ptr<scheduler_msg_t> msg)
{
    log_msg(msg.get());

    if (msg->status() == "FAILURE")
    {
        std::ostringstream oss;

        oss << "Scheduler place operation error: " << msg->payload();
        NebulaLog::log("SCM", Log::INFO, oss);

        return;
    }

    Plan response;
    if (response.from_xml(msg->payload()) != 0 || response.cid() != -1)
    {
        NebulaLog::error("SCM", "Discarding scheduler response with invalid native resource identity");
        return;
    }
    if (response.admission_proof().present())
    {
        std::string error;
        if (one_drs_admission::accept_response("PLACE", -1, response.admission_proof(),
                one_drs_admission::outcome_sha256(response), error) != one_drs_admission::OK)
        {
            NebulaLog::error("SCM", error);
            return;
        }
    }
    auto planm = Nebula::instance().get_planm();
    planm->add_plan(msg->payload());
}

void SchedulerManager::_optimize(std::unique_ptr<scheduler_msg_t> msg)
{
    log_msg(msg.get());

    // A fixed request can only return to its bounded preflight correlation.
    // Expired, malformed and late responses are discarded, never ordinary APPLY.
    if (one_drs_move::scheduler_response(msg->payload(),msg->oid())) return;

    if (msg->status() == "FAILURE")
    {
        one_drs_admission::reject_unbound_qualified_optimizer_response(msg->oid());
        std::ostringstream oss;

        oss << "Optimize error for cluster " << msg->oid() << ": "
            << msg->payload();

        NebulaLog::log("SCM", Log::INFO, oss);

        return;
    }

    Plan response;
    if (response.from_xml(msg->payload()) != 0 || response.cid() != msg->oid())
    {
        one_drs_admission::reject_unbound_qualified_optimizer_response(msg->oid());
        NebulaLog::error("SCM", "Discarding scheduler response with invalid native resource identity");
        return;
    }
    auto planm = Nebula::instance().get_planm();
    std::string error;
    if (!response.admission_proof().present())
    {
        // Both ordinary native producers supply the six-field original input.
        // Absence cannot become a legacy or Manual fallback after dispatch.
        one_drs_admission::reject_unbound_qualified_optimizer_response(msg->oid());
        error = "Native optimizer response omitted its original admission proof";
    }
    else
    {
        // Cluster precedes the low admission guard. The verifier below uses
        // only this held object and the current protected runtime witness.
        auto cluster = Nebula::instance().get_clpool()->get(msg->oid());
        const auto verify_qualification = [&cluster](const std::string& original, std::string& reason)
        {
            if (!cluster)
            {
                reason = "Native optimizer response cluster no longer exists";
                return false;
            }
            std::string context, current;
            if (!cluster->optimizer_qualification_context(context, current, reason)) return false;
            if (current != original)
            {
                reason = "Native optimizer response differs from its original automation qualification";
                return false;
            }
            return true;
        };
        if (one_drs_admission::accept_response("OPTIMIZE", msg->oid(), response.admission_proof(),
                one_drs_admission::outcome_sha256(response), error,
                verify_qualification) != one_drs_admission::OK && error.empty())
            error = "Native optimizer response verification failed";
    }
    // Release the cluster lock before the existing cluster -> plan ordering.
    // Without an exact checked nonce, preserve that request for its existing
    // recovery timeout; never guess a request identity from the cluster alone.
    if (!error.empty())
    {
        if (!response.response_nonce().empty())
            planm->finish_generate(msg->oid(), response.response_nonce(), false, error);
        NebulaLog::error("SCM", error);
        return;
    }
    planm->add_plan(msg->payload());
}


