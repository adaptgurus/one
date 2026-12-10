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
#include <climits>
#include <time.h>
#include <stdio.h>
#include <algorithm>

#include "Nebula.h"
#include "LifeCycleManager.h"
#include "TransferManager.h"
#include "DispatchManager.h"
#include "VirtualMachineManager.h"
#include "ImageManager.h"
#include "Quotas.h"
#include "BackupJobPool.h"
#include "ClusterPool.h"
#include "HostPool.h"
#include "ImagePool.h"
#include "DatastorePool.h"
#include "VirtualMachinePool.h"
#include "NativeVMMemoryPolicy.h"
#include "SchedulerManager.h"
#include "PlanManager.h"
#include "OneDRSNativeContext.h"
#include "VMGroupPool.h"
#include "MemoryEncryptionProfile.h"

using namespace std;

void LifeCycleManager::start_prolog_migrate(VirtualMachine* vm)
{
    one_drs_admission::LifecycleContext admission(*vm, one_drs_admission::Transition::COMPLETE, true);
    HostShareCapacity sr;
    const bool checked = !vm->checked_plan_generation().empty() || vm->capacity_enforced();
    const auto persisted = [vm, checked](int rc, const char* step)
    {
        if (rc == 0 || !checked) return true;
        vm->log("LCM", Log::ERROR, std::string("Checked cold migration persistence failed: ") + step);
        return false;
    };

    time_t the_time = time(0);

    //----------------------------------------------------
    //                PROLOG_MIGRATE STATE
    //----------------------------------------------------

    vm->set_state(VirtualMachine::PROLOG_MIGRATE);

    vm->set_previous_etime(the_time);

    vm->set_previous_running_etime(the_time);

    if (!persisted(vmpool->update_previous_history(vm), "source history")) return;

    vm->set_prolog_stime(the_time);

    if (!persisted(vmpool->update_history(vm), "target history")) return;

    if ( vm->get_hid() != vm->get_previous_hid() )
    {
        Template tmpl;
        if (!vm->checked_plan_generation().empty()) vm->get_capacity(sr);
        else vm->get_previous_capacity(sr, tmpl);

        if (checked)
        {
            if (!persisted(hpool->del_checked_capacity(vm->get_previous_hid(), sr),
                           "source capacity release")) return;
        }
        else hpool->del_capacity(vm->get_previous_hid(), sr);

        vm->release_previous_vnc_port();
    }

    if (!persisted(vmpool->update(vm), "VM state")) return;

    //----------------------------------------------------

    std::string error;
    if (!admission.next_dispatch(error))
    {
        vm->log("LCM", Log::ERROR, error);
        return;
    }
    tm->trigger_prolog_migr(vm);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool LifeCycleManager::revert_migrate_after_failure(VirtualMachine* vm, bool live)
{
    if (!vm->hasHistory() || !vm->hasPreviousHistory() ||
        vm->history_sequence() <= 0 || vm->history_sequence() == INT_MAX)
    {
        vm->log("LCM", Log::ERROR, "Migration rollback requires a valid next native History sequence");
        return false;
    }
    one_drs_admission::LifecycleContext admission(*vm, one_drs_admission::Transition::CLEANUP, true);
    std::unique_ptr<VMGroup> placement_group;
    std::string group_error;
    if (Nebula::instance().get_vmgrouppool()->placement_guard(*vm, vm->get_hid(), false,
            placement_group, group_error) != 0)
    {
        vm->log("LCM", Log::ERROR, group_error);
        return false;
    }
    time_t the_time = time(0);
    const bool checked = !vm->checked_plan_generation().empty() || vm->capacity_enforced();
    const auto persisted = [vm, checked](int rc, const char* step)
    {
        if (rc == 0 || !checked) return true;
        vm->log("LCM", Log::ERROR, std::string("Checked migration recovery is unresolved: ") + step);
        return false;
    };

    vm->set_state(VirtualMachine::RUNNING);

    vm->set_etime(the_time);

    if (!persisted(vmpool->update_history(vm), "target history")) return false;

    if ( vm->get_hid() != vm->get_previous_hid() )
    {
        HostShareCapacity sr;

        vm->get_capacity(sr);

        if (checked)
        {
            if (!persisted(hpool->del_checked_capacity(vm->get_hid(), sr),
                           "target capacity release")) return false;
        }
        else hpool->del_capacity(vm->get_hid(), sr);

        // Revert PCI assignment. Note: live migration is disabled for VMs with PCI devs
        if (!live && !sr.pci.empty())
        {
            if (auto host = hpool->get(vm->get_previous_hid()))
            {
                host->revert_pci(sr);
            }
        }

        vm->rollback_previous_vnc_port();

        // Rollback cluster quota
        int cid_destination = vm->get_cid();
        int cid_source      = vm->get_previous_cid();

        if (cid_destination != cid_source)
        {
            VirtualMachineTemplate quota_tmpl;

            int uid = vm->get_uid();
            int gid = vm->get_gid();

            vm->get_quota_template(quota_tmpl, true, vm->is_running_quota());

            quota_tmpl.replace("CLUSTER_ID", cid_destination);
            quota_tmpl.add("SKIP_GLOBAL_QUOTA", true);

            Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);

            quota_tmpl.replace("CLUSTER_ID", cid_source);

            Quotas::vm_add(uid, gid, &quota_tmpl);
        }
    }

    vm->set_previous_etime(the_time);

    vm->set_previous_running_etime(the_time);

    if (!persisted(vmpool->update_previous_history(vm), "source history")) return false;

    // --- Add new record by copying the previous one

    vm->cp_previous_history();

    vm->set_stime(the_time);

    vm->set_running_stime(the_time);

    if (!persisted(checked ? vmpool->upsert_checked_history(vm) : vmpool->insert_history(vm),
                   "restored source history")) return false;

    if (!persisted(vmpool->update(vm), "VM state")) return false;

    if (live)
    {
        vm->log("LCM", Log::INFO, "Fail to live migrate VM."
            " Assuming that the VM is still RUNNING.");
    }
    else
    {
        vm->log("LCM", Log::INFO, "Fail to save VM state while migrating."
            " Assuming that the VM is still RUNNING.");
    }
    std::string error;
    if (!admission.finish(*vm, false, error))
        vm->log("LCM", Log::ERROR, "Native source restored but reserve retirement remains unresolved: " + error);
    return true;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_save_success(int vid, const NativeDriverReply& reply)
{
    trigger([this, vid, reply]
    {
        ostringstream       os;

        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }
        if (!has_enforced_capacity(vm.get())) return;
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "SAVE")) return;


        Template quota_tmpl;
        int uid = vm->get_uid();
        int gid = vm->get_gid();

        if ( vm->get_lcm_state() == VirtualMachine::SAVE_MIGRATE )
        {
            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            start_prolog_migrate(vm.get());
        }
        else if (vm->get_lcm_state() == VirtualMachine::SAVE_SUSPEND)
        {
            //----------------------------------------------------
            //                SUSPENDED STATE
            //----------------------------------------------------

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);

                vmpool->update(vm.get());
            }

            //----------------------------------------------------

            dm->trigger_suspend_success(vid);
        }
        else if ( vm->get_lcm_state() == VirtualMachine::SAVE_STOP)
        {
            time_t the_time = time(0);

            //----------------------------------------------------
            //                 EPILOG_STOP STATE
            //----------------------------------------------------

            vm->set_state(VirtualMachine::EPILOG_STOP);

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            vm->set_epilog_stime(the_time);

            vm->set_running_etime(the_time);

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());

            //----------------------------------------------------

            tm->trigger_epilog_stop(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "save_success_action, VM in a wrong state");
            return;
        }

        vm.reset();

        if (!quota_tmpl.empty())
        {
            Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_save_failure(int vid, const NativeDriverReply& reply)
{
    trigger([this, vid, reply]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "SAVE")) return;
        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }


        if ( vm->get_lcm_state() == VirtualMachine::SAVE_MIGRATE )
        {
            const int plan_id = vm->plan_id(), action_id = vm->action_id();
            const auto generation = vm->plan_action_generation();
            const bool enforced = vm->capacity_enforced();
            if (!revert_migrate_after_failure(vm.get(), false) && (!generation.empty() || enforced)) return;
            vm.reset();
            if (!generation.empty() || enforced)
                Nebula::instance().get_planm()->action_failure(plan_id, action_id, generation);
        }
        else if ( vm->get_lcm_state() == VirtualMachine::SAVE_SUSPEND ||
                  vm->get_lcm_state() == VirtualMachine::SAVE_STOP )
        {
            //----------------------------------------------------
            //    RUNNING STATE FROM SAVE_SUSPEND OR SAVE_STOP
            //----------------------------------------------------

            vm->set_state(VirtualMachine::RUNNING);

            vm->clear_action();

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());

            vm->log("LCM", Log::INFO, "Fail to save VM state."
                    " Assuming that the VM is still RUNNING.");
        }
        else
        {
            vm->log("LCM", Log::ERROR, "save_failure_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::reconcile_confidential_acknowledgement(const VirtualMachine& vm)
{
    if (vm.driver_request_pending() || !memory_encryption::requires_protection(vm) || !vm.confidential_action_pending())
        return;
    const auto generation = vm.confidential_launch_generation();
    const auto state = vm.get_lcm_state();
    if (generation.empty())
        return;
    const bool success = vm.confidential_action_result("SUCCESS");
    const bool no_effect = vm.confidential_action_result("NO_EFFECT");
    if (!success && !no_effect && !vm.confidential_action_result("UNKNOWN"))
        return; // A dispatch alone is not a receipt.
    const int id = vm.get_oid();
    if (vm.confidential_action_matches("ATTACH_NIC") && state==VirtualMachine::HOTPLUG_NIC)
    {
        if (success) trigger_attach_nic_success(id);
        return;
    }
    if (vm.confidential_action_matches("DEPLOY") &&
        (state == VirtualMachine::BOOT || state == VirtualMachine::BOOT_POWEROFF ||
         state == VirtualMachine::BOOT_UNDEPLOY))
    {
        if (success)
            trigger_deploy_verified(id, generation);
        else
            trigger_deploy_failed_verified(id, generation, no_effect);
    }
    else if ((vm.confidential_action_matches("SHUTDOWN") || vm.confidential_action_matches("CANCEL")) &&
             (state == VirtualMachine::SHUTDOWN || state == VirtualMachine::SHUTDOWN_POWEROFF ||
              state == VirtualMachine::SHUTDOWN_UNDEPLOY))
    {
        if (success)
            trigger_shutdown_verified(id, generation);
        else
            trigger_shutdown_failed_verified(id, generation, no_effect);
    }
}

void LifeCycleManager::trigger_deploy_success(int vid, const NativeDriverReply& reply)
{
    trigger_deploy_verified(vid, "", reply);
}

void LifeCycleManager::trigger_deploy_verified(int vid, const std::string& cc_generation, const NativeDriverReply& reply)
{
    trigger([this, vid, reply, cc_generation]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (native_launch_pending(vm.get()))
        {
            // Generic VM status does not prove protected launch policy.
            return;
        }

        if (memory_encryption::requires_protection(*vm))
        {
            const auto state = vm->get_lcm_state();
            if ((!reply.external && !one_drs_driver::consumed_confidential_success(
                    vm->driver_request(), "DEPLOY",
                    vm->get_state(), state)) ||
                !vm->confidential_generation_matches(cc_generation) ||
                !vm->confidential_action_result("SUCCESS") ||
                !vm->confidential_action_matches("DEPLOY") ||
                (state != VirtualMachine::BOOT && state != VirtualMachine::BOOT_POWEROFF &&
                 state != VirtualMachine::BOOT_UNDEPLOY))
            {
                vm->log("LCM", Log::ERROR, "Protected deploy completion lacks the current launch acknowledgement");
                return;
            }
        }

        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }
        if (!has_enforced_capacity(vm.get())) return;
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "DEPLOY")) return;
        one_drs_admission::LifecycleContext admission(*vm, one_drs_admission::Transition::COMPLETE, true);


        Template quota_tmpl;

        int uid = vm->get_uid();
        int gid = vm->get_gid();

        int plan_id   = vm->plan_id();
        int action_id = vm->action_id();
        const auto generation = vm->plan_action_generation();

        //----------------------------------------------------
        //                 RUNNING STATE
        //----------------------------------------------------

        if ( vm->get_lcm_state() == VirtualMachine::MIGRATE )
        {
            HostShareCapacity sr;

            time_t the_time = time(0);

            vm->set_running_stime(the_time);

            if (vmpool->update_history(vm.get()) != 0 && (!generation.empty() || vm->capacity_enforced()))
            {
                vm->log("LCM", Log::ERROR, "Cannot persist checked migration completion");
                return;
            }

            vm->set_previous_etime(the_time);

            vm->set_previous_running_etime(the_time);

            if (vmpool->update_previous_history(vm.get()) != 0 && (!generation.empty() || vm->capacity_enforced()))
            {
                vm->log("LCM", Log::ERROR, "Cannot persist checked migration completion");
                return;
            }

            vm->get_capacity(sr);

            if ( vm->get_hid() != vm->get_previous_hid() )
            {
                if (!generation.empty() || vm->capacity_enforced())
                {
                    if (hpool->del_checked_capacity(vm->get_previous_hid(), sr) != 0)
                    {
                        vm->log("LCM", Log::ERROR, "Checked migration source capacity release is unresolved");
                        return;
                    }
                }
                else hpool->del_capacity(vm->get_previous_hid(), sr);
            }

            vm->set_state(VirtualMachine::RUNNING);

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            vm->release_previous_vnc_port();

            if (vmpool->update(vm.get()) != 0 && (!generation.empty() || vm->capacity_enforced()))
            {
                vm->log("LCM", Log::ERROR, "Cannot persist checked migration completion");
                return;
            }
        }
        else if ( vm->get_lcm_state() == VirtualMachine::BOOT ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_POWEROFF ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_UNKNOWN  ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_SUSPENDED||
                  vm->get_lcm_state() == VirtualMachine::BOOT_STOPPED ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_UNDEPLOY ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_MIGRATE ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_MIGRATE_FAILURE ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_STOPPED_FAILURE ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_UNDEPLOY_FAILURE ||
                  vm->get_lcm_state() == VirtualMachine::BOOT_FAILURE )
        {
            vm->set_state(VirtualMachine::RUNNING);
            if (memory_encryption::requires_protection(*vm))
                vm->settle_confidential_action();

            vm->clear_action();

            vm->set_etime(0);

            vm->set_running_etime(0);

            if (vmpool->update_history(vm.get()) != 0 && (!generation.empty() || vm->capacity_enforced()))
            {
                vm->log("LCM", Log::ERROR, "Cannot persist checked migration completion");
                return;
            }

            if (vmpool->update(vm.get()) != 0 && (!generation.empty() || vm->capacity_enforced() || memory_encryption::requires_protection(*vm)))
            {
                vm->log("LCM", Log::ERROR, "Cannot persist native deployment completion");
                return;
            }
        }
        else if ( vm->get_lcm_state() != VirtualMachine::RUNNING)
        {
            vm->log("LCM", Log::ERROR, "deploy_success_action, VM in a wrong state");
            return;
        }

        std::string reserve_error;
        const bool completed = admission.finish(*vm, true, reserve_error, [&]()
        {
            vm->cleanup_pending(false);
            if (vmpool->update_history(vm.get()) != 0) return -1;
            return vmpool->update(vm.get());
        });
        const bool protected_success = completed && !admission.cleanup_action();
        if (!completed) vm->log("LCM", Log::ERROR, reserve_error);
        vm.reset();

        if (!quota_tmpl.empty())
        {
            Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);
        }

        if (plan_id >= -1)
        {
            auto planm = Nebula::instance().get_planm();
            if (protected_success) planm->action_success(plan_id, action_id, generation);
            else planm->action_failure(plan_id, action_id, generation);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_deploy_failure(int vid, const NativeDriverReply& reply)
{
    trigger_deploy_failed_verified(vid, "", false, reply);
}

void LifeCycleManager::trigger_deploy_failed_verified(int vid, const std::string& cc_generation, bool no_effect, const NativeDriverReply& reply)
{
    trigger([this, vid, reply, cc_generation, no_effect]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }

        if (memory_encryption::requires_protection(*vm))
        {
            const auto state = vm->get_lcm_state();
            if (!vm->confidential_generation_matches(cc_generation) ||
                !vm->confidential_action_result(no_effect ? "NO_EFFECT" : "UNKNOWN") || !vm->confidential_action_matches("DEPLOY") ||
                !(state == VirtualMachine::BOOT || state == VirtualMachine::BOOT_POWEROFF || state == VirtualMachine::BOOT_UNDEPLOY))
            {
                vm->log("LCM", Log::ERROR, "Ignored unmatched protected native failure");
                return;
            }
        }
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "DEPLOY")) return;
        one_drs_admission::LifecycleContext admission(*vm, one_drs_admission::Transition::CLEANUP, true);
        if (native_launch_pending(vm.get()))
        {
            // Keep VM resources and history in custody, not POWEROFF/FAILED
            // where a retry could create a second unverified native effect.
            vm->set_resched(false);
            vm->set_state(VirtualMachine::UNKNOWN);
            vm->log("LCM", Log::ERROR, "Protected launch outcome UNKNOWN; original attempt retained.");
            vmpool->update(vm.get());
            return;
        }

        if (memory_encryption::requires_protection(*vm) && no_effect)
            vm->settle_confidential_action();

        int plan_id   = vm->plan_id();
        int action_id = vm->action_id();
        const auto generation = vm->plan_action_generation();
        const bool enforced = vm->capacity_enforced();

        time_t the_time = time(0);

        if ( vm->get_lcm_state() == VirtualMachine::MIGRATE )
        {
            if (!revert_migrate_after_failure(vm.get(), true) && (!generation.empty() || enforced)) return;
            vm.reset();
            if (!generation.empty() || enforced)
                Nebula::instance().get_planm()->action_failure(plan_id, action_id, generation);
            return;
        }
        else if (vm->get_lcm_state() == VirtualMachine::BOOT)
        {
            vm->set_state(memory_encryption::requires_protection(*vm) ?
                          VirtualMachine::UNKNOWN : VirtualMachine::BOOT_FAILURE);
        }
        else if (vm->get_lcm_state() == VirtualMachine::BOOT_MIGRATE)
        {
            vm->set_state(VirtualMachine::BOOT_MIGRATE_FAILURE);
        }
        else if (vm->get_lcm_state() == VirtualMachine::BOOT_UNKNOWN)
        {
            vm->set_state(VirtualMachine::UNKNOWN);
        }
        else if (vm->get_lcm_state() == VirtualMachine::BOOT_POWEROFF)
        {
            if (memory_encryption::requires_protection(*vm))
            {
                // A lost create/resume acknowledgement is not absence proof.
                // Keep the reservation and allow an explicit containment action.
                vm->set_state(VirtualMachine::UNKNOWN);
            }
            else
            {
                vm->set_state(VirtualMachine::POWEROFF);
                vm->set_state(VirtualMachine::LCM_INIT);
            }
        }
        else if (vm->get_lcm_state() == VirtualMachine::BOOT_SUSPENDED)
        {
            vm->set_state(VirtualMachine::SUSPENDED);
            vm->set_state(VirtualMachine::LCM_INIT);
        }
        else if (vm->get_lcm_state() == VirtualMachine::BOOT_STOPPED)
        {
            vm->set_state(VirtualMachine::BOOT_STOPPED_FAILURE);

            vm->set_etime(the_time);
        }
        else if (vm->get_lcm_state() == VirtualMachine::BOOT_UNDEPLOY)
        {
            if (memory_encryption::requires_protection(*vm))
                vm->set_state(VirtualMachine::UNKNOWN);
            else
            {
                vm->set_state(VirtualMachine::BOOT_UNDEPLOY_FAILURE);
                vm->set_etime(the_time);
            }
        }
        //wrong state + recover failure from failure state
        else if ( vm->get_lcm_state() != VirtualMachine::BOOT_FAILURE &&
                  vm->get_lcm_state() != VirtualMachine::BOOT_MIGRATE_FAILURE &&
                  vm->get_lcm_state() != VirtualMachine::BOOT_UNDEPLOY_FAILURE &&
                  vm->get_lcm_state() != VirtualMachine::BOOT_STOPPED_FAILURE )
        {
            vm->log("LCM", Log::ERROR, "deploy_failure_action, VM in a wrong state");
            return;
        }

        vm->set_running_etime(the_time);

        if (vmpool->update_history(vm.get()) != 0 && (enforced || memory_encryption::requires_protection(*vm))) return;
        if (vmpool->update(vm.get()) != 0 && (enforced || memory_encryption::requires_protection(*vm))) return;
        if (admission.cleanup_action())
        {
            std::string cleanup_error;
            if (!admission.finish(*vm, false, cleanup_error))
                vm->log("LCM", Log::ERROR, cleanup_error);
        }
        else
        {
            admission.close();
            if (admission.protected_action())
                one_drs_admission::invalidate("NATIVE_DEPLOY_FAILURE_REQUIRES_RECOVERY", false);
        }
        vm.reset();

        if (plan_id >= -1)
        {
            auto planm = Nebula::instance().get_planm();
            planm->action_failure(plan_id, action_id, generation);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_shutdown_success(int vid, const NativeDriverReply& reply)
{
    trigger_shutdown_verified(vid, "", reply);
}

void LifeCycleManager::trigger_shutdown_verified(int vid, const std::string& cc_generation, const NativeDriverReply& reply)
{
    trigger([this, vid, reply, cc_generation]
    {
        time_t              the_time = time(0);

        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }
        if (!has_enforced_capacity(vm.get())) return;


        if (memory_encryption::requires_protection(*vm))
        {
            const auto state = vm->get_lcm_state();
            if ((!reply.external && !one_drs_driver::consumed_confidential_success(
                    vm->driver_request(), vm->confidential_action_matches("CANCEL") ? "CANCEL" : "SHUTDOWN",
                    vm->get_state(), state)) ||
                !vm->confidential_generation_matches(cc_generation) ||
                !vm->confidential_action_result("SUCCESS") ||
                !(vm->confidential_action_matches("SHUTDOWN") || vm->confidential_action_matches("CANCEL")) ||
                (state != VirtualMachine::SHUTDOWN && state != VirtualMachine::SHUTDOWN_POWEROFF &&
                 state != VirtualMachine::SHUTDOWN_UNDEPLOY))
            {
                vm->log("LCM", Log::ERROR, "Protected shutdown lacks current domain absence acknowledgement");
                return;
            }
        }

        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "SHUTDOWN")) return;

        Template quota_tmpl;

        int uid = vm->get_uid();
        int gid = vm->get_gid();

        int plan_id   = vm->plan_id();
        int action_id = vm->action_id();
        const auto generation = vm->plan_action_generation();

        auto state = vm->get_lcm_state();

        if (vm->get_vm_exec_status() == "EXECUTING")
        {
            vm->set_vm_exec_attribute("STATUS", "CANCELLED");
            vmpool->update(vm.get());
        }

        if ( vm->get_lcm_state() == VirtualMachine::SHUTDOWN )
        {
            //----------------------------------------------------
            //                   EPILOG STATE
            //----------------------------------------------------
            vm->set_state(VirtualMachine::EPILOG);
            if (memory_encryption::requires_protection(*vm))
                vm->settle_confidential_action();

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            vm->set_epilog_stime(the_time);

            vm->set_running_etime(the_time);

            vmpool->update_history(vm.get());

            if (vmpool->update(vm.get()) != 0 && memory_encryption::requires_protection(*vm))
                return;

            //----------------------------------------------------

            tm->trigger_epilog(false, vm.get());
        }
        else if (vm->get_lcm_state() == VirtualMachine::SHUTDOWN_POWEROFF)
        {
            //----------------------------------------------------
            //                POWEROFF STATE
            //----------------------------------------------------

            if (memory_encryption::requires_protection(*vm))
            {
                // The original dispatch callback consumes the still-pending
                // claim with the POWEROFF row and running quota transition.
                // Do not touch unqualified historical snapshot state here.
                dm->trigger_poweroff_verified(*vm, cc_generation);
                return;
            }

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);

                vmpool->update(vm.get());
            }

            //----------------------------------------------------

            dm->trigger_poweroff_success(*vm);
        }
        else if (vm->get_lcm_state() == VirtualMachine::SHUTDOWN_UNDEPLOY)
        {
            //----------------------------------------------------
            //            EPILOG_UNDEPLOY STATE
            //----------------------------------------------------

            vm->set_state(VirtualMachine::EPILOG_UNDEPLOY);
            if (memory_encryption::requires_protection(*vm))
                vm->settle_confidential_action();

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            vm->set_epilog_stime(the_time);

            vm->set_running_etime(the_time);

            vmpool->update_history(vm.get());

            if (vmpool->update(vm.get()) != 0 && memory_encryption::requires_protection(*vm))
                return;

            //----------------------------------------------------

            tm->trigger_epilog_stop(vm.get());
        }
        else if (vm->get_lcm_state() == VirtualMachine::SAVE_MIGRATE)
        {
            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            start_prolog_migrate(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "shutdown_success_action, VM in a wrong state");
            return;
        }

        vm.reset();

        if (!quota_tmpl.empty())
        {
            Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);
        }

        if (state != VirtualMachine::SAVE_MIGRATE &&
            state != VirtualMachine::SHUTDOWN_POWEROFF && plan_id >= -1)
        {
            auto planm = Nebula::instance().get_planm();
            planm->action_success(plan_id, action_id, generation);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_shutdown_failure(int vid, const NativeDriverReply& reply)
{
    trigger_shutdown_failed_verified(vid, "", false, reply);
}

void LifeCycleManager::trigger_shutdown_failed_verified(int vid, const std::string& cc_generation, bool no_effect, const NativeDriverReply& reply)
{
    trigger([this, vid, reply, cc_generation, no_effect]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        int plan_id   = vm->plan_id();
        int action_id = vm->action_id();
        const auto generation = vm->plan_action_generation();
        const bool enforced = vm->capacity_enforced();

        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }


        if (memory_encryption::requires_protection(*vm))
        {
            const auto state = vm->get_lcm_state();
            if (!vm->confidential_generation_matches(cc_generation) ||
                !vm->confidential_action_result(no_effect ? "NO_EFFECT" : "UNKNOWN") || !(vm->confidential_action_matches("SHUTDOWN") || vm->confidential_action_matches("CANCEL")) ||
                !(state == VirtualMachine::SHUTDOWN || state == VirtualMachine::SHUTDOWN_POWEROFF || state == VirtualMachine::SHUTDOWN_UNDEPLOY))
            {
                vm->log("LCM", Log::ERROR, "Ignored unmatched protected native failure");
                return;
            }
        }
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "SHUTDOWN")) return;
        if (memory_encryption::requires_protection(*vm) && no_effect)
            vm->settle_confidential_action();

        if ( vm->get_lcm_state() == VirtualMachine::SHUTDOWN ||
             vm->get_lcm_state() == VirtualMachine::SHUTDOWN_POWEROFF ||
             vm->get_lcm_state() == VirtualMachine::SHUTDOWN_UNDEPLOY )
        {
            //----------------------------------------------------
            //    RUNNING STATE FROM SHUTDOWN
            //----------------------------------------------------

            vm->set_state(memory_encryption::requires_protection(*vm) ?
                          VirtualMachine::UNKNOWN : VirtualMachine::RUNNING);

            vm->clear_action();

            vmpool->update_history(vm.get());

            if (vmpool->update(vm.get()) != 0 && memory_encryption::requires_protection(*vm))
                return;

            vm->log("LCM", Log::INFO, memory_encryption::requires_protection(*vm) ?
                    "Protected shutdown not established; reservation retained." :
                    "Fail to shutdown VM. Assuming that the VM is still RUNNING.");
        }
        else if (vm->get_lcm_state() == VirtualMachine::SAVE_MIGRATE)
        {
            if (!revert_migrate_after_failure(vm.get(), false) && (!generation.empty() || enforced)) return;
        }
        else
        {
            vm->log("LCM", Log::ERROR, "shutdown_failure_action, VM in a wrong state");
            return;
        }


        vm.reset();

        if (plan_id >= -1)
        {
            auto planm = Nebula::instance().get_planm();
            planm->action_failure(plan_id, action_id, generation);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_prolog_success(int vid, const NativeDriverReply& reply)
{
    trigger([this, vid, reply]
    {
        time_t                  the_time = time(0);
        ostringstream           os;

        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }
        if (!has_enforced_capacity(vm.get())) return;
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "PROLOG")) return;
        one_drs_admission::LifecycleContext admission(*vm, one_drs_admission::Transition::COMPLETE, true);
        if (!admission.cleanup_action() && !prepare_enforced_prolog_transfer(vm.get())) return;
        const bool enforced = vm->capacity_enforced() || !vm->checked_plan_generation().empty();
        const auto persisted = [&vm, enforced](int rc, const char* step)
        {
            if (rc == 0 || !enforced) return true;
            vm->log("LCM", Log::ERROR, std::string("Cannot persist enforced prolog completion; refusing next driver step: ") + step);
            return false;
        };
        std::function<void()> driver_action;


        Template quota_tmpl;
        int uid = vm->get_uid();
        int gid = vm->get_gid();

        VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

        switch (lcm_state)
        {
            //---------------------------------------------------------------------
            //                             BOOT STATE
            //---------------------------------------------------------------------
            case VirtualMachine::PROLOG_RESUME:
            case VirtualMachine::PROLOG_RESUME_FAILURE: //recover success
            case VirtualMachine::PROLOG_UNDEPLOY:
            case VirtualMachine::PROLOG_UNDEPLOY_FAILURE: //recover success
            case VirtualMachine::PROLOG_MIGRATE:
            case VirtualMachine::PROLOG_MIGRATE_FAILURE: //recover success
            case VirtualMachine::PROLOG:
            case VirtualMachine::PROLOG_FAILURE: //recover success
            case VirtualMachine::PROLOG_MIGRATE_UNKNOWN:
            case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE: //recover success
                switch (lcm_state)
                {
                    case VirtualMachine::PROLOG_RESUME:
                    case VirtualMachine::PROLOG_RESUME_FAILURE:
                        driver_action = [this, vid]() { vmm->trigger_restore(vid); };
                        vm->set_state(VirtualMachine::BOOT_STOPPED);
                        break;

                    case VirtualMachine::PROLOG_UNDEPLOY:
                    case VirtualMachine::PROLOG_UNDEPLOY_FAILURE:
                        driver_action = [this, vid]() { vmm->trigger_deploy(vid); };
                        vm->set_state(VirtualMachine::BOOT_UNDEPLOY);
                        break;

                    case VirtualMachine::PROLOG_MIGRATE:
                    case VirtualMachine::PROLOG_MIGRATE_FAILURE: //recover success
                        if (vm->get_action() == VMActions::POFF_MIGRATE_ACTION ||
                            vm->get_action() == VMActions::POFF_HARD_MIGRATE_ACTION)
                        {
                            driver_action = [this, vid]() { vmm->trigger_deploy(vid); };
                            vm->set_state(VirtualMachine::BOOT);
                        }
                        else
                        {
                            driver_action = [this, vid]() { vmm->trigger_restore(vid); };
                            vm->set_state(VirtualMachine::BOOT_MIGRATE);
                        }
                        break;
                    case VirtualMachine::PROLOG_MIGRATE_UNKNOWN:
                    case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
                    case VirtualMachine::PROLOG:
                    case VirtualMachine::PROLOG_FAILURE: //recover success
                        driver_action = [this, vid]() { vmm->trigger_deploy(vid); };
                        vm->set_state(VirtualMachine::BOOT);
                        break;

                    default:
                        return;
                }

                vm->set_prolog_etime(the_time);

                vm->set_running_stime(the_time);

                if (!persisted(vmpool->update_history(vm.get()), "target history") ||
                    !persisted(vmpool->update(vm.get()), "VM state")) return;
                {
                    std::string error;
                    if (!admission.next_dispatch(error))
                    {
                        vm->log("LCM", Log::ERROR, error);
                        return;
                    }
                }
                if (driver_action) driver_action();
                break;

            //---------------------------------------------------------------------
            //                      POWEROFF/SUSPEND STATE
            //---------------------------------------------------------------------
            case VirtualMachine::PROLOG_MIGRATE_POWEROFF:
            case VirtualMachine::PROLOG_MIGRATE_POWEROFF_FAILURE: //recover success
            case VirtualMachine::PROLOG_MIGRATE_SUSPEND:
            case VirtualMachine::PROLOG_MIGRATE_SUSPEND_FAILURE: //recover success
                if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
                {
                    vm->delete_snapshots(quota_tmpl);
                }

                vm->set_prolog_etime(the_time);

                if (!persisted(vmpool->update_history(vm.get()), "target history") ||
                    !persisted(vmpool->update(vm.get()), "VM state")) return;

                admission.close();
                if (lcm_state == VirtualMachine::PROLOG_MIGRATE_POWEROFF||
                    lcm_state == VirtualMachine::PROLOG_MIGRATE_POWEROFF_FAILURE)
                {
                    dm->trigger_poweroff_success(*vm);
                }
                else //PROLOG_MIGRATE_SUSPEND, PROLOG_MIGRATE_SUSPEND_FAILURE
                {
                    dm->trigger_suspend_success(vid);
                }
                break;

            default:
                vm->log("LCM", Log::ERROR, "prolog_success_action, VM in a wrong state");
                break;
        }

        vm.reset();

        if (!quota_tmpl.empty())
        {
            Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_prolog_failure(int vid, const NativeDriverReply& reply)
{
    trigger([this, vid, reply]
    {
        HostShareCapacity sr;

        time_t t = time(0);

        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "PROLOG")) return;
        one_drs_admission::LifecycleContext admission(*vm, one_drs_admission::Transition::CLEANUP, true);
        int plan_id   = vm->plan_id();
        int action_id = vm->action_id();
        const auto generation = vm->plan_action_generation();
        const bool enforced = vm->capacity_enforced() || !generation.empty();
        const auto persisted = [&vm, enforced](int rc, const char* step)
        {
            if (rc == 0 || !enforced) return true;
            vm->log("LCM", Log::ERROR, std::string("Enforced migration recovery remains unresolved: ") + step);
            return false;
        };

        if (vm->capacity_admission_pending())
        {
            vm->log("LCM", Log::ERROR, "Ignoring driver callback before native capacity admission");
            return;
        }


        switch (vm->get_lcm_state())
        {
            case VirtualMachine::PROLOG:
                vm->set_state(VirtualMachine::PROLOG_FAILURE);
                if (!persisted(vmpool->update(vm.get()), "VM state")) return;
                break;

            case VirtualMachine::PROLOG_MIGRATE:
                vm->set_state(VirtualMachine::PROLOG_MIGRATE_FAILURE);
                if (!persisted(vmpool->update(vm.get()), "VM state")) return;
                break;

            case VirtualMachine::PROLOG_MIGRATE_POWEROFF:
                vm->set_state(VirtualMachine::PROLOG_MIGRATE_POWEROFF_FAILURE);
                if (!persisted(vmpool->update(vm.get()), "VM state")) return;
                break;

            case VirtualMachine::PROLOG_MIGRATE_SUSPEND:
                vm->set_state(VirtualMachine::PROLOG_MIGRATE_SUSPEND_FAILURE);
                if (!persisted(vmpool->update(vm.get()), "VM state")) return;
                break;

            case VirtualMachine::PROLOG_MIGRATE_UNKNOWN:
                vm->set_state(VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE);
                if (!persisted(vmpool->update(vm.get()), "VM state")) return;
                break;

            case VirtualMachine::PROLOG_RESUME:
                vm->set_state(VirtualMachine::PROLOG_RESUME_FAILURE);
                if (!persisted(vmpool->update(vm.get()), "VM state")) return;
                break;

            case VirtualMachine::PROLOG_UNDEPLOY:
                vm->set_state(VirtualMachine::PROLOG_UNDEPLOY_FAILURE);
                if (!persisted(vmpool->update(vm.get()), "VM state")) return;
                break;

            //recover failure from failure state
            case VirtualMachine::PROLOG_MIGRATE_FAILURE:
            case VirtualMachine::PROLOG_MIGRATE_POWEROFF_FAILURE:
            case VirtualMachine::PROLOG_MIGRATE_SUSPEND_FAILURE:
            case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
            {
                const bool same_host = vm->get_hid() == vm->get_previous_hid();
                vm->get_capacity(sr);
                if (enforced && (vm->is_pinned() || !sr.nodes.empty() || !sr.pci.empty() ||
                    vm->get_ds_id() != vm->get_previous_ds_id() ||
                    vm->get_cid() != vm->get_previous_cid()))
                {
                    vm->log("LCM", Log::ERROR, "Enforced source recovery requires reconciliation for pinning, PCI, NUMA, datastore or cluster changes; no driver dispatched");
                    return;
                }

                std::unique_ptr<VMGroup> placement_group;
                std::string group_error;
                if (Nebula::instance().get_vmgrouppool()->placement_guard(*vm,
                        vm->get_previous_hid(), false, placement_group, group_error) != 0)
                {
                    vm->log("LCM", Log::ERROR, group_error);
                    return;
                }

                if (admission.protected_action())
                {
                    // Recovery of this exact source is separate from placement.
                    const auto original = admission.identity();
                    const auto original_action = vm->get_action();
                    if (same_host || vm->history_sequence() < 0 ||
                        vm->history_sequence() == INT_MAX ||
                        vm->get_lcm_state() != VirtualMachine::PROLOG_MIGRATE_FAILURE ||
                        vm->enforced_admission_state() != VirtualMachine::ACTIVE ||
                        vm->enforced_admission_lcm_state() != VirtualMachine::RUNNING)
                    {
                        vm->log("LCM", Log::ERROR, "Protected source cleanup requires the original running cold-migration failure");
                        return;
                    }
                    vm->set_prolog_etime(t);
                    vm->set_etime(t);
                    if (!persisted(vmpool->update_history(vm.get()), "failed target history")) return;
                    if (!persisted(hpool->del_checked_capacity(vm->get_hid(), sr),
                                   "failed target capacity release")) return;
                    std::string cleanup_error;
                    if (!persisted(hpool->add_capacity(vm->get_previous_hid(), sr, true,
                                   &cleanup_error, {}, vm.get()), "original source capacity reservation")) return;
                    one_drs_admission::CleanupIdentity cleanup;
                    if (one_drs_admission::begin_cleanup(original, vm->history_sequence() + 1,
                                                        cleanup, cleanup_error) != one_drs_admission::OK)
                    {
                        vm->log("LCM", Log::ERROR, cleanup_error);
                        return;
                    }
                    vm->cp_previous_history();
                    vm->plan_id(original.plan_id);
                    vm->action_id(original.action_id);
                    vm->plan_action_generation(original.generation);
                    vm->checked_plan_generation("");
                    vm->checked_eligibility_sha256("");
                    vm->checked_capacity_pending(false);
                    vm->enforced_admission_canceling(false);
                    vm->capacity_enforced(true);
                    vm->cleanup_identity(cleanup.nonce, cleanup.owner, true);
                    vm->set_action(original_action, -1, -1, -1);
                    vm->set_state(VirtualMachine::PROLOG_MIGRATE);
                    vm->set_stime(t);
                    vm->set_prolog_stime(t);
                    vm->set_vm_info();
                    if (!persisted(vmpool->upsert_checked_history(vm.get()), "source cleanup history") ||
                        !persisted(vmpool->update(vm.get()), "source cleanup VM publication")) return;
                    admission.close();
                    trigger_prolog_success(vm->get_oid());
                    break;
                }

                // Close current history record
                vm->set_prolog_etime(t);
                vm->set_etime(t);

                if (!persisted(vmpool->update_history(vm.get()), "target history")) return;

                switch (vm->get_lcm_state())
                {
                    case VirtualMachine::PROLOG_MIGRATE_FAILURE:
                        vm->set_state(VirtualMachine::PROLOG_MIGRATE);
                        break;
                    case VirtualMachine::PROLOG_MIGRATE_POWEROFF_FAILURE:
                        vm->set_state(VirtualMachine::PROLOG_MIGRATE_POWEROFF);
                        break;
                    case VirtualMachine::PROLOG_MIGRATE_SUSPEND_FAILURE:
                        vm->set_state(VirtualMachine::PROLOG_MIGRATE_SUSPEND);
                        break;
                    case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
                        vm->set_state(VirtualMachine::PROLOG_MIGRATE_UNKNOWN);
                        break;
                    default:
                        break;
                }

                vm->get_capacity(sr);

                if ( !same_host )
                {
                    if (enforced)
                    {
                        if (!persisted(hpool->del_checked_capacity(vm->get_hid(), sr),
                                       "target capacity release")) return;
                    }
                    else hpool->del_capacity(vm->get_hid(), sr);
                }

                // Clone previous history record into a new one
                vm->cp_previous_history();
                if (enforced) vm->capacity_enforced(true);

                vm->set_stime(t);
                vm->set_prolog_stime(t);

                if ( !same_host )
                {
                    std::string capacity_error;
                    if (enforced)
                    {
                        // The admitted recovery scope has no PCI/NUMA allocation
                        // pointers. Keep canonical VM placement at the failed
                        // target until source accounting has committed; a retry
                        // can then adopt an ambiguous committed reservation.
                        const int rc = hpool->add_capacity(vm->get_hid(), sr, true,
                                                           &capacity_error);
                        if (!persisted(rc, "source capacity reservation")) return;
                    }
                    else hpool->add_capacity(vm->get_hid(), sr);
                }

                vm->set_vm_info();

                if (!persisted(enforced ? vmpool->upsert_checked_history(vm.get()) :
                               vmpool->insert_history(vm.get()), "restored source history")) return;

                if (!persisted(vmpool->update(vm.get()), "VM state")) return;

                admission.close();
                trigger_prolog_success(vm->get_oid());
                break;
            }

            case VirtualMachine::PROLOG_RESUME_FAILURE:
            case VirtualMachine::PROLOG_UNDEPLOY_FAILURE:
            case VirtualMachine::PROLOG_FAILURE:
                break;

            default: //wrong state
                vm->log("LCM", Log::ERROR, "prolog_failure_action, VM in a wrong state");
                break;
        }


        admission.close();
        if (admission.protected_action())
            one_drs_admission::invalidate("NATIVE_PROLOG_FAILURE_REQUIRES_RECOVERY", false);
        vm.reset();

        if (plan_id >= -1)
        {
            auto planm = Nebula::instance().get_planm();
            if (generation.empty() && !enforced) planm->action_success(plan_id, action_id);
            else planm->action_failure(plan_id, action_id, generation);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_epilog_success(int vid, const NativeDriverReply& reply)
{
    trigger([this, vid, reply]
    {
        HostShareCapacity sr;

        time_t the_time = time(0);

        VirtualMachine::LcmState state;
        void (DispatchManager::*action)(int);

        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "EPILOG")) return;

        state = vm->get_lcm_state();

        //Recover failure epilog states with success
        if ( state == VirtualMachine::EPILOG_STOP_FAILURE )
        {
            vm->set_state(VirtualMachine::EPILOG_STOP);
        }
        else if ( state == VirtualMachine::EPILOG_UNDEPLOY_FAILURE )
        {
            vm->set_state(VirtualMachine::EPILOG_UNDEPLOY);
        }
        else if ( state == VirtualMachine::EPILOG_FAILURE )
        {
            vm->set_state(VirtualMachine::EPILOG);
        }

        state = vm->get_lcm_state();

        if ( state == VirtualMachine::EPILOG_STOP )
        {
            action = &DispatchManager::trigger_stop_success;
        }
        else if ( state == VirtualMachine::EPILOG_UNDEPLOY )
        {
            action = &DispatchManager::trigger_undeploy_success;
        }
        else if ( state == VirtualMachine::EPILOG )
        {
            action = &DispatchManager::trigger_done;
        }
        else if ( state == VirtualMachine::CLEANUP_RESUBMIT )
        {
            dm->trigger_resubmit(vid);

            vmpool->update(vm.get());

            return;
        }
        else
        {
            vm->log("LCM", Log::ERROR, "epilog_success_action, VM in a wrong state");

            return;
        }

        vm->set_epilog_etime(the_time);

        vm->set_etime(the_time);

        //Do not free VNC ports for STOP as it is stored in checkpoint file
        if ( state != VirtualMachine::EPILOG_STOP )
        {
            vm->release_vnc_port();
        }

        vmpool->update_history(vm.get());

        vm->get_capacity(sr);

        hpool->del_capacity(vm->get_hid(), sr);

        vmpool->update(vm.get());

        //----------------------------------------------------

        (dm->*action)(vid);
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_cleanup_callback(int vid, const NativeDriverReply& reply)
{
    trigger([this, vid, reply]
    {
        VirtualMachine::LcmState state;

        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "CLEANUP")) return;

        state = vm->get_lcm_state();

        if ( state == VirtualMachine::CLEANUP_RESUBMIT )
        {
            dm->trigger_resubmit(vid);

        }
        else
        {
            vm->log("LCM", Log::ERROR, "cleanup_callback_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_epilog_failure(int vid, const NativeDriverReply& reply)
{
    trigger([this, vid, reply]
    {
        VirtualMachine::LcmState state;

        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (!one_drs_driver::consume(vm.get(), vmpool, reply, "EPILOG")) return;

        state = vm->get_lcm_state();

        if ( state == VirtualMachine::CLEANUP_RESUBMIT )
        {
            dm->trigger_resubmit(vid);
        }
        else if ( state == VirtualMachine::EPILOG )
        {
            vm->set_state(VirtualMachine::EPILOG_FAILURE);
            vmpool->update(vm.get());
        }
        else if ( state == VirtualMachine::EPILOG_STOP )
        {
            vm->set_state(VirtualMachine::EPILOG_STOP_FAILURE);
            vmpool->update(vm.get());
        }
        else if ( state == VirtualMachine::EPILOG_UNDEPLOY )
        {
            vm->set_state(VirtualMachine::EPILOG_UNDEPLOY_FAILURE);
            vmpool->update(vm.get());
        }
        //wrong state + recover failure from failure state
        else if ( state != VirtualMachine::EPILOG_FAILURE &&
                  state != VirtualMachine::EPILOG_UNDEPLOY_FAILURE &&
                  state != VirtualMachine::EPILOG_STOP_FAILURE )
        {
            vm->log("LCM", Log::ERROR, "epilog_failure_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_monitor_suspend(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->driver_request_pending() || vm->cleanup_pending()) return;
        if (native_launch_pending(vm.get()))
        {
            // Generic VM status does not prove protected launch policy.
            return;
        }

        if (memory_encryption::requires_protection(*vm))
        {
            // Only the original shutdown/cancel effect may confirm absence.
            // A monitor report must not release capacity or authorize restart.
            if (vm->get_lcm_state() == VirtualMachine::RUNNING)
            {
                vm->set_state(VirtualMachine::UNKNOWN);
                vm->set_resched(false);
                vmpool->update(vm.get());
            }
            return;
        }

        Template quota_tmpl;
        int uid = vm->get_uid();
        int gid = vm->get_gid();

        if ( vm->get_lcm_state() == VirtualMachine::RUNNING ||
             vm->get_lcm_state() == VirtualMachine::UNKNOWN )
        {
            //----------------------------------------------------
            //                  SAVE_SUSPEND STATE
            //----------------------------------------------------

            vm->log("LCM", Log::INFO, "Polling reports that the VM is suspended.");

            vm->set_state(VirtualMachine::SAVE_SUSPEND);

            vm->set_resched(false);

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            vm->set_internal_action(VMActions::MONITOR_ACTION);

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());

            //----------------------------------------------------

            dm->trigger_suspend_success(vid);
        }
        else
        {
            vm->log("LCM", Log::ERROR, "monitor_suspend_action, VM in a wrong state");
            return;
        }

        vm.reset();

        if (!quota_tmpl.empty())
        {
            Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_monitor_done(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->driver_request_pending() || vm->cleanup_pending()) return;

        if ( vm->get_lcm_state() == VirtualMachine::RUNNING )
        {
            //----------------------------------------------------
            //                   UNKNWON STATE
            //----------------------------------------------------

            vm->set_state(VirtualMachine::UNKNOWN);

            vm->set_resched(false);

            vmpool->update(vm.get());
        }
        // This event can be received when the VM is in PROLOG, BOOT...
        // and other transient states (through host monitor probe).
        // Just ignore the callback if VM is not in RUNNING.
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_monitor_poweroff(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->driver_request_pending() || vm->cleanup_pending()) return;
        if (native_launch_pending(vm.get()))
        {
            // Generic VM status does not prove protected launch policy.
            return;
        }

        if (memory_encryption::requires_protection(*vm))
        {
            // Only the original shutdown/cancel effect may confirm absence.
            // A monitor report must not release capacity or authorize restart.
            if (vm->get_lcm_state() == VirtualMachine::RUNNING)
            {
                vm->set_state(VirtualMachine::UNKNOWN);
                vm->set_resched(false);
                vmpool->update(vm.get());
            }
            return;
        }

        Template quota_tmpl;
        int uid = vm->get_uid();
        int gid = vm->get_gid();

        if ( vm->get_lcm_state() == VirtualMachine::RUNNING ||
             vm->get_lcm_state() == VirtualMachine::UNKNOWN )
        {
            //----------------------------------------------------
            //                POWEROFF STATE
            //----------------------------------------------------

            vm->log("LCM", Log::INFO, "VM running but monitor state is POWEROFF");

            if ( !vmm->is_keep_snapshots(vm->get_vmm_mad()) )
            {
                vm->delete_snapshots(quota_tmpl);
            }

            vm->set_resched(false);

            vm->set_state(VirtualMachine::SHUTDOWN_POWEROFF);

            vm->set_internal_action(VMActions::MONITOR_ACTION);

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());

            //----------------------------------------------------

            dm->trigger_poweroff_success(*vm);

        }
        else if ( vm->get_lcm_state() == VirtualMachine::SHUTDOWN ||
                  vm->get_lcm_state() == VirtualMachine::SHUTDOWN_POWEROFF ||
                  vm->get_lcm_state() == VirtualMachine::SHUTDOWN_UNDEPLOY )
        {
            vm->log("LCM", Log::INFO, "VM reported SHUTDOWN by the drivers");

            trigger_shutdown_success(vid);
        }

        vm.reset();

        if (!quota_tmpl.empty())
        {
            Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_monitor_poweron(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }
        if (vm->driver_request_pending() || vm->cleanup_pending()) return;
        if (native_launch_pending(vm.get()))
        {
            // Generic RUNNING observations cannot settle a missing receipt.
            if (vm->get_state() == VirtualMachine::ACTIVE &&
                vm->get_lcm_state() != VirtualMachine::UNKNOWN)
            {
                vm->set_resched(false);
                vm->set_state(VirtualMachine::UNKNOWN);
                vmpool->update(vm.get());
            }
            return;
        }

        if (memory_encryption::requires_protection(*vm))
        {
            // A generic power-state observation lacks verified launch identity
            // and policy. Never promote UNKNOWN/BOOT/POWEROFF to RUNNING here.
            return;
        }

        if ( vm->get_state() == VirtualMachine::POWEROFF ||
             vm->get_state() == VirtualMachine::SUSPENDED )
        {
            VirtualMachineTemplate quota_tmpl;
            string error;

            time_t the_time = time(0);

            int uid = vm->get_uid();
            int gid = vm->get_gid();

            vm->log("VMM", Log::INFO, "VM found again by the drivers");

            vm->set_state(VirtualMachine::ACTIVE);

            vm->set_state(VirtualMachine::RUNNING);

            vm->set_etime(the_time);

            vmpool->update_history(vm.get());

            vm->cp_history();

            vm->set_stime(the_time);

            vm->set_running_stime(the_time);

            vmpool->insert_history(vm.get());

            vmpool->update(vm.get());

            vm->get_quota_template(quota_tmpl, false, true);

            vm.reset();

            Quotas::vm_add(uid, gid, &quota_tmpl);
        }
        else if ( vm->get_state() == VirtualMachine::ACTIVE )
        {
            switch (vm->get_lcm_state())
            {
                case VirtualMachine::UNKNOWN:
                    vm->log("LCM", Log::INFO, "VM found again by the drivers");

                    vm->set_state(VirtualMachine::RUNNING);
                    vmpool->update(vm.get());
                    break;

                case VirtualMachine::BOOT:
                case VirtualMachine::BOOT_POWEROFF:
                case VirtualMachine::BOOT_UNKNOWN :
                case VirtualMachine::BOOT_SUSPENDED:
                case VirtualMachine::BOOT_STOPPED:
                case VirtualMachine::BOOT_UNDEPLOY:
                case VirtualMachine::BOOT_MIGRATE:
                case VirtualMachine::BOOT_MIGRATE_FAILURE:
                case VirtualMachine::BOOT_STOPPED_FAILURE:
                case VirtualMachine::BOOT_UNDEPLOY_FAILURE:
                case VirtualMachine::BOOT_FAILURE:
                    vm->log("LCM", Log::INFO, "VM reported RUNNING by the drivers");

                    trigger_deploy_success(vid);
                    break;

                default:
                    break;
            }
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_attach_success(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG ||
             vm->get_lcm_state() == VirtualMachine::HOTPLUG_PROLOG_POWEROFF )
        {
            vm->log("LCM", Log::INFO, "VM Disk successfully attached.");

            //Reset incremental backup pointer. After attach a new full backup
            //maybe needed
            if (vm->backups().configured())
            {
                int disk_id = -1;

                vector<int> disk_ids;

                if (auto disk = vm->get_attach_disk())
                {
                    disk_id = disk->get_disk_id();
                }

                vm->backup_disk_ids(disk_ids);

                if (find(disk_ids.begin(), disk_ids.end(), disk_id) != disk_ids.end())
                {
                    vm->backups().last_increment_id(-1);
                    vm->backups().incremental_backup_id(-1);
                }
            }

            vm->clear_attach_disk();

            if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
            {
                vm->set_state(VirtualMachine::RUNNING);
            }
            else
            {
                dm->trigger_poweroff_success(vid);
            }

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "attach_success_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_attach_failure(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG ||
             vm->get_lcm_state() == VirtualMachine::HOTPLUG_PROLOG_POWEROFF )
        {
            vmpool->delete_attach_disk(std::move(vm), false);

            vm = vmpool->get(vid);

            if ( vm == nullptr )
            {
                return;
            }

            if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
            {
                vm->set_state(VirtualMachine::RUNNING);
            }
            else
            {
                vm->log("LCM", Log::INFO, "VM Disk attach failure.");

                dm->trigger_poweroff_success(vid);
            }

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "attach_failure_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_detach_success(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG ||
             vm->get_lcm_state() == VirtualMachine::HOTPLUG_EPILOG_POWEROFF )
        {
            vmpool->delete_attach_disk(std::move(vm), true);

            vm = vmpool->get(vid);

            if ( vm == nullptr )
            {
                return;
            }

            if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
            {
                vm->set_state(VirtualMachine::RUNNING);
            }
            else
            {
                vm->log("LCM", Log::INFO, "VM Disk successfully detached.");

                dm->trigger_poweroff_success(vid);
            }

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "detach_success_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_detach_failure(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
        {
            vm->clear_attach_disk();

            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_EPILOG_POWEROFF )
        {
            vm->log("LCM", Log::INFO, "VM Disk detach failure.");

            vm->clear_attach_disk();
            vmpool->update(vm.get());

            dm->trigger_poweroff_success(vid);
        }
        else
        {
            vm->log("LCM", Log::ERROR, "detach_failure_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_snapshot_create_success(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_SNAPSHOT )
        {
            vm->clear_active_snapshot();

            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "snapshot_create_success, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_snapshot_create_failure(int vid)
{
    trigger([this, vid]
    {
        int vm_uid, vm_gid, vm_cid;
        VectorAttribute* snap = nullptr;

        if ( auto vm = vmpool->get(vid) )
        {
            if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_SNAPSHOT )
            {
                vm_uid = vm->get_uid();
                vm_gid = vm->get_gid();
                vm_cid = vm->get_cid();

                snap = vm->get_active_snapshot();

                if (snap)
                {
                    snap = snap->clone();
                }

                vm->delete_active_snapshot();

                vm->set_state(VirtualMachine::RUNNING);

                vmpool->update(vm.get());
            }
            else
            {
                vm->log("LCM", Log::ERROR, "snapshot_create_failure, VM in a wrong state");
            return;
            }
        }
        else
        {
            return;
        }

        if (snap)
        {
            Template quota_tmpl;

            quota_tmpl.add("CLUSTER_ID", vm_cid);
            quota_tmpl.set(snap);

            Quotas::quota_del(Quotas::VM, vm_uid, vm_gid, &quota_tmpl);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_snapshot_revert_success(int vid)
{
    // TODO: snapshot list may be inconsistent with hypervisor info
    // after a revert operation
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_SNAPSHOT )
        {
            vm->clear_active_snapshot();

            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "snapshot_revert_success, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_snapshot_revert_failure(int vid)
{
    trigger_snapshot_revert_success(vid);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_snapshot_delete_success(int vid)
{
    trigger([this, vid]
    {
        int vm_uid, vm_gid, vm_cid;
        VectorAttribute* snap = nullptr;

        if ( auto vm = vmpool->get(vid) )
        {
            if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_SNAPSHOT )
            {
                vm_uid = vm->get_uid();
                vm_gid = vm->get_gid();
                vm_cid = vm->get_cid();

                snap = vm->get_active_snapshot();

                if (snap)
                {
                    snap = snap->clone();
                }

                vm->delete_active_snapshot();

                vm->set_state(VirtualMachine::RUNNING);

                vmpool->update(vm.get());
            }
            else
            {
                vm->log("LCM", Log::ERROR, "snapshot_delete_success, VM in a wrong state");
            return;
            }
        }
        else
        {
            return;
        }

        if (snap)
        {
            Template quota_tmpl;

            quota_tmpl.add("CLUSTER_ID", vm_cid);
            quota_tmpl.set(snap);

            Quotas::quota_del(Quotas::VM, vm_uid, vm_gid, &quota_tmpl);
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_snapshot_delete_failure(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_SNAPSHOT )
        {
            vm->clear_active_snapshot();

            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "snapshot_delete_failure, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_attach_nic_success(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        const bool protected_vm=vm->has_confidential_recovery_marker() || memory_encryption::requires_protection(*vm);
        if (protected_vm)
        {
            if (vm->get_lcm_state()!=VirtualMachine::HOTPLUG_NIC ||
                !vm->confidential_action_matches("ATTACH_NIC") ||
                vm->confidential_launch_generation().empty() ||
                !vm->confidential_action_result("SUCCESS"))
                return;
            vm->clear_attach_nic();
            vm->set_state(VirtualMachine::RUNNING);
            vm->settle_confidential_action();
            vmpool->update(vm.get());
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC )
        {
            vm->clear_attach_nic();

            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC_POWEROFF )
        {
            vm->clear_attach_nic();

            vmpool->update(vm.get());

            dm->trigger_poweroff_success(vid);
        }
        else
        {
            vm->log("LCM", Log::ERROR, "attach_nic_success_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_attach_nic_failure(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if (vm->has_confidential_recovery_marker() || memory_encryption::requires_protection(*vm))
            return; // preserve original native/IPAM custody on failure

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC )
        {
            vm->set_state(VirtualMachine::RUNNING);

            vmpool->delete_attach_nic(std::move(vm));
        }
        else if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC_POWEROFF )
        {
            vmpool->delete_attach_nic(std::move(vm));

            dm->trigger_poweroff_success(vid);
        }
        else
        {
            vm->log("LCM", Log::ERROR, "attach_nic_failure_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_detach_nic_success(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC )
        {
            vm->set_state(VirtualMachine::RUNNING);

            vmpool->delete_attach_nic(std::move(vm));
        }
        else if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC_POWEROFF )
        {
            vmpool->delete_attach_nic(std::move(vm));

            dm->trigger_poweroff_success(vid);
        }
        else
        {
            vm->log("LCM", Log::ERROR, "detach_nic_success_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_detach_nic_failure(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC )
        {
            vm->clear_attach_nic();

            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC_POWEROFF )
        {
            vm->clear_attach_nic();

            vmpool->update(vm.get());

            dm->trigger_poweroff_success(vid);
        }
        else
        {
            vm->log("LCM", Log::ERROR, "detach_nic_failure_action, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_saveas_success(int vid)
{
    trigger([this, vid]
    {
        int image_id;
        int disk_id;
        int rc;
        string tm_mad;
        string snap;
        string ds_id;
        string src;

        if ( auto vm = vmpool->get(vid) )
        {
            rc = vm->get_saveas_disk(disk_id, src, image_id, snap, tm_mad, ds_id);

            vm->clear_saveas_disk();

            if (vm->clear_saveas_state() == -1)
            {
                vm->log("LCM", Log::ERROR, "saveas_success_action, VM in a wrong state");

                vmpool->update(vm.get());

                return;
            }

            vmpool->update(vm.get());
        }
        else
        {
            return;
        }

        if (rc != 0)
        {
            return;
        }

        if ( auto image = ipool->get(image_id) )
        {
            image->clear_saving();

            image->set_state_unlock();

            ipool->update(image.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_saveas_failure(int vid)
{
    trigger([this, vid]
    {
        int image_id;
        int disk_id;
        int rc;
        string tm_mad;
        string snap;
        string ds_id;
        string src;

        if ( auto vm = vmpool->get(vid) )
        {
            rc = vm->get_saveas_disk(disk_id, src, image_id, snap, tm_mad, ds_id);

            vm->clear_saveas_disk();

            if (vm->clear_saveas_state() == -1)
            {
                vm->log("LCM", Log::ERROR, "saveas_failure_action, VM in a wrong state");

                vmpool->update(vm.get());

                return;
            }

            vmpool->update(vm.get());
        }
        else
        {
            return;
        }

        if (rc != 0)
        {
            return;
        }

        if ( auto image = ipool->get(image_id) )
        {
            image->clear_saving();

            image->set_state(Image::ERROR);

            ipool->update(image.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_snapshot_success(int vid)
{
    trigger([this, vid]
    {
        string tm_mad;
        int disk_id, ds_id, snap_id;
        int img_id = -1;

        Template ds_quotas;
        Template vm_quotas;

        bool img_owner, vm_owner;

        Snapshots           snaps(-1, Snapshots::DENY);
        const Snapshots*    tmp_snaps;
        string              error_str;

        VirtualMachine::LcmState state;

        int vm_uid;
        int vm_gid;

        bool   is_persistent;
        bool   persist_snap;
        string target;

        long long disk_size = -1;

        if ( auto vm = vmpool->get(vid) )
        {
            if (vm->get_snapshot_disk(ds_id, tm_mad, disk_id, snap_id) == -1)
            {
                vm->log("LCM", Log::ERROR, "Snapshot DISK could not be found");

                return;
            }

            vm_uid = vm->get_uid();
            vm_gid = vm->get_gid();

            auto disk = vm->get_disk(disk_id);

            state = vm->get_lcm_state();

            switch (state)
            {
                case VirtualMachine::DISK_SNAPSHOT:
                    vm->set_state(VirtualMachine::RUNNING);
                    [[fallthrough]];
                case VirtualMachine::DISK_SNAPSHOT_POWEROFF:
                case VirtualMachine::DISK_SNAPSHOT_SUSPENDED:
                    vm->log("LCM", Log::INFO, "VM disk snapshot operation completed.");
                    disk->revert_snapshot(snap_id, false);
                    break;

                case VirtualMachine::DISK_SNAPSHOT_REVERT_POWEROFF:
                    vm->log("LCM", Log::INFO, "VM disk snapshot operation completed.");
                    disk_size = disk->get_snapshot_size(snap_id);

                    disk->revert_snapshot_quotas(snap_id, ds_quotas, vm_quotas,
                                                 img_owner, vm_owner);
                    disk->revert_snapshot(snap_id, true);

                    if (disk->allow_orphans() == Snapshots::LINEAR)
                    {
                        disk->delete_younger_snapshots(snap_id, ds_quotas, vm_quotas,
                                                       img_owner, vm_owner);
                    }
                    break;

                case VirtualMachine::DISK_SNAPSHOT_DELETE:
                    vm->set_state(VirtualMachine::RUNNING);
                    [[fallthrough]];
                case VirtualMachine::DISK_SNAPSHOT_DELETE_POWEROFF:
                case VirtualMachine::DISK_SNAPSHOT_DELETE_SUSPENDED:
                    vm->log("LCM", Log::INFO, "VM disk snapshot deleted.");
                    disk->delete_snapshot(snap_id, ds_quotas, vm_quotas,
                                          img_owner, vm_owner);
                    break;

                default:
                    vm->log("LCM", Log::ERROR, "disk_snapshot_success, VM in a wrong state");
                    return;
            }

            vm->clear_snapshot_disk();

            tmp_snaps = vm->get_disk_snapshots(disk_id, error_str);

            if (tmp_snaps != nullptr)
            {
                snaps = *tmp_snaps;
            }

            if (!vm_quotas.empty())
            {
                vm_quotas.add("CLUSTER_ID", vm->get_cid());
            }

            disk->vector_value("IMAGE_ID", img_id);

            is_persistent = disk->is_persistent();
            target        = disk->get_tm_target();
            persist_snap  = disk->persistent_snapshots();

            vm->set_vm_info();

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());
        }
        else
        {
            return;
        }

        if ( !ds_quotas.empty() )
        {
            if ( img_owner )
            {
                if (auto img = ipool->get_ro(img_id))
                {
                    int img_uid = img->get_uid();
                    int img_gid = img->get_gid();

                    Quotas::ds_del(img_uid, img_gid, &ds_quotas);
                }
            }

            if ( vm_owner )
            {
                Quotas::ds_del(vm_uid, vm_gid, &ds_quotas);
            }
        }

        if ( !vm_quotas.empty() )
        {
            Quotas::vm_del(vm_uid, vm_gid, &vm_quotas);
        }

        // Update image if it is persistent and ln mode does not clone it
        if ( img_id != -1 && is_persistent && target == "NONE" )
        {
            if (disk_size >= 0)
            {
                imagem->set_image_size(img_id, disk_size);
            }

            if (persist_snap)
            {
                imagem->set_image_snapshots(img_id, snaps);
            }
        }

        switch (state)
        {
            case VirtualMachine::DISK_SNAPSHOT_POWEROFF:
            case VirtualMachine::DISK_SNAPSHOT_REVERT_POWEROFF:
            case VirtualMachine::DISK_SNAPSHOT_DELETE_POWEROFF:
                dm->trigger_poweroff_success(vid);
                break;

            case VirtualMachine::DISK_SNAPSHOT_SUSPENDED:
            case VirtualMachine::DISK_SNAPSHOT_DELETE_SUSPENDED:
                dm->trigger_suspend_success(vid);
                break;

            default:
                return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_snapshot_failure(int vid)
{
    trigger([this, vid]
    {
        string tm_mad;
        int disk_id, ds_id, snap_id;
        int img_id = -1;

        Template ds_quotas;
        Template vm_quotas;

        const VirtualMachineDisk* disk;
        Snapshots           snaps(-1, Snapshots::DENY);
        const Snapshots*    tmp_snaps;
        string              error_str;

        bool img_owner, vm_owner;

        VirtualMachine::LcmState state;

        int vm_uid;
        int vm_gid;

        bool is_persistent;
        bool persist_snap;
        string target;

        if ( auto vm = vmpool->get(vid) )
        {
            if (vm->get_snapshot_disk(ds_id, tm_mad, disk_id, snap_id) == -1)
            {
                vm->log("LCM", Log::ERROR, "Snapshot DISK could not be found");

                return;
            }

            vm_uid = vm->get_uid();
            vm_gid = vm->get_gid();

            state = vm->get_lcm_state();

            switch (state)
            {
                case VirtualMachine::DISK_SNAPSHOT:
                    vm->set_state(VirtualMachine::RUNNING);
                    [[fallthrough]];
                case VirtualMachine::DISK_SNAPSHOT_POWEROFF:
                case VirtualMachine::DISK_SNAPSHOT_SUSPENDED:
                    vm->log("LCM", Log::ERROR, "Could not take disk snapshot.");
                    vm->get_disks().delete_snapshot(disk_id, snap_id, ds_quotas,
                                                    vm_quotas, img_owner, vm_owner);
                    break;

                case VirtualMachine::DISK_SNAPSHOT_DELETE:
                    vm->set_state(VirtualMachine::RUNNING);
                    [[fallthrough]];
                case VirtualMachine::DISK_SNAPSHOT_DELETE_POWEROFF:
                case VirtualMachine::DISK_SNAPSHOT_REVERT_POWEROFF:
                case VirtualMachine::DISK_SNAPSHOT_DELETE_SUSPENDED:
                    vm->log("LCM", Log::ERROR, "VM disk snapshot operation failed.");
                    break;

                default:
                    vm->log("LCM", Log::ERROR, "disk_snapshot_failure, VM in a wrong state");
                    return;
            }

            vm->clear_snapshot_disk();

            tmp_snaps = vm->get_disk_snapshots(disk_id, error_str);

            if (tmp_snaps != nullptr)
            {
                snaps = *tmp_snaps;
            }

            if (!vm_quotas.empty())
            {
                vm_quotas.add("CLUSTER_ID", vm->get_cid());
            }

            disk = vm->get_disk(disk_id);

            disk->vector_value("IMAGE_ID", img_id);

            is_persistent = disk->is_persistent();
            persist_snap  = disk->persistent_snapshots();
            target        = disk->get_tm_target();

            // Update the history record
            vm->set_vm_info();

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());
        }
        else
        {
            return;
        }

        if ( !ds_quotas.empty() )
        {
            if ( img_owner )
            {
                if (auto img = ipool->get_ro(img_id))
                {
                    int img_uid = img->get_uid();
                    int img_gid = img->get_gid();

                    Quotas::ds_del(img_uid, img_gid, &ds_quotas);
                }
            }

            if ( vm_owner)
            {
                Quotas::ds_del(vm_uid, vm_gid, &ds_quotas);
            }
        }

        if ( !vm_quotas.empty() )
        {
            Quotas::vm_del(vm_uid, vm_gid, &vm_quotas);
        }

        // Update image if it is persistent and ln mode does not clone it
        if ( img_id != -1 && is_persistent && target != "SYSTEM" && persist_snap)
        {
            imagem->set_image_snapshots(img_id, snaps);
        }

        switch (state)
        {
            case VirtualMachine::DISK_SNAPSHOT_POWEROFF:
            case VirtualMachine::DISK_SNAPSHOT_REVERT_POWEROFF:
            case VirtualMachine::DISK_SNAPSHOT_DELETE_POWEROFF:
                dm->trigger_poweroff_success(vid);
                break;

            case VirtualMachine::DISK_SNAPSHOT_SUSPENDED:
            case VirtualMachine::DISK_SNAPSHOT_DELETE_SUSPENDED:
                dm->trigger_suspend_success(vid);
                break;

            default:
                return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_lock_success(int vid)
{
    trigger([this, vid]
    {
        set<int> ids;

        auto vm = vmpool->get(vid);

        if (!vm)
        {
            return;
        }

        if ( vm->get_state() != VirtualMachine::CLONING &&
             vm->get_state() != VirtualMachine::CLONING_FAILURE )
        {
            return;
        }

        vm->get_cloning_image_ids(ids);

        vector<tuple<int, string, string>> ready;
        set<int> error;

        for (auto id : ids)
        {
            if (auto image = ipool->get(id))
            {
                switch (image->get_state())
                {
                    case Image::USED:
                    case Image::USED_PERS:
                        ready.push_back(make_tuple(id, image->get_source(),
                                    image->get_format()));
                        break;

                    case Image::ERROR:
                        error.insert(id);
                        break;

                    case Image::INIT:
                    case Image::READY:
                    case Image::DISABLED:
                    case Image::LOCKED:
                    case Image::CLONE:
                    case Image::DELETE:
                    case Image::LOCKED_USED:
                    case Image::LOCKED_USED_PERS:
                        break;
                }
            }
        }

        bool do_place = false;

        for (const auto& rit : ready)
        {
            vm->clear_cloning_image_id(get<0>(rit), get<1>(rit), get<2>(rit));
        }

        if (ids.size() == ready.size())
        {
            bool on_hold = false;

            vm->get_template_attribute("SUBMIT_ON_HOLD", on_hold);

            if (on_hold)
            {
                vm->set_state(VirtualMachine::HOLD);
            }
            else
            {
                // Automatic requirements are not recalculated on purpose

                vm->set_state(VirtualMachine::PENDING);

                do_place = true;

            }
        }
        else if (error.size() > 0)
        {
            vm->set_state(VirtualMachine::CLONING_FAILURE);
        }
        else
        {
            vm->set_state(VirtualMachine::CLONING);
        }

        vmpool->update(vm.get());

        if ( do_place )
        {
            Nebula::instance().get_sm()->trigger_place();
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_lock_failure(int vid)
{
    trigger_disk_lock_success(vid);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_resize_success(int vid)
{
    trigger([this, vid]
    {
        int img_id = -1;
        long long size;

        bool is_persistent;
        string target;

        VirtualMachine::LcmState state;

        if ( auto vm = vmpool->get(vid) )
        {
            state = vm->get_lcm_state();

            switch (state)
            {
                case VirtualMachine::DISK_RESIZE:
                    vm->set_state(VirtualMachine::RUNNING);
                    [[fallthrough]];

                case VirtualMachine::DISK_RESIZE_POWEROFF:
                case VirtualMachine::DISK_RESIZE_UNDEPLOYED:
                    vm->log("LCM", Log::INFO, "VM disk resize operation completed.");

                    break;

                default:
                    vm->log("LCM", Log::ERROR, "disk_resize_success, VM in a wrong state");
                    return;
            }

            VirtualMachineDisk * disk = vm->get_resize_disk();

            if ( disk != nullptr )
            {
                disk->clear_resize(false);

                is_persistent = disk->is_persistent();
                target        = disk->get_tm_target();

                disk->vector_value("IMAGE_ID", img_id);
                disk->vector_value("SIZE", size);

                vmpool->update(vm.get());
            }
            else
            {
                vm->log("LCM", Log::ERROR, "disk_resize_success, "
                        "VM doesn't have a disk resize operation in progress");
            }
        }
        else
        {
            return;
        }

        // Update image if it is persistent and ln mode does not clone it
        if ( img_id != -1 && is_persistent && target == "NONE" )
        {
            imagem->set_image_size(img_id, size);
        }

        switch (state)
        {
            case VirtualMachine::DISK_RESIZE_POWEROFF:
                dm->trigger_poweroff_success(vid);
                break;

            case VirtualMachine::DISK_RESIZE_UNDEPLOYED:
                dm->trigger_undeploy_success(vid);
                break;

            default:
                return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_resize_failure(int vid)
{
    trigger([this, vid]
    {
        Template ds_deltas;
        Template vm_deltas;

        int img_id = -1;
        long long size_prev, size;

        VirtualMachine::LcmState state;

        int vm_uid;
        int vm_gid;

        bool img_quota, vm_quota;

        if ( auto vm = vmpool->get(vid) )
        {
            state = vm->get_lcm_state();

            switch (state)
            {
                case VirtualMachine::DISK_RESIZE:
                    vm->set_state(VirtualMachine::RUNNING);
                    [[fallthrough]];
                case VirtualMachine::DISK_RESIZE_POWEROFF:
                case VirtualMachine::DISK_RESIZE_UNDEPLOYED:
                    vm->log("LCM", Log::INFO, "VM disk resize operation failed.");

                    break;

                default:
                    vm->log("LCM", Log::ERROR, "disk_resize_failure, VM in a wrong state");
                    return;
            }

            VirtualMachineDisk * disk = vm->get_resize_disk();

            if ( disk == nullptr )
            {
                vm->log("LCM", Log::ERROR,
                        "disk_resize_failure, but no resize operation in progress");
                return;
            }

            vm_uid = vm->get_uid();
            vm_gid = vm->get_gid();

            disk->vector_value("IMAGE_ID", img_id);
            disk->vector_value("SIZE", size);
            disk->vector_value("SIZE_PREV", size_prev);

            disk->resize_quotas(size - size_prev, ds_deltas, vm_deltas, img_quota, vm_quota);

            if (!vm_deltas.empty())
            {
                vm_deltas.add("CLUSTER_ID", vm->get_cid());
            }

            disk->clear_resize(true);

            vm->set_vm_info();

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());
        }
        else
        {
            return;
        }

        // Restore quotas
        if ( img_quota && img_id != -1 )
        {
            if (auto img = ipool->get_ro(img_id))
            {
                int img_uid = img->get_uid();
                int img_gid = img->get_gid();

                Quotas::ds_del(img_uid, img_gid, &ds_deltas);
            }
        }

        if ( vm_quota )
        {
            Quotas::ds_del(vm_uid, vm_gid, &ds_deltas);
        }

        if ( !vm_deltas.empty() )
        {
            Quotas::vm_del(vm_uid, vm_gid, &vm_deltas);
        }

        switch (state)
        {
            case VirtualMachine::DISK_RESIZE_POWEROFF:
                dm->trigger_poweroff_success(vid);
                break;

            case VirtualMachine::DISK_RESIZE_UNDEPLOYED:
                dm->trigger_undeploy_success(vid);
                break;

            default:
                return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_update_conf_success(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
        {
            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "update_conf_success, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_update_conf_failure(int vid)
{
    trigger([this, vid]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
        {
            vm->set_state(VirtualMachine::RUNNING);

            vmpool->update(vm.get());
        }
        else
        {
            vm->log("LCM", Log::ERROR, "update_conf_failure, VM in a wrong state");
            return;
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_resize_success(int vid)
{
    trigger([this, vid]
    {
        if ( auto vm = vmpool->get(vid) )
        {
            VirtualMachine::LcmState state = vm->get_lcm_state();

            if (state == VirtualMachine::HOTPLUG_RESIZE)
            {
                vm->set_state(VirtualMachine::RUNNING);
                vm->log("LCM", Log::INFO, "VM resize operation completed.");
            }
            else
            {
                vm->log("LCM", Log::ERROR, "hotplug_resize_success, VM in a wrong state");
                return;
            }

            vm->reset_resize();

            vmpool->update(vm.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_resize_failure(int vid)
{
    trigger([this, vid]
    {
        Template deltas;
        int vm_uid, vm_gid;

        if ( auto vm = vmpool->get(vid) )
        {
            HostShareCapacity sr, sr_orig;

            VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

            if (lcm_state == VirtualMachine::HOTPLUG_RESIZE)
            {
                vm->set_state(VirtualMachine::RUNNING);
                vm->log("LCM", Log::INFO,
                        "VM hotplug resize operation fails");
            }
            else
            {
                vm->log("LCM", Log::ERROR,
                        "hotplug resize fails, VM in a wrong state: " + vm->state_str());
                return;
            }

            vm->get_capacity(sr);

            auto vattr = vm->get_template_attribute("RESIZE");

            if (vattr)
            {
                vm_uid = vm->get_uid();
                vm_gid = vm->get_gid();

                string error;
                float ocpu, ncpu;
                long omem, nmem;
                unsigned int ovcpu, nvcpu;

                vm->get_template_attribute("MEMORY", nmem);
                vm->get_template_attribute("CPU", ncpu);
                vm->get_template_attribute("VCPU", nvcpu);

                vattr->vector_value("CPU", ocpu);
                vattr->vector_value("VCPU", ovcpu);
                vattr->vector_value("MEMORY", omem);

                deltas.add("CLUSTER_ID", vm->get_cid());
                deltas.add("MEMORY", nmem - omem);
                deltas.add("CPU", ncpu - ocpu);
                deltas.add("VCPU", nvcpu - ovcpu);

                auto state = vm->get_state();

                if (state == VirtualMachine::PENDING || state == VirtualMachine::HOLD ||
                    (state == VirtualMachine::ACTIVE &&
                     vm->get_lcm_state() == VirtualMachine::RUNNING))
                {
                    deltas.add("RUNNING_MEMORY", nmem - omem);
                    deltas.add("RUNNING_CPU", ncpu - ocpu);
                    deltas.add("RUNNING_VCPU", nvcpu - ovcpu);
                }

                vm->resize(ocpu, omem, ovcpu, error);
            }
            else
            {
                NebulaLog::error("LCM",
                                 "HOTPLUG_RESIZE failure, unable to revert VM and quotas");
            }

            vm->get_capacity(sr_orig);

            vm->reset_resize();

            vm->set_vm_info();

            vmpool->update_history(vm.get());

            vmpool->update(vm.get());

            // Revert host capacity
            if (auto host = hpool->get(vm->get_hid()))
            {
                host->del_capacity(sr);

                host->add_capacity(sr_orig);

                hpool->update(host.get());
            }
        }
        else
        {
            return;
        }

        // Quota rollback
        Quotas::quota_del(Quotas::VM, vm_uid, vm_gid, &deltas);
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_restore_success(int vid)
{
    trigger([this, vid]
    {
        Template vm_quotas_snp;
        vector<Template *> ds_quotas_snp;
        int uid = -1, gid = -1;

        if ( auto vm = vmpool->get(vid) )
        {
            VirtualMachine::LcmState state = vm->get_lcm_state();

            if (state == VirtualMachine::RESTORE)
            {
                uid = vm->get_uid();
                gid = vm->get_gid();

                vm->delete_snapshots(vm_quotas_snp);
                vm->delete_non_persistent_disk_snapshots(vm_quotas_snp, ds_quotas_snp);

                if ( vm->backups().configured() )
                {
                    vm->backups().last_increment_id(-1);
                    vm->backups().incremental_backup_id(-1);
                }

                vm->set_state(VirtualMachine::POWEROFF);
                vm->set_state(VirtualMachine::LCM_INIT);
                vm->log("LCM", Log::INFO, "VM restore operation completed.");
            }
            else
            {
                vm->log("LCM", Log::ERROR, "VM restore success, VM in a wrong state");
                return;
            }

            vmpool->update(vm.get());
        }

        if (!vm_quotas_snp.empty())
        {
            Quotas::quota_del(Quotas::VM, uid, gid, &vm_quotas_snp);
        }

        if ( !ds_quotas_snp.empty() )
        {
            Quotas::ds_del_recreate(uid, gid, ds_quotas_snp);
        }

    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_disk_restore_failure(int vid)
{
    trigger([this, vid]
    {
        if ( auto vm = vmpool->get(vid) )
        {
            VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

            if (lcm_state == VirtualMachine::RESTORE)
            {
                vm->set_state(VirtualMachine::POWEROFF);
                vm->set_state(VirtualMachine::LCM_INIT);
                vm->log("LCM", Log::INFO, "VM restore operation fails");
            }
            else
            {
                vm->log("LCM", Log::ERROR,
                        "restore fails, VM in a wrong state: " + vm->state_str());
                return;
            }

            vmpool->update(vm.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

static int create_backup_image(VirtualMachine * vm, string& msg)
{
    Nebula& nd = Nebula::instance();

    auto ipool  = nd.get_ipool();
    auto dspool = nd.get_dspool();

    int i_id;
    string error_str;

    auto& backups = vm->backups();

    /* ------------------------------------------------------------------ */
    /* Get datastore backup information                                   */
    /* ------------------------------------------------------------------ */
    string ds_name, ds_mad, ds_data;

    Datastore::DatastoreType ds_type;
    Image::DiskType          ds_dtype;

    int ds_id = backups.last_datastore_id();

    if (auto ds = dspool->get_ro(ds_id))
    {
        ds_name  = ds->get_name();
        ds_dtype = ds->get_disk_type();
        ds_type  = ds->get_type();
        ds_mad   = ds->get_ds_mad();

        ds->to_xml(ds_data);
    }
    else
    {
        msg = "backup datastore does not exist";

        return -1;
    }

    /* ------------------------------------------------------------------ */
    /* Create Image for the backup snapshot                               */
    /* ------------------------------------------------------------------ */
    time_t the_time;
    char   tbuffer[80];

    struct tm * tinfo;
    ostringstream oss;

    time(&the_time);
    tinfo = localtime(&the_time);

    strftime(tbuffer, 80, "%d-%b %H.%M.%S", tinfo); //18-Jun 08.30.15

    oss << vm->get_oid() << " " << tbuffer;

    auto itmp = make_unique<ImageTemplate>();

    itmp->add("NAME",   oss.str());
    itmp->add("SOURCE", backups.last_backup_id());
    itmp->add("SIZE",   backups.last_backup_size());
    itmp->add("FORMAT", backups.last_backup_format());
    itmp->add("VM_ID",  vm->get_oid());
    itmp->add("TYPE",   Image::type_to_str(Image::BACKUP));

    if (backups.backup_job_id() != -1)
    {
        itmp->add("BACKUP_JOB_ID", backups.backup_job_id());
    }

    vector<int> configured_disk_ids;

    backups.get_disk_ids(configured_disk_ids);

    if (!configured_disk_ids.empty())
    {
        itmp->add("BACKUP_SELECTED_DISKS", "YES");
    }

    int rc = ipool->allocate(vm->get_uid(),
                             vm->get_gid(),
                             vm->get_uname(),
                             vm->get_gname(),
                             0177,
                             move(itmp),
                             ds_id,
                             ds_name,
                             ds_dtype,
                             ds_data,
                             ds_type,
                             ds_mad,
                             "-",
                             "",
                             -1,
                             &i_id,
                             error_str);
    if ( rc < 0 )
    {
        msg = "backup image allocate error: " + error_str;

        return -1;
    }

    return i_id;
}

/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_backup_success(int vid, const std::string& generation)
{
    trigger([this, vid, generation]
    {
        auto vm = vmpool->get(vid);

        if ( vm == nullptr )
        {
            return;
        }

        const bool protected_backup = memory_encryption::requires_protection(*vm);
        const auto protected_generation = vm->confidential_launch_generation();
        if (protected_backup && (!vm->confidential_action_matches("BACKUP") ||
            !vm->confidential_action_result("SUCCESS") || !vm->confidential_generation_matches(generation) ||
            vm->get_lcm_state() != VirtualMachine::BACKUP_POWEROFF ||
            !vm->backups().cbt_mode() || vm->backups().last_increment_id() != -1 ||
            vm->backups().incremental_backup_id() != -1 || vm->backups().keep_last() != 0 ||
            vm->backups().backup_job_id() != -1))
            return;

        /* ------------------------------------------------------------------ */
        /* State update and Quota values (worst case)                         */
        /* ------------------------------------------------------------------ */
        string error;

        Template  ds_deltas;

        int vm_uid = vm->get_uid();
        int vm_gid = vm->get_gid();

        auto& backups = vm->backups();

        int ds_id = backups.last_datastore_id();
        int bj_id = backups.backup_job_id();

        int incremental_id = backups.incremental_backup_id();
        int keep_last      = backups.keep_last();
        Backups::Mode mode = backups.mode();

        vector<int> backup_disk_ids;

        vm->backup_disk_ids(backup_disk_ids);

        long long reserved_sz = vm->backup_size(ds_deltas);
        long long real_sz     = 0;

        one_util::str_cast(backups.last_backup_size(), real_sz);
        if (protected_backup && (real_sz <= 0 || real_sz > reserved_sz))
            return;

        ds_deltas.add("DATASTORE", backups.last_datastore_id());

        if (mode == Backups::FULL || incremental_id == -1)
        {
            ds_deltas.add("IMAGES", 1);
        }
        else
        {
            ds_deltas.add("IMAGES", 0);
        }

        switch(vm->get_lcm_state())
        {
            case VirtualMachine::BACKUP:
                vm->set_state(VirtualMachine::RUNNING);
                break;

            case VirtualMachine::BACKUP_POWEROFF:
                vm->set_state(VirtualMachine::POWEROFF);
                vm->set_state(VirtualMachine::LCM_INIT);
                break;

            default:
                vm->log("LCM", Log::ERROR, "backup_success, VM in wrong state");
                vm.reset();

                Quotas::ds_del(vm_uid, vm_gid, &ds_deltas);
                return;
        }

        /* ------------------------------------------------------------------ */
        /* Create Backup image if needed                                      */
        /* ------------------------------------------------------------------ */
        int image_id   = -1;
        int increments = -1;

        std::set<int> delete_ids;

        if (mode == Backups::FULL || incremental_id == -1)
        {
            image_id = create_backup_image(vm.get(), error);

            if ( image_id == -1 )
            {
                goto error_image_create;
            }

            backups.add(image_id);

            backups.remove_last(delete_ids);

            if (auto image = ipool->get(image_id))
            {
                for (auto id : backup_disk_ids)
                {
                    image->add_backup_disk(id);
                }

                if (ipool->update(image.get()) != 0 && protected_backup)
                    return;
            }
            else if (protected_backup)
                return;
        }

        /* ------------------------------------------------------------------ */
        /* Update backup information for increments                           */
        /* ------------------------------------------------------------------ */

        if (mode == Backups::INCREMENT)
        {
            Increment::Type itype;

            if (incremental_id == -1)
            {
                backups.incremental_backup_id(image_id);
                itype = Increment::FULL;
            }
            else
            {
                image_id = backups.incremental_backup_id();
                itype = Increment::INCREMENT;
            }

            if (auto image = ipool->get(image_id))
            {
                int rc = image->add_increment(backups.last_backup_id(), real_sz, itype);

                if ( rc == -1)
                {
                    error = "cannot add increment to backup image";
                    goto error_increment_update;
                }

                backups.last_increment_id(image->last_increment_id());

                increments = image->increments().total();
                ds_id      = image->get_ds_id();

                if (ipool->update(image.get()) != 0 && protected_backup)
                    return;
            }
            else
            {
                error = "backup image does not exists";
                goto error_increment_update;
            }
        }

        backups.last_backup_clear();

        if (delete_ids.size() > 0)
        {
            // FULL & backups > keep_last
            ostringstream oss;

            oss << "Removing backup snapshots:";

            for (int i : delete_ids)
            {
                oss << " " << i;
            }

            vm->log("LCM", Log::INFO, oss.str());
        }
        else if (keep_last > 0 && increments > keep_last)
        {
            // INCREMENTAL & increments > keep_last
            ostringstream oss;

            oss << "Removing " << increments - keep_last << " backup increments";

            vm->log("LCM", Log::INFO, oss.str());

            //Flag the flatten operation to prevent race coditions with backup
            backups.active_flatten(true);
        }

        if (vmpool->update(vm.get()) != 0 && protected_backup)
            return;

        vm.reset();

        /* ------------------------------------------------------------------ */
        /* Add image to the datastore and forget keep_last backups            */
        /* ------------------------------------------------------------------ */
        if (mode == Backups::FULL || incremental_id == -1)
        {
            if ( auto ds = dspool->get(ds_id) )
            {
                ds->add_image(image_id);

                if (dspool->update(ds.get()) != 0 && protected_backup)
                    return;
            }
            else if (protected_backup)
                return;

            for (int i : delete_ids)
            {
                if ( imagem->delete_image(i, error) != 0 )
                {
                    ostringstream oss;

                    oss << "backup_success, cannot remove VM backup " << i
                        << " : " << error;

                    NebulaLog::error("LCM", oss.str());
                }
            }
        }
        else if (mode == Backups::INCREMENT && keep_last > 0 && increments > keep_last)
        {
            ostringstream oss;

            oss << "<EXTRA_DATA>"
                << "<KEEP_LAST>" << keep_last << "</KEEP_LAST>"
                << "</EXTRA_DATA>";

            if ( imagem->flatten_increments(image_id, ds_id, oss.str(), error) != 0 )
            {
                oss.str("");

                oss << "backup_success, cannot flatten backup increments for image "
                    << image_id << " : " << error;

                NebulaLog::error("LCM", oss.str());
            }
        }

        /* ------------------------------------------------------------------ */
        /* Update quotas, count real size of the backup                       */
        /* ------------------------------------------------------------------ */
        ds_deltas.replace("SIZE", reserved_sz - real_sz);
        ds_deltas.replace("IMAGES", 0);

        Quotas::ds_del(vm_uid, vm_gid, &ds_deltas);

        /* ------------------------------------------------------------------ */
        /* Remove VM from Backup Job pending list                             */
        /* ------------------------------------------------------------------ */
        if (auto bj = bjpool->get(bj_id))
        {
            bj->backup_finished(vid, true);

            bjpool->update(bj.get());
        }

        if (protected_backup)
        {
            auto current = vmpool->get(vid);
            if (!current || !current->confidential_generation_matches(protected_generation) ||
                !current->confidential_action_result("SUCCESS") ||
                current->get_state() != VirtualMachine::POWEROFF ||
                current->backups().incremental_backup_id() != image_id ||
                current->backups().last_increment_id() != 0)
                return;
            current->settle_confidential_action();
            if (vmpool->update(current.get()) != 0)
                return;
        }
        return;

error_increment_update:
        if (incremental_id == -1)
        {
            backups.incremental_backup_id(-1);
            backups.del(image_id);
        }

error_image_create:
        vm->log("LCM", Log::ERROR, "backup_success, " + error);
        vmpool->update(vm.get());
        // The physical archive may already exist. Do not release protected
        // quota/reservations or re-run allocation after uncertain metadata.
        if (protected_backup)
            return;
        vm.reset();

        Quotas::ds_del(vm_uid, vm_gid, &ds_deltas);
        return;
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_backup_failure(int vid)
{
    trigger([this, vid]
    {
        int vm_uid{0}, vm_gid{0}, bj_id{-1};
        Template ds_deltas;

        if ( auto vm = vmpool->get(vid) )
        {
            if (memory_encryption::requires_protection(*vm))
            {
                // A failed protected storage action may have produced a
                // partial archive. Keep the original reservation held.
                if (vm->confidential_action_matches("BACKUP") &&
                    vm->confidential_generation_matches(vm->confidential_launch_generation()) &&
                    vm->acknowledge_confidential_action("UNKNOWN"))
                    vmpool->update(vm.get());
                return;
            }
            switch(vm->get_lcm_state())
            {
                case VirtualMachine::BACKUP:
                    vm->set_state(VirtualMachine::RUNNING);
                    break;

                case VirtualMachine::BACKUP_POWEROFF:
                    vm->set_state(VirtualMachine::POWEROFF);
                    vm->set_state(VirtualMachine::LCM_INIT);
                    break;

                default:
                    vm->log("LCM", Log::ERROR, "backup_failure, VM in a wrong state");
                    break;
            }

            vm_uid = vm->get_uid();
            vm_gid = vm->get_gid();

            auto& backups = vm->backups();
            int incremental_id = backups.incremental_backup_id();
            Backups::Mode mode = backups.mode();
            bj_id = backups.backup_job_id();

            vm->backup_size(ds_deltas);
            ds_deltas.add("DATASTORE", vm->backups().last_datastore_id());

            if (mode == Backups::FULL || incremental_id == -1)
            {
                ds_deltas.add("IMAGES", 1);
            }

            backups.last_backup_clear();

            vmpool->update(vm.get());
        }

        // Quota rollback
        Quotas::ds_del(vm_uid, vm_gid, &ds_deltas);

        /* Remove VM from Backup Job pending list                             */
        /* ------------------------------------------------------------------ */
        if (auto bj = bjpool->get(bj_id))
        {
            bj->backup_finished(vid, false);

            // todo Add failure to BJ?
            bjpool->update(bj.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_exec_success(int vid)
{
    trigger([this, vid]
    {
        if ( auto vm = vmpool->get(vid) )
        {
            VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

            if (lcm_state != VirtualMachine::HOTPLUG)
            {
                vm->log("LCM", Log::ERROR, "VM exec success, VM in a wrong state");
                return;
            }

            vm->set_state(VirtualMachine::RUNNING);
            vm->log("LCM", Log::INFO, "VM exec operation completed.");

            vm->set_vm_exec_attribute("STATUS", "EXECUTING");
            vmpool->update(vm.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_exec_failure(int vid)
{
    trigger([this, vid]
    {
        if ( auto vm = vmpool->get(vid) )
        {
            VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

            if (lcm_state != VirtualMachine::HOTPLUG)
            {
                vm->log("LCM", Log::ERROR,
                        "VM exec fails, VM in a wrong state: " + vm->state_str());
                return;
            }

            vm->set_state(VirtualMachine::RUNNING);
            vm->log("LCM", Log::INFO, "VM exec operation fails");

            vm->set_vm_exec_attribute("STATUS", "ERROR");
            vmpool->update(vm.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_exec_cancel_success(int vid)
{
    trigger([this, vid]
    {
        if ( auto vm = vmpool->get(vid) )
        {
            VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

            if (lcm_state != VirtualMachine::HOTPLUG)
            {
                vm->log("LCM", Log::ERROR, "VM cancel exec success, VM in a wrong state");
                return;
            }

            vm->set_state(VirtualMachine::RUNNING);
            vm->log("LCM", Log::INFO, "VM cancel exec operation completed.");

            vm->set_vm_exec_attribute("STATUS", "CANCELLED");
            vmpool->update(vm.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void LifeCycleManager::trigger_exec_cancel_failure(int vid)
{
    trigger([this, vid]
    {
        if ( auto vm = vmpool->get(vid) )
        {
            VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

            if (lcm_state != VirtualMachine::HOTPLUG)
            {
                vm->log("LCM", Log::ERROR,
                        "VM cancel exec fails, VM in a wrong state: " + vm->state_str());
                return;
            }

            vm->set_state(VirtualMachine::RUNNING);
            vm->log("LCM", Log::INFO, "VM cancel exec operation fails");

            vm->set_vm_exec_attribute("STATUS", "ERROR");
            vmpool->update(vm.get());
        }
    });
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
