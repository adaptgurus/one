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

#include "DispatchManager.h"
#include "NativeDriverRequest.h"
#include "NebulaLog.h"
#include <fstream>

#include "DatastorePool.h"
#include "VirtualMachineManager.h"
#include "MemoryEncryptionProfile.h"
#include "ConfidentialNICAttachment.h"
#include "ConfidentialHeldDestruction.h"
#include "AcceleratorAdmission.h"
#include "TransferManager.h"
#include "ImageManager.h"
#include "LifeCycleManager.h"
#include "Quotas.h"
#include "Request.h"
#include "Nebula.h"
#include "ClusterPool.h"
#include "HostPool.h"
#include "VirtualMachinePool.h"
#include "NativeVMMemoryPolicy.h"
#include "VirtualNetworkPool.h"
#include "VirtualRouterPool.h"
#include "SecurityGroupPool.h"
#include "ScheduledActionPool.h"
#include "SchedulerManager.h"
#include "OneDRSAdmission.h"
#include <cmath>
#include <functional>
#include <limits>

using namespace std;

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::deploy(unique_ptr<VirtualMachine> vm,
                            const RequestAttributes& ra)
{
    ostringstream oss;
    int vid;

    if ( vm == nullptr )
    {
        return -1;
    }

    if (native_launch_pending(vm.get()) ||
        (vm->get_state()==VirtualMachine::STOPPED &&
         !native_vm_allows_memory_transfer(vm.get())))
    {
        return -1;
    }

    if (native_gpu_guarded(vm.get()) && !vm->hasHistory() &&
        vm->get_state() == VirtualMachine::HOLD)
    {
        return -1;
    }

    vid = vm->get_oid();

    oss << "Deploying VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if ( vm->get_state() == VirtualMachine::PENDING ||
         vm->get_state() == VirtualMachine::HOLD ||
         vm->get_state() == VirtualMachine::STOPPED ||
         vm->get_state() == VirtualMachine::UNDEPLOYED )
    {
        vm->set_state(VirtualMachine::ACTIVE);

        if (vmpool->update(vm.get()) != 0 &&
            (vm->capacity_enforced() || memory_encryption::requires_protection(*vm))) return -2;

        lcm->trigger_deploy(vid, ra.capacity_admission_sequence);
    }
    else
    {
        goto error;
    }

    return 0;

error:
    oss.str("");
    oss << "Could not deploy VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    return -1;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::migrate(VirtualMachine * vm, int poff_migrate,
                             const RequestAttributes& ra)
{
    ostringstream oss;
    int           vid;

    if ( vm == nullptr )
    {
        return -1;
    }

    if (memory_encryption::requires_protection(*vm))
    {
        vm->log("DiM", Log::ERROR, "Unqualified migration of memory-encrypted VM");
        return -1;
    }

    if (!native_vm_allows_memory_transfer(vm))
    {
        vm->log("DiM", Log::ERROR, "Unqualified memory or accelerator migration denied");
        return -1;
    }

    vid = vm->get_oid();

    oss << "Migrating VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    const bool checked_pending =
        vm->get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING &&
        !ra.checked_plan_generation.empty() &&
        vm->checked_plan_generation() == ra.checked_plan_generation &&
        vm->plan_id() == ra.checked_plan_id && vm->action_id() == ra.checked_action_id;

    if ((vm->get_state()     == VirtualMachine::ACTIVE &&
         (vm->get_lcm_state() == VirtualMachine::RUNNING ||
          vm->get_lcm_state() == VirtualMachine::UNKNOWN || checked_pending)) ||
        vm->get_state() == VirtualMachine::POWEROFF ||
        vm->get_state() == VirtualMachine::SUSPENDED)
    {
        switch (poff_migrate)
        {
            case 0:
                lcm->trigger_migrate(vid, ra);
                break;
            case 1:
                lcm->trigger_migrate_poweroff(vid, ra);
                break;
            case 2:
                lcm->trigger_migrate_poweroff_hard(vid, ra);
                break;

            default: /* Defaults to <5.8 behavior */
                lcm->trigger_migrate(vid, ra);
                break;
        }
    }
    else
    {
        goto error;
    }

    return 0;

error:
    oss.str("");
    oss << "Could not migrate VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    return -1;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::live_migrate(VirtualMachine * vm,
                                  const RequestAttributes& ra)
{
    ostringstream oss;
    int           vid;

    if ( vm == nullptr )
    {
        return -1;
    }

    if (memory_encryption::requires_protection(*vm))
    {
        vm->log("DiM", Log::ERROR, "Unqualified migration of memory-encrypted VM");
        return -1;
    }

    if (!native_vm_allows_memory_transfer(vm))
    {
        vm->log("DiM", Log::ERROR, "Unqualified memory or accelerator migration denied");
        return -1;
    }

    vid = vm->get_oid();

    oss << "Live-migrating VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    const bool checked_pending =
        vm->get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING &&
        !ra.checked_plan_generation.empty() &&
        vm->checked_plan_generation() == ra.checked_plan_generation &&
        vm->plan_id() == ra.checked_plan_id && vm->action_id() == ra.checked_action_id;

    if (vm->get_state()     == VirtualMachine::ACTIVE &&
        (vm->get_lcm_state() == VirtualMachine::RUNNING || checked_pending))
    {
        lcm->trigger_live_migrate(vid, ra);
    }
    else
    {
        goto error;
    }

    return 0;

error:
    oss.str("");
    oss << "Could not live-migrate VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    return -1;
}

/* ************************************************************************** */
/* ************************************************************************** */

void DispatchManager::free_vm_resources(unique_ptr<VirtualMachine> vm,
                                        bool check_images)
{
    vector<Template *> ds_quotas;

    int vmid;
    int uid;
    int gid;
    string deploy_id;
    int vrid = -1;

    VirtualMachineTemplate quota_tmpl;

    vm->get_quota_template(quota_tmpl, true, vm->is_running_quota());

    vm->release_network_leases();

    vm->release_vmgroup();

    vm->release_disk_images(ds_quotas, check_images);

    vm->set_state(VirtualMachine::DONE);

    vm->set_state(VirtualMachine::LCM_INIT);

    vm->set_exit_time(time(0));

    if (vm->hasHistory())
    {
        bool update_history = false;

        if (vm->get_running_stime() != 0 && vm->get_running_etime() == 0)
        {
            update_history = true;
            vm->set_running_etime(time(0));
        }

        if (vm->get_etime() == 0)
        {
            update_history = true;

            vm->set_etime(time(0));
        }

        if (update_history)
        {
            vmpool->update_history(vm.get());
        }
    }

    vm->release_vnc_port();

    vmpool->update(vm.get());

    vmid = vm->get_oid();
    uid  = vm->get_uid();
    gid  = vm->get_gid();

    if (vm->is_vrouter())
    {
        vrid = vm->get_vrouter_id();
    }

    std::set<int> sa_ids(vm->sched_actions().get_collection());

    vm.reset(); //force unlock of vm mutex

    Quotas::vm_del(uid, gid, &quota_tmpl);

    if ( !ds_quotas.empty() )
    {
        Quotas::ds_del(uid, gid, ds_quotas);
    }

    if (vrid != -1)
    {
        if (auto vr = vrouterpool->get(vrid))
        {
            vr->del_vmid(vmid);

            vrouterpool->update(vr.get());
        }
    }

    auto sapool = Nebula::instance().get_sapool();

    int    rc = 0;
    string error;

    for (const auto& id: sa_ids)
    {
        if (auto sa = sapool->get(id))
        {
            rc += sapool->drop(sa.get(), error);
        }
    }

    if ( rc != 0 )
    {
        ostringstream oss;

        oss << "Some schedules for VM " << vmid << " could not be removed";
        NebulaLog::log("DiM", Log::ERROR, oss);
    }

}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::terminate(int vid, bool hard, const RequestAttributes& ra,
                               string& error_str)
{
    int rc = 0;
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery termination requires original custody settlement";
        return -2;
    }

    if (memory_encryption::requires_protection(*vm) && vm->confidential_action_pending())
    {
        error_str = "Original protected native action requires reconciliation";
        return -2;
    }

    if (native_launch_pending(vm.get()))
    {
        error_str = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return -2;
    }

    oss << "Terminating VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    switch (vm->get_state())
    {
        //Hard has no effect, VM is not RUNNING
        case VirtualMachine::SUSPENDED:
        case VirtualMachine::POWEROFF:
        case VirtualMachine::STOPPED:
        case VirtualMachine::UNDEPLOYED:
            lcm->trigger_shutdown(vid, false, ra);
            break;

        case VirtualMachine::INIT:
        case VirtualMachine::PENDING:
        case VirtualMachine::HOLD:
        case VirtualMachine::CLONING:
        case VirtualMachine::CLONING_FAILURE:
            free_vm_resources(std::move(vm), true);
            break;

        case VirtualMachine::DONE:
            break;

        case VirtualMachine::ACTIVE:
            switch (vm->get_lcm_state())
            {
                case VirtualMachine::RUNNING:
                case VirtualMachine::UNKNOWN:
                    lcm->trigger_shutdown(vid, hard, ra);
                    break;

                case VirtualMachine::BOOT_FAILURE:
                case VirtualMachine::BOOT_MIGRATE_FAILURE:
                case VirtualMachine::PROLOG_MIGRATE_FAILURE:
                case VirtualMachine::PROLOG_FAILURE:
                case VirtualMachine::EPILOG_FAILURE:
                case VirtualMachine::EPILOG_STOP_FAILURE:
                case VirtualMachine::EPILOG_UNDEPLOY_FAILURE:
                case VirtualMachine::PROLOG_MIGRATE_POWEROFF_FAILURE:
                case VirtualMachine::PROLOG_MIGRATE_SUSPEND_FAILURE:
                case VirtualMachine::BOOT_UNDEPLOY_FAILURE:
                case VirtualMachine::BOOT_STOPPED_FAILURE:
                case VirtualMachine::PROLOG_RESUME_FAILURE:
                case VirtualMachine::PROLOG_UNDEPLOY_FAILURE:
                case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
                    if (memory_encryption::requires_protection(*vm))
                    {
                        error_str = "Protected VM failure requires reconciled containment before deletion";
                        return -2;
                    }
                    lcm->trigger_delete(vid, ra);
                    break;

                case VirtualMachine::SHUTDOWN:
                    if (hard && !memory_encryption::requires_protection(*vm))
                    {
                        // Override previous (probably freezed) shutdown action
                        lcm->trigger_shutdown(vid, hard, ra);
                        break;
                    }
                    // else fallthrough to default
                    [[fallthrough]];
                default:
                    oss.str("");
                    oss << "Could not terminate VM " << vid
                        << ", wrong state " << vm->state_str() << ".";

                    NebulaLog::log("DiM", Log::ERROR, oss);
                    error_str = oss.str();

                    rc = -2;
                    break;
            }
            break;
    }

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::undeploy(int vid, bool hard, const RequestAttributes& ra,
                              string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get_ro(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery undeploy requires original custody settlement";
        return -2;
    }

    if (memory_encryption::requires_protection(*vm) && vm->confidential_action_pending())
    {
        error_str = "Original protected native action requires reconciliation";
        return -2;
    }

    oss << "Undeploying VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if ( vm->get_state()       == VirtualMachine::POWEROFF ||
         (vm->get_state()       == VirtualMachine::ACTIVE &&
          (vm->get_lcm_state() == VirtualMachine::RUNNING ||
           vm->get_lcm_state() == VirtualMachine::UNKNOWN)))
    {
        if (hard)
        {
            lcm->trigger_undeploy_hard(vid, ra);
        }
        else
        {
            lcm->trigger_undeploy(vid, ra);
        }
    }
    else if ( hard && !memory_encryption::requires_protection(*vm) &&
              vm->get_state() == VirtualMachine::ACTIVE &&
              vm->get_lcm_state() == VirtualMachine::SHUTDOWN_UNDEPLOY)
    {
        lcm->trigger_undeploy_hard(vid, ra);
    }
    else
    {
        goto error;
    }

    return 0;

error:
    oss.str("");
    oss << "Could not undeploy VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::poweroff(int vid, bool hard, const RequestAttributes& ra,
                              string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get_ro(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    if (memory_encryption::requires_protection(*vm) && vm->confidential_action_pending())
    {
        error_str = "Original protected native action requires reconciliation";
        return -2;
    }

    if (native_launch_pending(vm.get()))
    {
        error_str = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return -2;
    }

    oss << "Powering off VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    auto lcm_state = vm->get_lcm_state();

    if (vm->get_state() == VirtualMachine::ACTIVE &&
        (lcm_state == VirtualMachine::RUNNING ||
         lcm_state == VirtualMachine::UNKNOWN))
    {
        if (hard)
        {
            lcm->trigger_poweroff_hard(vid, ra);
        }
        else
        {
            lcm->trigger_poweroff(vid, ra);
        }
    }
    else if (hard && !memory_encryption::requires_protection(*vm) &&
             vm->get_state() == VirtualMachine::ACTIVE &&
             lcm_state == VirtualMachine::SHUTDOWN_POWEROFF )
    {
        lcm->trigger_poweroff_hard(vid, ra);
    }
    else
    {
        goto error;
    }

    return 0;

error:

    oss.str("");
    oss << "Could not power off VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::hold(int vid, const RequestAttributes& ra,
                          string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    oss << "Holding VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (vm->get_state() == VirtualMachine::PENDING)
    {
        vm->set_state(VirtualMachine::HOLD);

        vmpool->update(vm.get());
    }
    else
    {
        goto error;
    }

    return 0;

error:

    oss.str("");
    oss << "Could not hold VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::release(int vid, const RequestAttributes& ra,
                             string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        return -1;
    }
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery requires its original isolated lifecycle owner";
        return -2;
    }


    if (accelerator_admission::guarded(*vm) &&
        (vm->get_state() != VirtualMachine::HOLD ||
         (accelerator_admission::enrolled(*vm) && vm->hasHistory()) ||
         !accelerator_admission::validate_vm(*vm, false, error_str)))
    {
        error_str = "Release requires original qualified native accelerator allocation";
        return -2;
    }

    oss << "Releasing VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (vm->get_state() == VirtualMachine::HOLD)
    {
        const bool guarded = native_gpu_guarded(vm.get()) && !vm->hasHistory();
        // Recheck original native ownership under the same object lock as
        // the release transition; the earlier API authorization is not a CAS.
        if (guarded && (!native_gpu_release_matches(vm.get()) ||
                        !vmpool->gpu_create_committed(vm.get()) ||
                        vm->get_uid() != ra.uid || vm->get_gid() != ra.gid ||
                        vm->get_lcm_state() != VirtualMachine::LCM_INIT))
        {
            error_str = "Native GPU release does not match original held allocation";
            return -2;
        }

        set<int> cluster_ids;
        int rc = vm->automatic_requirements(cluster_ids, error_str);

        if (rc != 0)
        {
            vmpool->update(vm.get());

            goto error_requirements;
        }

        if (guarded && !native_gpu_release_matches(vm.get()))
        {
            error_str = "Native GPU release configuration changed";
            return -2;
        }

        vm->set_state(VirtualMachine::PENDING);

        if (vmpool->update(vm.get()) != 0 && guarded)
        {
            vm->set_state(VirtualMachine::HOLD);
            error_str = "Native GPU release persistence outcome unknown";
            return -2;
        }

        Nebula::instance().get_sm()->trigger_place();
    }
    else
    {
        goto error_state;
    }

    return 0;

error_requirements:
    oss.str("");
    oss << "Could not release VM " << vid
        << ", error updating requirements. " << error_str;
    NebulaLog::log("DiM", Log::ERROR, oss);

    error_str = oss.str();

    return -2;

error_state:
    oss.str("");
    oss << "Could not release VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::stop(int vid, const RequestAttributes& ra,
                          string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get_ro(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "stop (memory checkpoint)", error_str))
    {
        return -2;
    }

    if (!native_vm_allows_memory_transfer(vm.get()))
    {
        error_str = "Memory checkpoint or accelerator operation is not qualified";
        return -2;
    }

    oss << "Stopping VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (vm->get_state()        == VirtualMachine::SUSPENDED ||
        (vm->get_state()       == VirtualMachine::ACTIVE &&
         vm->get_lcm_state() == VirtualMachine::RUNNING ))
    {
        lcm->trigger_stop(vid, ra);
    }
    else
    {
        goto error;
    }

    return 0;

error:
    oss.str("");
    oss << "Could not stop VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::suspend(int vid, const RequestAttributes& ra,
                             string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get_ro(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "suspend", error_str))
    {
        return -2;
    }

    if (!native_vm_allows_memory_transfer(vm.get()))
    {
        error_str = "Memory checkpoint or accelerator operation is not qualified";
        return -2;
    }

    oss << "Suspending VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (vm->get_state()     == VirtualMachine::ACTIVE &&
        vm->get_lcm_state() == VirtualMachine::RUNNING )
    {
        lcm->trigger_suspend(vid, ra);
    }
    else
    {
        goto error;
    }

    return 0;

error:
    oss.str("");
    oss << "Could not suspend VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::resume(int vid, const RequestAttributes& ra,
                            string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        return -1;
    }
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery requires its original isolated lifecycle owner";
        return -2;
    }


    if (memory_encryption::requires_protection(*vm) && vm->confidential_action_pending())
    {
        error_str = "Original protected native action requires reconciliation";
        return -2;
    }

    const auto profile = memory_encryption::from_vm(*vm);
    if (profile == memory_encryption::Profile::INVALID ||
        (memory_encryption::requires_protection(profile) &&
         (vm->get_state() == VirtualMachine::STOPPED ||
          vm->get_state() == VirtualMachine::SUSPENDED ||
          (vm->get_state() == VirtualMachine::ACTIVE &&
           vm->get_lcm_state() == VirtualMachine::UNKNOWN))))
    {
        error_str = "Unqualified memory-encrypted VM resume/recovery; fresh verified launch required";
        return -2;
    }

    if (accelerator_admission::enrolled(*vm) &&
        (vm->get_state() != VirtualMachine::POWEROFF ||
         vm->get_lcm_state() != VirtualMachine::LCM_INIT ||
         !vm->hasHistory() || !accelerator_admission::validate_vm(*vm, true, error_str)))
    {
        error_str = "Enrolled GPU resume requires qualified original cold assignment";
        return -2;
    }

    if (native_launch_pending(vm.get()))
    {
        error_str = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return -2;
    }

    if (!native_vm_allows_memory_transfer(vm.get()) &&
        (vm->get_state() == VirtualMachine::STOPPED ||
         vm->get_state() == VirtualMachine::SUSPENDED ||
         (vm->get_state() == VirtualMachine::ACTIVE &&
          vm->get_lcm_state() == VirtualMachine::UNKNOWN)))
    {
        error_str = "Memory restore or uncertain accelerator restart is not qualified";
        return -2;
    }

    oss << "Resuming VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (vm->get_state() == VirtualMachine::STOPPED ||
        vm->get_state() == VirtualMachine::UNDEPLOYED )
    {
        set<int> cluster_ids;
        int rc = vm->automatic_requirements(cluster_ids, error_str);

        if (rc != 0)
        {
            vmpool->update(vm.get());

            goto error_requirements;
        }

        vm->set_state(VirtualMachine::PENDING);

        vmpool->update(vm.get());

        Nebula::instance().get_sm()->trigger_place();
    }
    else if (vm->get_state() == VirtualMachine::SUSPENDED)
    {
        lcm->trigger_restore(vid, ra);
    }
    else if ( vm->get_state() == VirtualMachine::POWEROFF ||
              (vm->get_state() == VirtualMachine::ACTIVE &&
               vm->get_lcm_state() == VirtualMachine::UNKNOWN))
    {
        lcm->trigger_restart(vid, ra);
    }
    else
    {
        goto error_state;
    }

    return 0;

error_requirements:
    oss.str("");
    oss << "Could not resume VM " << vid
        << ", error updating requirements. " << error_str;
    NebulaLog::log("DiM", Log::ERROR, oss);

    error_str = oss.str();

    return -2;

error_state:
    oss.str("");
    oss << "Could not resume VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::reboot(int vid, bool hard, const RequestAttributes& ra,
                            string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery reboot requires a new authorized attestation lifecycle";
        return -2;
    }

    if (accelerator_admission::enrolled(*vm))
    {
        error_str = "GPU reset/reboot is not qualified; use the original cold restart path";
        return -2;
    }

    if (native_launch_pending(vm.get()) ||
        (hard && !native_vm_allows_memory_transfer(vm.get())))
    {
        error_str = "Hard reset or unresolved protected launch is not qualified";
        return -2;
    }

    oss << "Rebooting VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (vm->get_state()     == VirtualMachine::ACTIVE &&
        vm->get_lcm_state() == VirtualMachine::RUNNING )
    {
        if (hard)
        {
            vmm->trigger_reset(vid);
        }
        else
        {
            vmm->trigger_reboot(vid);
        }

        vm->set_resched(false); //Rebooting cancels re-scheduling actions

        vmpool->update(vm.get());
    }
    else
    {
        goto error;
    }

    return 0;

error:
    oss.str("");
    oss << "Could not reboot VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::resched(int vid, bool do_resched,
                             const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        return -1;
    }

    if (do_resched &&
        accelerator_admission::restricted_lifecycle(*vm, "reschedule", error_str))
    {
        return -2;
    }

    if (do_resched && !native_vm_allows_memory_transfer(vm.get()))
    {
        error_str = "Rescheduling is not qualified for this encryption or accelerator configuration";
        return -2;
    }

    oss << "Setting rescheduling flag on VM " << vid;
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (vm->get_state()     == VirtualMachine::POWEROFF ||
        (vm->get_state()     == VirtualMachine::ACTIVE &&
         (vm->get_lcm_state() == VirtualMachine::RUNNING ||
          vm->get_lcm_state() == VirtualMachine::UNKNOWN)))
    {
        if (do_resched)
        {
            set<int> cluster_ids;
            int rc = vm->automatic_requirements(cluster_ids, error_str);

            if (rc != 0)
            {
                vmpool->update(vm.get());

                goto error_requirements;
            }
        }

        vm->set_resched(do_resched);

        vmpool->update(vm.get());

        if (do_resched)
        {
            Nebula::instance().get_sm()->trigger_place();
        }
    }
    else
    {
        goto error_state;
    }

    return 0;

error_requirements:
    oss.str("");
    oss << "Could not set rescheduling flag for VM " << vid
        << ", error updating requirements. " << error_str;
    NebulaLog::log("DiM", Log::ERROR, oss);

    error_str = oss.str();

    return -2;

error_state:
    oss.str("");
    oss << "Could not set rescheduling flag for VM " << vid
        << ", wrong state " << vm->state_str() << ".";
    NebulaLog::log("DiM", Log::ERROR, oss);

    oss.str("");
    oss << "This action is not available for state " << vm->state_str();
    error_str = oss.str();

    return -2;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::recover(unique_ptr<VirtualMachine> vm, bool success,
                             const RequestAttributes& ra, string& error_str)
{
    if (vm->driver_request_pending() || vm->cleanup_pending())
    {
        error_str = "Native driver request is still outstanding; operation cannot supersede its reply";
        return -2;
    }


    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery lifecycle reconciliation requires its original recovery owner";
        return -1;
    }
    if (accelerator_admission::restricted_lifecycle(*vm, "manual lifecycle recovery", error_str))
    {
        return -1;
    }

    if (native_launch_pending(vm.get()))
    {
        error_str = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return -2;
    }

    if (native_vm_has_unqualified_memory_recovery(vm.get()))
    {
        error_str = "Unqualified checkpoint or migration requires original native reconciliation";
        return -2;
    }

    int rc = 0;
    int vid = vm->get_oid();

    switch (vm->get_state())
    {
        case VirtualMachine::CLONING_FAILURE:
            if (success)
            {
                lcm->trigger_disk_lock_success(vid);
            }
            else
            {
                lcm->trigger_disk_lock_failure(vid);
            }
            break;

        case VirtualMachine::ACTIVE:
            lcm->recover(vm.get(), success, ra);
            break;

        default:
            rc    = -1;

            ostringstream oss;
            oss << "Could not perform a recover operation on VM " << vm->get_oid()
                << ", wrong state " << vm->state_str() << ".";
            error_str = oss.str();

            break;
    }

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::retry(unique_ptr<VirtualMachine> vm,
                           const RequestAttributes& ra,
                           string& error_str)
{
    if (vm->driver_request_pending() && !native_launch_pending(vm.get()))
    {
        error_str = "Native driver request is still outstanding; operation cannot supersede its reply";
        return -2;
    }


    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery dispatch cannot be retried through ordinary lifecycle";
        return -1;
    }
    if (native_launch_pending(vm.get()))
    {
        const auto mode = native_vm_memory_mode(vm.get());
        const auto state = vm->get_lcm_state();
        if (vm->get_state() != VirtualMachine::ACTIVE || !vm->hasHistory() ||
            (state != VirtualMachine::UNKNOWN && state != VirtualMachine::BOOT &&
             state != VirtualMachine::BOOT_POWEROFF && state != VirtualMachine::BOOT_UNDEPLOY) ||
            !one_drs_driver::launch_observation_allowed(vm.get()) ||
            native_launch_pending_token(vm.get()).empty() ||
            (mode != MemoryEncryptionMode::SEV && mode != MemoryEncryptionMode::SEV_ES) ||
            !vm->confidential_action_matches("DEPLOY") ||
            !native_launch_generation(vm->confidential_launch_generation()) ||
            vm->confidential_action_result("UNKNOWN") ||
            vm->confidential_action_result("NO_EFFECT") ||
            vm->confidential_action_result("SUCCESS"))
        {
            error_str = "Protected launch observation requires its unchanged original pending claim";
            return -2;
        }
        // The original retry owner performs READ only. It cannot recreate,
        // resume, clean up or rewrite an immutable confidential outcome.
        lcm->retry(vm.get());
        return 0;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "retry of unqualified lifecycle operation", error_str))
    {
        return -1;
    }



    if (native_vm_has_unqualified_memory_recovery(vm.get()))
    {
        error_str = "Unqualified checkpoint or migration requires original native reconciliation";
        return -2;
    }

    int rc = 0;

    switch (vm->get_state())
    {
        case VirtualMachine::ACTIVE:
            lcm->retry(vm.get());
            break;

        default:
            rc    = -1;

            ostringstream oss;
            oss << "Could not perform a retry on VM " << vm->get_oid()
                << ", wrong state " << vm->state_str() << ".";
            error_str = oss.str();

            break;
    }

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::delete_vm(unique_ptr<VirtualMachine> vm,
                               const RequestAttributes& ra,
                               string& error)
{
    if (vm->driver_request_pending() || vm->cleanup_pending())
    {
        error = "Native driver request is still outstanding; operation cannot supersede its reply";
        return -2;
    }


    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error = "Protected recovery deletion requires original custody settlement";
        return -2;
    }

    if (native_launch_pending(vm.get()))
    {
        error = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return -2;
    }

    ostringstream oss;

    HostShareCapacity sr;

    int vid = vm->get_oid();

    oss << "Deleting VM " << vm->get_oid();
    NebulaLog::log("DiM", Log::DEBUG, oss);

    if (memory_encryption::requires_protection(*vm))
    {
        if (vm->get_state() == VirtualMachine::ACTIVE ||
            vm->get_state() == VirtualMachine::SUSPENDED)
        {
            error = "Protected VM requires verified shutdown/termination before capacity release";
            return -2;
        }
        if (vm->get_state() == VirtualMachine::POWEROFF)
        {
            // The ordinary force-delete path releases capacity immediately.
            // Use original termination instead; it rechecks domain absence.
            lcm->trigger_shutdown(vid, false, ra);
            return 0;
        }
    }

    switch (vm->get_state())
    {
        case VirtualMachine::SUSPENDED:
        case VirtualMachine::POWEROFF:
            vm->get_capacity(sr);

            hpool->del_capacity(vm->get_hid(), sr);

            tm->trigger_epilog_delete(vm.get());

            free_vm_resources(std::move(vm), true);
            break;

        case VirtualMachine::STOPPED:
        case VirtualMachine::UNDEPLOYED:
            tm->trigger_epilog_delete(vm.get());

            free_vm_resources(std::move(vm), true);
            break;

        case VirtualMachine::INIT:
        case VirtualMachine::PENDING:
        case VirtualMachine::HOLD:
        case VirtualMachine::CLONING:
        case VirtualMachine::CLONING_FAILURE:
            free_vm_resources(std::move(vm), true);
            break;

        case VirtualMachine::ACTIVE:
            lcm->trigger_delete(vid, ra);
            break;

        case VirtualMachine::DONE:
            break;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::confidential_delete_held(unique_ptr<VirtualMachine> vm,
        const string& binding, const string& settlement, const string& issued,
        const string& expires, const string& signature, string& error)
{
    // Only an allocation that has never executed is eligible. A running,
    // previously booted, or uncertain VM needs the full stop/fence protocol.
    string original;
    using memory_encryption::Profile;
    const auto profile = memory_encryption::from_vm(*vm);
    const accelerator_admission::NativeTemplateView<VirtualMachine> native{*vm};
    if (!vm->has_confidential_recovery_marker() ||
        (profile != Profile::SEV && profile != Profile::SEV_ES) ||
        vm->get_state() != VirtualMachine::HOLD ||
        vm->get_lcm_state() != VirtualMachine::LCM_INIT || vm->hasHistory() ||
        vm->get_lock_state() != PoolObjectSQL::ST_NONE ||
        vm->confidential_action_pending() || vm->confidential_action_sequence() != 0 ||
        !vm->get_deploy_id().empty() ||
        !vm->confidential_recovery_start_binding(original) || original != binding)
    {
        error = "Protected allocation not eligible for held-only destruction";
        return -2;
    }
    for (const auto* field : {"NIC", "NIC_ALIAS", "CONTEXT", "RAW", "TPM", "PCI",
                              "GRAPHICS", "IMPORTED", "VMGROUP", "VROUTER", "FILESYSTEM"})
    {
        if (accelerator_admission::present(native, field))
        {
            error = "Unexpected device in original held allocation";
            return -2;
        }
    }
    if (!confidential_destruction::verify(vm->get_oid(), binding, settlement, issued, expires, signature))
    {
        error = "Independent destruction settlement not verified";
        return -2;
    }

    // Use the original native ownership/quota/image-release implementation.
    // Success acknowledges dispatch only; the recovery owner must re-read
    // native DONE and independent resource absence before releasing custody.
    free_vm_resources(std::move(vm), true);
    return 0;
}

int DispatchManager::delete_vm(int vid, const RequestAttributes& ra,
                               std::string& error_str)
{
    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        error_str = "Virtual machine does not exist";
        return -1;
    }

    return delete_vm(std::move(vm), ra, error_str);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::delete_recreate(unique_ptr<VirtualMachine> vm,
                                     const RequestAttributes& ra, string& error)
{
    if (vm->driver_request_pending() || vm->cleanup_pending())
    {
        error = "Native driver request is still outstanding; operation cannot supersede its reply";
        return -2;
    }


    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error = "Protected recovery recreation requires its original recovery owner";
        return -1;
    }
    if (accelerator_admission::restricted_lifecycle(*vm, "delete/recreate", error))
    {
        return -1;
    }

    if (native_launch_pending(vm.get()))
    {
        error = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return -2;
    }

    int rc = 0;

    Template vm_quotas_snp;

    VirtualMachineTemplate quota_tmpl;

    vector<Template *> ds_quotas_snp;

    int vm_uid, vm_gid;

    switch (vm->get_state())
    {
        case VirtualMachine::INIT:
        case VirtualMachine::PENDING:
        case VirtualMachine::CLONING:
        case VirtualMachine::CLONING_FAILURE:
            break;

        case VirtualMachine::STOPPED:
            vm->release_vnc_port();

            [[fallthrough]];

        case VirtualMachine::UNDEPLOYED:
            vm_uid = vm->get_uid();
            vm_gid = vm->get_gid();

            vm->get_quota_template(quota_tmpl, false, true);

            if (!Quotas::vm_check(vm_uid, vm_gid, &quota_tmpl, error))
            {
                return -1;
            }

            vm->delete_non_persistent_disk_snapshots(vm_quotas_snp,
                                                     ds_quotas_snp);

            [[fallthrough]];

        case VirtualMachine::HOLD:
            if (vm->hasHistory())
            {
                vm->set_action(VMActions::DELETE_RECREATE_ACTION, ra.uid, ra.gid,
                               ra.req_id);
                vmpool->update_history(vm.get());
            }

            // Automatic requirements are not recalculated on purpose

            vm->set_state(VirtualMachine::LCM_INIT);
            vm->set_state(VirtualMachine::PENDING);

            vmpool->update(vm.get());

            Nebula::instance().get_sm()->trigger_place();
            break;

        case VirtualMachine::POWEROFF:
        case VirtualMachine::SUSPENDED:
        case VirtualMachine::ACTIVE: //Cleanup VM resources before PENDING
            lcm->trigger_delete_recreate(vm->get_oid(), ra);
            break;

        case VirtualMachine::DONE:
            error = "Cannot delete-recreate a VM already in DONE state";
            NebulaLog::log("DiM", Log::ERROR, error);
            rc = -1;
            break;
    }

    vm.reset(); //force unlock of vm mutex

    if ( !ds_quotas_snp.empty() )
    {
        Quotas::ds_del_recreate(vm_uid, vm_gid, ds_quotas_snp);
    }

    if ( !vm_quotas_snp.empty() )
    {
        Quotas::vm_del(vm_uid, vm_gid, &vm_quotas_snp);
    }

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::delete_vm_db(unique_ptr<VirtualMachine> vm,
                                  const RequestAttributes& ra, string& error_str)
{
    if (vm->driver_request_pending() || vm->cleanup_pending())
    {
        error_str = "Native driver request is still outstanding; operation cannot supersede its reply";
        return -2;
    }


    // Recovery ownership survives all ordinary native lifecycle paths.
    // An admitted restore reservation is not destruction or reboot authority.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery database-only deletion is forbidden";
        return -1;
    }
    if (accelerator_admission::restricted_lifecycle(*vm, "database-only deletion", error_str))
    {
        return -1;
    }

    if (native_launch_pending(vm.get()))
    {
        error_str = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return -2;
    }

    HostShareCapacity sr;

    ostringstream oss;
    oss << "Deleting VM from DB " << vm->get_oid();

    NebulaLog::log("DiM", Log::DEBUG, oss);

    switch (vm->get_state())
    {
        case VirtualMachine::SUSPENDED:
        case VirtualMachine::POWEROFF:
        case VirtualMachine::ACTIVE:
            vm->get_capacity(sr);

            hpool->del_capacity(vm->get_hid(), sr);

            [[fallthrough]];

        case VirtualMachine::STOPPED:
        case VirtualMachine::UNDEPLOYED:
        case VirtualMachine::INIT:
        case VirtualMachine::PENDING:
        case VirtualMachine::HOLD:
        case VirtualMachine::CLONING:
        case VirtualMachine::CLONING_FAILURE:
            free_vm_resources(std::move(vm), false);
            break;

        case VirtualMachine::DONE:
            break;
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::close_cp_history(VirtualMachinePool *vmpool,
                                       VirtualMachine *vm,
                                       VMActions::Action action,
                                       const RequestAttributes& ra)
{
    time_t the_time = time(0);
    bool set_retime = false;

    if (vm->get_running_etime() == 0)
    {
        vm->set_running_etime(the_time);
    }
    else
    {
        set_retime = true;
    }

    vm->set_etime(the_time);

    VMActions::Action current = vm->get_action();

    vm->set_action(action, ra.uid, ra.gid, ra.req_id);

    if (vmpool->update_history(vm) != 0) return -1;

    vm->cp_history();

    vm->set_internal_action(current);

    vm->set_stime(the_time);

    vm->set_running_stime(the_time);

    if (set_retime) //Keep VM not running
    {
        vm->set_running_etime(the_time);
    }

    return vmpool->insert_history(vm);
}

/* -------------------------------------------------------------------------- */

int DispatchManager::attach(int vid, VirtualMachineTemplate * tmpl,
                            const RequestAttributes& ra, string & err)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not attach a new disk to VM " << vid
            << ", VM does not exist";
        err = oss.str();

        NebulaLog::log("DiM", Log::ERROR, err);

        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "attach disk", err))
    {
        return -1;
    }

    if ( vm->get_state()     == VirtualMachine::ACTIVE &&
         vm->get_lcm_state() == VirtualMachine::RUNNING )
    {
        vm->set_state(VirtualMachine::HOTPLUG);
    }
    else if ( vm->get_state() == VirtualMachine::POWEROFF )
    {
        vm->set_state(VirtualMachine::ACTIVE);
        vm->set_state(VirtualMachine::HOTPLUG_PROLOG_POWEROFF);
    }
    else
    {
        oss << "Could not attach a new disk to VM " << vid << ", wrong state "
            << vm->state_str() << ".";
        err = oss.str();

        NebulaLog::log("DiM", Log::ERROR, err);

        return -1;
    }

    vm->set_resched(false);

    if ( vm->set_up_attach_disk(tmpl, err) != 0 )
    {
        if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
        {
            vm->set_state(VirtualMachine::RUNNING);
        }
        else
        {
            vm->set_state(VirtualMachine::LCM_INIT);
            vm->set_state(VirtualMachine::POWEROFF);
        }

        vmpool->update(vm.get());

        NebulaLog::log("DiM", Log::ERROR, err);
        return -1;
    }

    close_cp_history(vmpool, vm.get(), VMActions::DISK_ATTACH_ACTION, ra);

    if ( vm->get_lcm_state() == VirtualMachine::HOTPLUG )
    {
        vmm->trigger_attach(vid);
    }
    else
    {
        tm->trigger_prolog_attach(vm.get());
    }

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::detach(int vid, int disk_id, const RequestAttributes& ra,
                            string&  error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "VirtualMachine " << vid << " no longer exists";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "detach disk", error_str))
    {
        return -1;
    }

    if (( vm->get_state()     != VirtualMachine::ACTIVE ||
          vm->get_lcm_state() != VirtualMachine::RUNNING ) &&
        vm->get_state()       != VirtualMachine::POWEROFF)
    {
        oss << "Could not detach disk from VM " << vid << ", wrong state "
            << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if ( vm->set_attach_disk(disk_id, error_str) == -1 )
    {
        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    vm->set_resched(false);

    vm->set_vm_info();

    close_cp_history(vmpool, vm.get(), VMActions::DISK_DETACH_ACTION, ra);

    if ( vm->get_state() == VirtualMachine::ACTIVE &&
         vm->get_lcm_state() == VirtualMachine::RUNNING )
    {
        vm->set_state(VirtualMachine::HOTPLUG);

        vmm->trigger_detach(vid);
    }
    else
    {
        vm->set_state(VirtualMachine::ACTIVE);
        vm->set_state(VirtualMachine::HOTPLUG_EPILOG_POWEROFF);

        tm->trigger_epilog_detach(vm.get());
    }

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::snapshot_create(int vid, string& name, int& snap_id,
                                     const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not create a new snapshot for VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "memory snapshot create", error_str))
    {
        return -1;
    }

    if (!native_vm_allows_memory_transfer(vm.get()))
    {
        error_str = "Full VM snapshot is not qualified for this encryption or accelerator configuration";
        return -1;
    }

    if ( vm->get_state()     != VirtualMachine::ACTIVE ||
         vm->get_lcm_state() != VirtualMachine::RUNNING )
    {
        oss << "Could not create a new snapshot for VM " << vid
            << ", wrong state " << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    vm->set_state(VirtualMachine::HOTPLUG_SNAPSHOT);

    vm->set_resched(false);

    vm->new_snapshot(name, snap_id);

    vmpool->update(vm.get());

    vmm->trigger_snapshot_create(vid);

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::snapshot_revert(int vid, int snap_id,
                                     const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    int rc;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not revert VM " << vid << " to snapshot " << snap_id
            << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "memory snapshot revert", error_str))
    {
        return -1;
    }

    if (!native_vm_allows_memory_transfer(vm.get()))
    {
        error_str = "Full VM snapshot is not qualified for this encryption or accelerator configuration";
        return -1;
    }

    if ( vm->get_state()     != VirtualMachine::ACTIVE ||
         vm->get_lcm_state() != VirtualMachine::RUNNING )
    {
        oss << "Could not revert VM " << vid << " to snapshot " << snap_id
            << ", wrong state " << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    rc = vm->set_revert_snapshot(snap_id);

    if ( rc == -1 )
    {
        oss << "Could not revert VM " << vid << " to snapshot " << snap_id
            << ", it does not exist.";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    vm->set_state(VirtualMachine::HOTPLUG_SNAPSHOT);

    vm->set_resched(false);

    vmpool->update(vm.get());

    vmm->trigger_snapshot_revert(vid);

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::snapshot_delete(int vid, int snap_id,
                                     const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    int rc;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not delete snapshot " << snap_id << " for VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "memory snapshot delete", error_str))
    {
        return -1;
    }

    bool is_keep_snapshots = false;

    if ( vm->hasHistory() )
    {
        is_keep_snapshots = vmm->is_keep_snapshots(vm->get_vmm_mad());
    }

    if ( (vm->get_state() != VirtualMachine::ACTIVE ||
          vm->get_lcm_state() != VirtualMachine::RUNNING) &&
         (!is_keep_snapshots ||
          vm->get_state() != VirtualMachine::POWEROFF) )
    {
        oss << "Could not delete snapshot " << snap_id << " for VM " << vid
            << ", wrong state " << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    rc = vm->set_delete_snapshot(snap_id);

    if ( rc == -1 )
    {
        oss << "Could not delete snapshot " << snap_id << " for VM " << vid
            << ", it does not exist.";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    vm->set_state(VirtualMachine::HOTPLUG_SNAPSHOT);

    vm->set_resched(false);

    vmpool->update(vm.get());

    vmm->trigger_snapshot_delete(vid);

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::attach_nic(int vid, VirtualMachineTemplate* tmpl,
                                const RequestAttributes& ra, string& error_str,
                                const confidential_network::AttachGrant* grant)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not add a new NIC to VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    // Ordinary network mutations must not bypass the original protected
    // recovery owner, even when initiated through an administrator RPC.
    if (vm->has_confidential_recovery_marker())
    {
        if (!grant || ra.uid!=0 || !confidential_network::initial(*vm,*grant))
        {
            error_str="Protected recovery NIC mutation requires its original network authority";
            return -1;
        }
        // Retain the original deployment history and boot attestation
        // identity. Claim sequence 2 under the VM lock before native IPAM.
        if (!vm->begin_confidential_action("ATTACH_NIC"))
            return -1;
        vm->set_state(VirtualMachine::HOTPLUG_NIC);
        vm->set_resched(false);
        if (vm->confidential_launch_generation().empty() || vmpool->update(vm.get())!=0)
        {
            error_str="Protected NIC intent persistence unresolved";
            return -3;
        }
        if (vm->set_up_attach_nic(tmpl,error_str)!=0 || !confidential_network::assigned(*vm,*grant))
        {
            vm->acknowledge_confidential_action("UNKNOWN");
            vmpool->update(vm.get());
            error_str="Protected NIC allocation requires original reconciliation";
            return -3;
        }
        vm->set_vm_info();
        if (vmpool->update_history(vm.get())!=0 || vmpool->update(vm.get())!=0)
        {
            error_str="Protected NIC allocation persistence unresolved";
            return -3;
        }
        vmm->trigger_attach_nic(vid,grant);
        return 0;
    }
    if (grant)
        return -1;

    if (accelerator_admission::restricted_lifecycle(*vm, "attach NIC", error_str))
    {
        return -1;
    }

    VirtualMachine::VmState  state     = vm->get_state();
    VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

    bool is_running = state == VirtualMachine::ACTIVE &&
                      lcm_state == VirtualMachine::RUNNING;

    bool is_poweroff = state == VirtualMachine::POWEROFF &&
                       lcm_state == VirtualMachine::LCM_INIT;

    if (!is_running && !is_poweroff)
    {
        oss << "Could not add a new NIC to VM " << vid << ", wrong state "
            << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    bool cold_attach = false;

    if ( vm->hasHistory() )
    {
        cold_attach = vmm->is_cold_nic_attach(vm->get_vmm_mad());
    }

    if (is_running)
    {
        vm->set_state(VirtualMachine::ACTIVE);
        vm->set_state(VirtualMachine::HOTPLUG_NIC);
    }
    else if (cold_attach && is_poweroff)
    {
        vm->set_state(VirtualMachine::ACTIVE);
        vm->set_state(VirtualMachine::HOTPLUG_NIC_POWEROFF);
    }
    //else POWEROFF && !cold_attach

    vm->set_resched(false);

    if ( vm->set_up_attach_nic(tmpl, error_str) != 0 )
    {
        if (vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC)
        {
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::RUNNING);
        }
        else if (vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC_POWEROFF)
        {
            vm->set_state(VirtualMachine::POWEROFF);
            vm->set_state(VirtualMachine::LCM_INIT);
        }
        //else POWEROFF / LCM_INIT

        vmpool->update(vm.get());

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    VMActions::Action action;

    if ( tmpl->get("NIC") != 0 )
    {
        action = VMActions::NIC_ATTACH_ACTION;
    }
    else
    {
        action = VMActions::ALIAS_ATTACH_ACTION;
    }

    vm->set_vm_info();

    close_cp_history(vmpool, vm.get(), action, ra);

    if (vm->get_state() == VirtualMachine::ACTIVE)
    {
        vmm->trigger_attach_nic(vid);
    }
    else
    {
        vm->log("DiM", Log::INFO, "VM NIC Successfully attached.");

        vm->clear_attach_nic();

        time_t the_time = time(0);

        vm->set_running_etime(the_time);

        vmpool->update_history(vm.get());
    }

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::detach_nic(int vid, int nic_id, const RequestAttributes& ra,
                                string&  error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "VirtualMachine " << vid << " no longer exists";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);
        return -1;
    }

    // Ordinary network mutations must not bypass the original protected
    // recovery owner, even when initiated through an administrator RPC.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery NIC mutation requires its original network authority";
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "detach NIC", error_str))
    {
        return -1;
    }

    VirtualMachine::VmState  state     = vm->get_state();
    VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

    bool is_running = state == VirtualMachine::ACTIVE &&
                      lcm_state == VirtualMachine::RUNNING;

    bool is_poweroff = state == VirtualMachine::POWEROFF &&
                       lcm_state == VirtualMachine::LCM_INIT;

    if (!is_running && !is_poweroff)
    {
        oss << "Could not detach NIC from VM " << vid << ", wrong state "
            << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if ( vm->set_detach_nic(nic_id) == -1 )
    {
        oss << "Could not detach NIC with NIC_ID " << nic_id
            << ", it does not exist.";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    VMActions::Action action;

    if ( !vm->get_nic(nic_id)->is_alias() )
    {
        action = VMActions::NIC_DETACH_ACTION;
    }
    else
    {
        action = VMActions::ALIAS_DETACH_ACTION;
    }

    vm->set_vm_info();

    close_cp_history(vmpool, vm.get(), action, ra);

    bool cold_attach = false;

    if ( vm->hasHistory() )
    {
        cold_attach = vmm->is_cold_nic_attach(vm->get_vmm_mad());
    }

    if (is_running || (cold_attach && is_poweroff))
    {
        vm->set_state(VirtualMachine::ACTIVE);

        if ( is_running )
        {
            vm->set_state(VirtualMachine::HOTPLUG_NIC);
        }
        else
        {
            vm->set_state(VirtualMachine::HOTPLUG_NIC_POWEROFF);
        }

        vm->set_resched(false);

        vmpool->update(vm.get());

        vmm->trigger_detach_nic(vid);
    }
    else
    {
        vm->log("DiM", Log::INFO, "VM NIC Successfully detached.");

        vmpool->delete_attach_nic(std::move(vm));
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::update_nic(int vid, int nic_id, VirtualMachineTemplate* tmpl,
                                bool append, const RequestAttributes& ra, std::string& error_str)
{
    ostringstream oss;
    oss << "Error updating NIC (" << nic_id << ") for VM " << vid << ": ";

    auto vm = vmpool->get(vid);

    if ( !vm )
    {
        oss << "VM does not exist";
        error_str = oss.str();

        NebulaLog::error("DiM", error_str);

        return -1;
    }

    // Ordinary network mutations must not bypass the original protected
    // recovery owner, even when initiated through an administrator RPC.
    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery NIC mutation requires its original network authority";
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "update NIC", error_str))
    {
        return -1;
    }

    VirtualMachineNic *nic = vm->get_nic(nic_id);

    if ( !nic )
    {
        oss << "NIC does not exist";
        error_str = oss.str();

        NebulaLog::error("DiM", error_str);

        return -1;
    }

    VirtualMachine::VmState  state     = vm->get_state();
    VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

    bool is_update = false;

    if (state == VirtualMachine::ACTIVE)
    {
        if (lcm_state == VirtualMachine::RUNNING)
        {
            is_update = true;
        }
        else
        {
            oss << "Wrong state " << vm->state_str();
            error_str = oss.str();

            NebulaLog::error("DiM", error_str);

            return -1;
        }
    }

    // Get new nic from the template
    auto nic_va = tmpl->get("NIC");

    if (!nic_va)
    {
        oss << "Wrong NIC definition, attribute is missing";
        error_str = oss.str();

        return -1;
    }

    VectorAttribute* va;

    if (append)
    {
        va = nic->vector_attribute()->clone();

        va->merge(nic_va, true);
    }
    else
    {
        va = nic_va;
    }

    VirtualMachineNic new_nic(va, nic_id);

    auto rc = vm->nic_update(nic_id, &new_nic, is_update);

    if (is_update && rc > 0)
    {
        int net_id = -1;

        vm->set_state(VirtualMachine::HOTPLUG_NIC);

        vm->set_vm_info();

        close_cp_history(vmpool, vm.get(), VMActions::NIC_UPDATE_ACTION, ra);

        nic->vector_value("NETWORK_ID", net_id);

        vmm->updatenic(vm.get(), net_id);
    }

    if (append)
    {
        delete va;
    }

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::recover_nic(int vid, int nic_id, int network_id,
                                 string& error_str)
{
    ostringstream oss;
    oss << "Error recovering NIC (" << nic_id << ") for VM " << vid << ": ";

    // Do not touch virtual-network bookkeeping for an isolated or
    // recovery-owned VM. Release the VM read lock before taking the
    // network lock to preserve the existing pool lock order.
    {
        auto vm = vmpool->get_ro(vid);
        if (!vm)
        {
            error_str = "VM does not exist";
            return -1;
        }

        if (vm->has_confidential_recovery_marker())
        {
            error_str = "Protected recovery NIC reconciliation requires original network authority";
            return -1;
        }
    }

    if (auto vn = vnpool->get(network_id))
    {
        vn->clear_update_vm(vid);
        vn->add_updating(vid);

        vnpool->update(vn.get());
    }

    auto vm = vmpool->get_ro(vid);

    if (!vm)
    {
        oss << "VM does not exist";
        error_str = oss.str();

        NebulaLog::error("DiM", error_str);

        return -1;
    }

    if (vm->has_confidential_recovery_marker())
    {
        error_str = "Protected recovery NIC reconciliation requires original network authority";
        return -1;
    }

    VirtualMachineNic *nic = vm->get_nic(nic_id);

    if ( !nic )
    {
        oss << "NIC does not exist";
        error_str = oss.str();

        NebulaLog::error("DiM", error_str);

        return -1;
    }

    VirtualMachine::VmState  state     = vm->get_state();
    VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

    if (state == VirtualMachine::ACTIVE &&
        (lcm_state == VirtualMachine::BOOT ||
         lcm_state == VirtualMachine::BOOT_MIGRATE ||
         lcm_state == VirtualMachine::BOOT_SUSPENDED ||
         lcm_state == VirtualMachine::BOOT_STOPPED ||
         lcm_state == VirtualMachine::BOOT_UNDEPLOY ||
         lcm_state == VirtualMachine::BOOT_POWEROFF ||
         lcm_state == VirtualMachine::BOOT_UNKNOWN ||
         lcm_state == VirtualMachine::BOOT_FAILURE ||
         lcm_state == VirtualMachine::BOOT_MIGRATE_FAILURE ||
         lcm_state == VirtualMachine::BOOT_UNDEPLOY_FAILURE ||
         lcm_state == VirtualMachine::BOOT_STOPPED_FAILURE ||
         lcm_state == VirtualMachine::MIGRATE ||
         lcm_state == VirtualMachine::HOTPLUG_NIC ||
         lcm_state == VirtualMachine::HOTPLUG_NIC_POWEROFF ||
         lcm_state == VirtualMachine::UNKNOWN ))
    {
        oss << "VM in wrong state " << vm->state_str();
        error_str = oss.str();

        NebulaLog::error("DiM", error_str);

        return -1;
    }
    else if (state == VirtualMachine::ACTIVE &&
             (lcm_state == VirtualMachine::RUNNING ||
              lcm_state == VirtualMachine::HOTPLUG ||
              lcm_state == VirtualMachine::HOTPLUG_SNAPSHOT ||
              lcm_state == VirtualMachine::HOTPLUG_SAVEAS ||
              lcm_state == VirtualMachine::HOTPLUG_RESIZE ||
              lcm_state == VirtualMachine::DISK_SNAPSHOT ||
              lcm_state == VirtualMachine::DISK_SNAPSHOT_DELETE ||
              lcm_state == VirtualMachine::DISK_RESIZE))
    {
        vmm->updatenic(vm.get(), network_id);
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::disk_snapshot_create(int vid, int did, const string& name,
                                          int& snap_id, const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not create a new disk snapshot for VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "disk snapshot create", error_str))
    {
        return -1;
    }

    VirtualMachine::VmState  state  = vm->get_state();
    VirtualMachine::LcmState lstate = vm->get_lcm_state();

    if ((state !=VirtualMachine::POWEROFF || lstate !=VirtualMachine::LCM_INIT)&&
        (state !=VirtualMachine::SUSPENDED|| lstate !=VirtualMachine::LCM_INIT)&&
        (state !=VirtualMachine::ACTIVE   || lstate !=VirtualMachine::RUNNING))
    {
        oss << "Could not create a new snapshot for VM " << vid
            << ", wrong state " << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    // Set the VM info in the history before the snapshot is added to VM
    vm->set_vm_info();

    snap_id = vm->new_disk_snapshot(did, name, error_str);

    if (snap_id == -1)
    {
        return -1;
    }

    switch (state)
    {
        case VirtualMachine::POWEROFF:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_SNAPSHOT_POWEROFF);

            tm->trigger_snapshot_create(vid);
            break;

        case VirtualMachine::SUSPENDED:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_SNAPSHOT_SUSPENDED);

            tm->trigger_snapshot_create(vid);
            break;

        case VirtualMachine::ACTIVE:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_SNAPSHOT);

            vmm->trigger_disk_snapshot_create(vid);
            break;

        default: break;
    }

    close_cp_history(vmpool, vm.get(), VMActions::DISK_SNAPSHOT_CREATE_ACTION, ra);

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::disk_snapshot_revert(int vid, int did, int snap_id,
                                          const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not revert to disk snapshot for VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "disk snapshot revert", error_str))
    {
        return -1;
    }

    VirtualMachine::VmState  state  = vm->get_state();
    VirtualMachine::LcmState lstate = vm->get_lcm_state();

    if (state != VirtualMachine::POWEROFF || lstate != VirtualMachine::LCM_INIT)
    {
        oss << "Could not revert to disk snapshot for VM " << vid
            << ", wrong state " << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    const Snapshots * snaps = vm->get_disk_snapshots(did, error_str);

    if (snaps == nullptr)
    {
        return -1;
    }

    if (vm->set_snapshot_disk(did, snap_id) == -1)
    {
        oss << "Disk id (" << did << ") or snapshot id ("
            << snap_id << ") is not valid.";

        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);
        return -1;
    }

    vm->set_vm_info();

    close_cp_history(vmpool, vm.get(), VMActions::DISK_SNAPSHOT_REVERT_ACTION, ra);

    vm->set_state(VirtualMachine::ACTIVE);
    vm->set_state(VirtualMachine::DISK_SNAPSHOT_REVERT_POWEROFF);

    vmpool->update(vm.get());

    tm->trigger_snapshot_revert(vid);

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::disk_snapshot_delete(int vid, int did, int snap_id,
                                          const RequestAttributes& ra, string& error_str)
{

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        ostringstream oss;

        oss << "Could not delete disk snapshot from VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "disk snapshot delete", error_str))
    {
        return -1;
    }

    VirtualMachine::VmState  state  = vm->get_state();
    VirtualMachine::LcmState lstate = vm->get_lcm_state();

    if ((state !=VirtualMachine::POWEROFF || lstate !=VirtualMachine::LCM_INIT)&&
        (state !=VirtualMachine::SUSPENDED|| lstate !=VirtualMachine::LCM_INIT)&&
        (state !=VirtualMachine::ACTIVE   || lstate !=VirtualMachine::RUNNING))
    {
        ostringstream oss;

        oss << "Could not delete disk snapshot from VM " << vid
            << ", wrong state " << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    const Snapshots * snaps = vm->get_disk_snapshots(did, error_str);

    if (snaps == nullptr)
    {
        return -1;
    }

    const VirtualMachineDisk * disk = vm->get_disk(did);

    if (disk == nullptr)
    {
        return -1;
    }

    if (!snaps->test_delete(snap_id, disk->is_persistent(), error_str))
    {
        return -1;
    }

    if (vm->set_snapshot_disk(did, snap_id) == -1)
    {
        return -1;
    }

    // Set the VM info in the history before the snapshot is removed from the VM
    vm->set_vm_info();

    switch (state)
    {
        case VirtualMachine::POWEROFF:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_SNAPSHOT_DELETE_POWEROFF);
            break;

        case VirtualMachine::SUSPENDED:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_SNAPSHOT_DELETE_SUSPENDED);
            break;

        case VirtualMachine::ACTIVE:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_SNAPSHOT_DELETE);
            break;

        default: break;
    }

    close_cp_history(vmpool, vm.get(), VMActions::DISK_SNAPSHOT_DELETE_ACTION, ra);

    tm->trigger_snapshot_delete(vid);

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::disk_resize(int vid, int did, long long new_size,
                                 const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not resize disk for VM " << vid << ", VM does not exist";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "disk resize", error_str))
    {
        return -1;
    }

    VirtualMachine::VmState  state  = vm->get_state();
    VirtualMachine::LcmState lstate = vm->get_lcm_state();

    if ((state!=VirtualMachine::POWEROFF  || lstate!=VirtualMachine::LCM_INIT)&&
        (state!=VirtualMachine::UNDEPLOYED|| lstate!=VirtualMachine::LCM_INIT)&&
        (state!=VirtualMachine::ACTIVE    || lstate!=VirtualMachine::RUNNING))
    {
        oss << "Could not resize disk for VM " << vid << ", wrong state "
            << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    // Set the VM info in the history before the disk is resized
    vm->set_vm_info();

    int rc = vm->set_up_resize_disk(did, new_size, error_str);

    if (rc == -1)
    {
        return -1;
    }

    switch (state)
    {
        case VirtualMachine::POWEROFF:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_RESIZE_POWEROFF);

            tm->trigger_resize(vid);
            break;

        case VirtualMachine::UNDEPLOYED:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_RESIZE_UNDEPLOYED);

            tm->trigger_resize(vid);
            break;

        case VirtualMachine::ACTIVE:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::DISK_RESIZE);

            vmm->trigger_disk_resize(vid);
            break;

        default: break;
    }

    if (state != VirtualMachine::UNDEPLOYED)
    {
        close_cp_history(vmpool, vm.get(), VMActions::DISK_RESIZE_ACTION, ra);
    }

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::live_updateconf(std::unique_ptr<VirtualMachine> vm,
                                     const RequestAttributes& ra, string& error_str)
{
    if (accelerator_admission::restricted_lifecycle(*vm, "live configuration replacement", error_str))
    {
        return -1;
    }

    ostringstream oss;

    VirtualMachine::VmState  state  = vm->get_state();
    VirtualMachine::LcmState lstate = vm->get_lcm_state();

    // Allowed only for state ACTIVE and RUNNING
    if (state != VirtualMachine::ACTIVE || lstate != VirtualMachine::RUNNING)
    {
        oss << "Could not perform live updateconf for " << vm->get_oid()
            << ", wrong state " << vm->state_str() << ".";
        error_str = oss.str();

        NebulaLog::log("DiM", Log::ERROR, error_str);

        return -1;
    }

    // Set VM state
    vm->set_state(VirtualMachine::HOTPLUG);
    vm->set_resched(false);

    // Trigger UPDATE CONF action
    vmm->trigger_update_conf(vm->get_oid());

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::attach_sg(int vid, int nicid, int sgid,
                               const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    bool is_update = false;

    // -------------------------------------------------------------------------
    // Check action consistency:
    // - Object exists VM, NIC and SG
    // - State is compatible with operation
    // -------------------------------------------------------------------------
    if ( sgpool->exist(sgid) < 0 )
    {
        oss << "Could not attach SG " << sgid << " to VM, SG does not exist";
        error_str = oss.str();

        return -1;
    }

    if ( auto vm = vmpool->get(vid) )
    {
        // Recovery-owned network policy cannot be changed by ordinary
        // VM security-group actions, including administrative actions.
        if (vm->has_confidential_recovery_marker())
        {
            error_str = "Protected recovery security-group attachment requires original network authority";
            return -1;
        }

        VirtualMachine::LcmState lstate = vm->get_lcm_state();

        switch (lstate)
        {
            //Cannnot update VM, SG rules being updated/created
            case VirtualMachine::BOOT:
            case VirtualMachine::BOOT_MIGRATE:
            case VirtualMachine::BOOT_SUSPENDED:
            case VirtualMachine::BOOT_STOPPED:
            case VirtualMachine::BOOT_UNDEPLOY:
            case VirtualMachine::BOOT_POWEROFF:
            case VirtualMachine::BOOT_UNKNOWN:
            case VirtualMachine::BOOT_FAILURE:
            case VirtualMachine::BOOT_MIGRATE_FAILURE:
            case VirtualMachine::BOOT_UNDEPLOY_FAILURE:
            case VirtualMachine::BOOT_STOPPED_FAILURE:
            case VirtualMachine::MIGRATE:
            case VirtualMachine::HOTPLUG_NIC:
            case VirtualMachine::HOTPLUG_NIC_POWEROFF:
            case VirtualMachine::UNKNOWN:
                oss << "VM " << vid << " is in wrong state " << vm->state_str();
                error_str = oss.str();

                return -1;

            //Update SG rules at host
            case VirtualMachine::RUNNING:
            case VirtualMachine::HOTPLUG:
            case VirtualMachine::HOTPLUG_SNAPSHOT:
            case VirtualMachine::HOTPLUG_SAVEAS:
            case VirtualMachine::HOTPLUG_RESIZE:
            case VirtualMachine::DISK_SNAPSHOT:
            case VirtualMachine::DISK_SNAPSHOT_DELETE:
            case VirtualMachine::DISK_RESIZE:
                is_update = true;
                break;

            default:
                break;
        }

        auto nic = vm->get_nic(nicid);

        if ( nic == nullptr )
        {
            oss << "VM " << vid << " doesn't have NIC id " << nicid;
            error_str = oss.str();

            return -1;
        }

        set<int> sgs;
        nic->get_security_groups(sgs);

        if (sgs.find(sgid) != sgs.end())
        {
            oss << "VM " << vid << " SG " << sgid << " already in NIC " << nicid;
            error_str = oss.str();

            return -1;
        }

        // ----------------------------------------------------------------------
        // Update VM data
        // - NIC to include new SG
        // - Template to include new SG rules (note can be there already)
        // ----------------------------------------------------------------------
        vector<VectorAttribute *> sg_rules;

        sgpool->get_security_group_rules(-1, sgid, sg_rules);

        nic->add_security_group(sgid);

        vm->remove_security_group(sgid); //duplicates

        vm->add_template_attribute(sg_rules);

        vmpool->update(vm.get());

        if ( is_update )
        {
            vmm->updatesg(vm.get(), sgid);
        }
    }
    else
    {
        oss << "Could not attach SG to VM " << vid << ", VM does not exist";
        error_str = oss.str();

        return -1;
    }

    if (auto sg = sgpool->get(sgid))
    {
        sg->del_vm(vid);

        if ( is_update )
        {
            sg->add_updating(vid);
        }
        else
        {
            sg->add_vm(vid);
        }

        sgpool->update(sg.get());
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::detach_sg(int vid, int nicid, int sgid,
                               const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    bool is_update = false;

    vector<VectorAttribute *> sg_rules;

    // -------------------------------------------------------------------------
    // Check action consistency:
    // - Object exists VM, NIC and SG
    // - State is compatible with operation
    // -------------------------------------------------------------------------
    if ( auto vm = vmpool->get(vid) )
    {
        // Recovery-owned network policy cannot be changed by ordinary
        // VM security-group actions, including administrative actions.
        if (vm->has_confidential_recovery_marker())
        {
            error_str = "Protected recovery security-group detachment requires original network authority";
            return -1;
        }

        VirtualMachine::LcmState lstate = vm->get_lcm_state();

        switch (lstate)
        {
            //Cannnot update VM, SG rules being updated/created
            case VirtualMachine::BOOT:
            case VirtualMachine::BOOT_MIGRATE:
            case VirtualMachine::BOOT_SUSPENDED:
            case VirtualMachine::BOOT_STOPPED:
            case VirtualMachine::BOOT_UNDEPLOY:
            case VirtualMachine::BOOT_POWEROFF:
            case VirtualMachine::BOOT_UNKNOWN:
            case VirtualMachine::BOOT_FAILURE:
            case VirtualMachine::BOOT_MIGRATE_FAILURE:
            case VirtualMachine::BOOT_UNDEPLOY_FAILURE:
            case VirtualMachine::BOOT_STOPPED_FAILURE:
            case VirtualMachine::MIGRATE:
            case VirtualMachine::HOTPLUG_NIC:
            case VirtualMachine::HOTPLUG_NIC_POWEROFF:
            case VirtualMachine::UNKNOWN:
                oss << "VM " << vid << " is in wrong state " << vm->state_str();
                error_str = oss.str();

                return -1;

            //Update SG rules at host
            case VirtualMachine::RUNNING:
            case VirtualMachine::HOTPLUG:
            case VirtualMachine::HOTPLUG_SNAPSHOT:
            case VirtualMachine::HOTPLUG_SAVEAS:
            case VirtualMachine::HOTPLUG_RESIZE:
            case VirtualMachine::DISK_SNAPSHOT:
            case VirtualMachine::DISK_SNAPSHOT_DELETE:
            case VirtualMachine::DISK_RESIZE:
                is_update = true;
                break;

            default:
                break;
        }

        auto nic = vm->get_nic(nicid);

        if ( nic == nullptr )
        {
            oss << "VM " << vid << " doesn't have NIC id " << nicid;
            error_str = oss.str();

            return -1;
        }

        set<int> sgs;
        nic->get_security_groups(sgs);

        if (sgs.find(sgid) == sgs.end())
        {
            oss << "VM " << vid << " NIC " << nicid << " doesn't contain SG " << sgid;
            error_str = oss.str();

            return -1;
        }

        // ----------------------------------------------------------------------
        // Update VM data
        // - NIC to remove SG
        // - Template with remaining SG rules (could be empty)
        // ----------------------------------------------------------------------
        nic->remove_security_group(sgid);

        vm->remove_security_group(sgid);

        sgs.clear();
        vm->get_security_groups(sgs);

        if (sgs.find(sgid) != sgs.end())
        {
            sgpool->get_security_group_rules(-1, sgid, sg_rules);

            vm->add_template_attribute(sg_rules);
        }

        vmpool->update(vm.get());

        if ( is_update )
        {
            vmm->updatesg(vm.get(), sgid);
        }
    }
    else
    {
        oss << "Could not attach SG to VM " << vid << ", VM does not exist";
        error_str = oss.str();

        return -1;
    }

    if (auto sg = sgpool->get(sgid))
    {
        sg->del_vm(vid);

        if (!sg_rules.empty())
        {
            // The SG is in other NIC, keep the VM in the SG list
            if ( is_update )
            {
                sg->add_updating(vid);
            }
            else
            {
                sg->add_vm(vid);
            }
        }

        sgpool->update(sg.get());
    }

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::backup(int vid, int backup_ds_id, bool reset,
                            const RequestAttributes& ra, string& error_str,
                            const std::string& confidential_expected)
{
    ostringstream oss;

    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        oss << "Could not create a new backup for VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        return -1;
    }

    const bool protected_backup = !confidential_expected.empty();
    if (protected_backup)
    {
        using memory_encryption::Profile;
        const auto profile = memory_encryption::from_vm(*vm);
        const auto sequence = vm->confidential_action_sequence();
        const auto* os = vm->get_template_attribute("OS");
        const auto* cpu = vm->get_template_attribute("CPU_MODEL");
        const accelerator_admission::NativeTemplateView<VirtualMachine> tmpl{*vm};
        if (!ra.is_oneadmin() || !reset || !vm->hasHistory() ||
            (profile != Profile::SEV && profile != Profile::SEV_ES) ||
            vm->get_state() != VirtualMachine::POWEROFF ||
            vm->get_lcm_state() != VirtualMachine::LCM_INIT ||
            vm->get_lock_state() != PoolObjectSQL::ST_NONE ||
            vm->confidential_action_pending() || sequence < 2 ||
            vm->get_vmm_mad() != "kvm" || !os || !cpu ||
            os->vector_value("ARCH") != "x86_64" ||
            os->vector_value("MACHINE") != "q35" ||
            os->vector_value("FIRMWARE") != "UEFI" ||
            (os->vector_value("FIRMWARE_SECURE") != "" && os->vector_value("FIRMWARE_SECURE") != "NO") ||
            os->vector_value("NVRAM") != "" ||
            os->vector_value("UUID") != vm->get_deploy_id() ||
            vm->get_deploy_id().size() != 36 ||
            cpu->vector_value("MODEL") != "host-passthrough" ||
            !vm->backups().cbt_mode() || vm->backups().backup_job_id() != -1 ||
            vm->backups().interactive() || vm->backups().keep_last() != 0 ||
            vm->backups().active_flatten())
        {
            error_str = "Protected backup requires the exact stopped disk-only native profile";
            return -1;
        }
        for (const auto* field : {"RAW", "TPM", "PCI", "GRAPHICS", "IMPORTED", "VMGROUP", "NIC_ALIAS", "MEMORY_MAX", "VCPU_MAX", "MEMORY_SLOTS", "MEMORY_RESIZE_MODE"})
            if (accelerator_admission::present(tmpl, field))
            {
                error_str = "Protected backup contains an unqualified attachment or template field";
                return -1;
            }
        if (accelerator_admission::guarded(*vm))
            return -1;
        const auto expected = "CCB1:" + std::to_string(sequence) + ":" +
                              std::to_string(vm->get_hid()) + ":" +
                              std::to_string(vm->get_ds_id()) + ":" +
                              vm->get_deploy_id();
        if (expected != confidential_expected)
        {
            error_str = "Protected backup source action or placement changed";
            return -1;
        }
        std::set<int> all;
        std::vector<int> chosen;
        for (const auto* disk : vm->get_disks())
        {
            int image = -1;
            if (disk->is_volatile() || disk->is_filesystem() ||
                disk->vector_value("IMAGE_ID", image) != 0 || image < 0 ||
                !all.insert(disk->get_disk_id()).second ||
                (disk->vector_value("IMAGE_TYPE") != "OS" && disk->vector_value("IMAGE_TYPE") != "DATABLOCK"))
            {
                error_str = "Protected backup requires every original image-backed disk";
                return -1;
            }
        }
        vm->backup_disk_ids(chosen);
        if (all.empty() || all.size() > 64 || all.size() != chosen.size() ||
            std::set<int>(chosen.begin(), chosen.end()) != all ||
            !vm->begin_confidential_action("BACKUP"))
        {
            error_str = "Protected backup disk coverage or original action unavailable";
            return -1;
        }
    }
    else if (accelerator_admission::restricted_lifecycle(*vm, "backup", error_str))
    {
        return -1;
    }

    // -------------------------------------------------------------------------
    // Set BACKUP state
    // -------------------------------------------------------------------------
    VirtualMachine::VmState state = vm->get_state();

    if ( vm->backups().active_flatten() )
    {
        oss << "Could not create a new backup for VM " << vid
            << ", consolidating backup increments";
        error_str = oss.str();

        return -1;
    }

    switch (state)
    {
        case VirtualMachine::ACTIVE:
            if (vm->get_lcm_state() != VirtualMachine::RUNNING)
            {
                oss << "Could not create a new backup for VM " << vid
                    << ", wrong state " << vm->state_str() << ".";
                error_str = oss.str();

                return -1;
            }

            vm->set_state(VirtualMachine::BACKUP);
            break;

        case VirtualMachine::POWEROFF:
            vm->set_state(VirtualMachine::ACTIVE);
            vm->set_state(VirtualMachine::BACKUP_POWEROFF);
            break;

        default:
            oss << "Could not create a new backup for VM " << vid
                << ", wrong state " << vm->state_str() << ".";

            error_str = oss.str();
            return -1;
    }

    vm->backups().last_datastore_id(backup_ds_id);
    if (auto ds = Nebula::instance().get_dspool()->get_ro(backup_ds_id))
    {
        auto bridge = ds->bridge(vid);

        if (!bridge.empty())
        {
            vm->backups().last_bridge(bridge);
        }
    }

    if (reset)
    {
        vm->backups().last_increment_id(-1);
        vm->backups().incremental_backup_id(-1);
    }

    vm->set_resched(false);

    vm->set_vm_info();

    if (!protected_backup)
        close_cp_history(vmpool, vm.get(), VMActions::BACKUP_ACTION, ra);

    if (vmpool->update(vm.get()) != 0)
    {
        error_str = "Backup dispatch record could not be persisted";
        return -1;
    }
    vm.reset();
    vmm->trigger_backup(vid);
    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::backup_cancel(int vid,
                                   const RequestAttributes& ra, string& error_str)
{
    ostringstream oss;

    VirtualMachine::LcmState state;

    if ( auto vm = vmpool->get(vid) )
    {
        if (memory_encryption::requires_protection(*vm))
        {
            error_str = "Protected backup cancellation requires original effect reconciliation";
            return -1;
        }
        state = vm->get_lcm_state();
    }
    else
    {
        oss << "Could not cancel backup for VM " << vid
            << ", VM does not exist";
        error_str = oss.str();

        return -1;
    }

    // Check backup state
    if (state != VirtualMachine::BACKUP &&
        state != VirtualMachine::BACKUP_POWEROFF)
    {
        oss << "Could not cancel backup for VM " << vid
            << ", no backup in progress";
        error_str = oss.str();

        return -1;
    }

    vmm->trigger_backup_cancel(vid);

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::restore(int vid, int img_id, int inc_id, int disk_id,
                             const RequestAttributes& ra, std::string& error_str)
{
    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        error_str = "Could not restore VM, it does not exist";
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "restore", error_str))
    {
        return -1;
    }

    if (vm->get_state() != VirtualMachine::POWEROFF)
    {
        error_str = "Could not restore VM, it must be in poweroff";
        return -1;
    }

    vm->set_state(VirtualMachine::ACTIVE);
    vm->set_state(VirtualMachine::RESTORE);

    // Call driver action to copy disk from image backup to VM system disk
    tm->trigger_restore(vm->get_oid(), img_id, inc_id, disk_id);

    vm->set_vm_info();

    close_cp_history(vmpool, vm.get(), VMActions::RESTORE_ACTION, ra);

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

static int test_set_capacity(VirtualMachine * vm, float cpu, long mem, int vcpu,
                             bool enforce, bool increase,
                             const std::function<int()>& persist_vm, string& error)
{
    HostPool * hpool = Nebula::instance().get_hpool();

    if (vm->get_state() == VirtualMachine::POWEROFF ||
        (vm->get_state() == VirtualMachine::ACTIVE &&
         vm->get_lcm_state() == VirtualMachine::RUNNING))
    {
        // Lock order is VM -> host -> material guard. The callback writes only
        // this already-held VM/history; it must not acquire a native object.
        auto host = hpool->get(vm->get_hid());
        if (!host || host->get_vm_ids().count(vm->get_oid()) != 1 ||
            host->get_cluster_id() != vm->get_cid())
        {
            error = "Native resize source ownership or cluster is inconsistent";
            return -1;
        }

        one_drs_admission::MutationScope mutation;
        if (!mutation.ready())
        {
            error = "Native material admission is unavailable for resize";
            return mutation.finish(-1);
        }
        // This path never installs a cleanup Context or restores source
        // capacity. A resident positive resize requires its own proposed proof.
        if (one_drs_admission::require_demand_proof(host->get_cluster_id(),
                vm->get_oid(), host->get_oid(), enforce, increase, error) !=
            one_drs_admission::OK)
            return mutation.finish(-1);

        HostShareCapacity sr;
        vm->get_capacity(sr);
        host->del_capacity(sr);

        if (vm->resize(cpu, mem, vcpu, error) != 0)
            return mutation.finish(-1);
        vm->get_capacity(sr);
        if (!host->test_capacity(sr, error, enforce))
            return mutation.finish(-1);
        host->add_capacity(sr);

        if (hpool->update(host.get()) != 0)
        {
            error = "Cannot persist native resize capacity";
            return mutation.finish(-1);
        }
        const int stored = mutation.finish(persist_vm());
        if (stored != 0 && error.empty())
            error = "Cannot persist native resize transaction";
        return stored;
    }

    // Unplaced demand changes allocate no host budget. Their canonical VM
    // write invalidates old proofs; PLACE must prove the new demand later.
    one_drs_admission::MutationScope mutation;
    if (!mutation.ready())
    {
        error = "Native material admission is unavailable for resize";
        return mutation.finish(-1);
    }
    if (vm->resize(cpu, mem, vcpu, error) != 0)
        return mutation.finish(-1);
    const int stored = mutation.finish(persist_vm());
    if (stored != 0 && error.empty())
        error = "Cannot persist native resize transaction";
    return stored;
}

int DispatchManager::resize(int vid, float cpu, int vcpu, long memory, bool enforce,
                            const RequestAttributes& ra, string& error_str)
{
    auto vm = vmpool->get(vid);
    if (!vm)
    {
        error_str = "Virtual machine does not exist";
        return -1;
    }
    if (vm->driver_request_pending() || vm->capacity_admission_pending())
    {
        error_str = "Native admission or driver request is unresolved; resizing is refused";
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "CPU/RAM resize", error_str))
    {
        return -1;
    }

    bool update_history = true;
    bool live_resize = false;
    switch (vm->get_state())
    {
        case VirtualMachine::INIT:
        case VirtualMachine::PENDING:
        case VirtualMachine::HOLD:
        case VirtualMachine::UNDEPLOYED:
        case VirtualMachine::CLONING:
        case VirtualMachine::CLONING_FAILURE:
            update_history = false;
            break;
        case VirtualMachine::POWEROFF:
            break;
        case VirtualMachine::ACTIVE:
            if (vm->get_lcm_state() != VirtualMachine::RUNNING ||
                (vm->capacity_enforced() && vm->is_previous_history_open()))
            {
                error_str = vm->capacity_enforced() && vm->is_previous_history_open() ?
                    "Cannot resize while enforced migration history is open" :
                    "Cannot resize a VM in state " + vm->state_str();
                return -1;
            }
            if (vm->is_pinned())
            {
                error_str = "Cannot resize a pinned VM";
                return -1;
            }
            if (!vmm->is_live_resize(vm->get_vmm_mad()))
            {
                error_str = "Hotplug resize not supported by driver " + vm->get_vmm_mad();
                return -1;
            }
            live_resize = true;
            break;
        default:
            error_str = "Cannot resize a VM in state " + vm->state_str();
            return -1;
    }

    long old_memory = 0;
    float old_cpu = 0;
    int old_vcpu = 0;
    vm->get_template_attribute("MEMORY", old_memory);
    vm->get_template_attribute("CPU", old_cpu);
    vm->get_template_attribute("VCPU", old_vcpu);
    // HostShareCapacity stores CPU as integer percent and memory as KiB.
    // Check the actual float multiplication before its integer conversion, so
    // rounding just below INT_MAX cannot cross into an undefined conversion.
    const long long max_memory = std::numeric_limits<long long>::max() / 1024;
    if (!std::isfinite(cpu) || !std::isfinite(old_cpu) ||
        cpu < 0 || memory < 0 || vcpu < 0 || old_cpu <= 0 ||
        old_memory <= 0 || old_vcpu < 0 ||
        static_cast<double>(cpu * 100.0f) > std::numeric_limits<int>::max() ||
        static_cast<double>(old_cpu * 100.0f) > std::numeric_limits<int>::max() ||
        memory > max_memory || old_memory > max_memory)
    {
        error_str = "Native resize requires finite representable current and requested resources";
        return -1;
    }
    if (cpu == 0) cpu = old_cpu;
    if (memory == 0) memory = old_memory;
    if (vcpu == 0) vcpu = old_vcpu;
    if (cpu == old_cpu && memory == old_memory && vcpu == old_vcpu)
    {
        error_str = "Nothing to resize";
        return 0;
    }
    const bool increase = cpu > old_cpu || memory > old_memory || vcpu > old_vcpu;

    const auto persist_vm = [&]() -> int
    {
        if (live_resize)
        {
            vm->set_state(VirtualMachine::HOTPLUG_RESIZE);
            vm->store_resize(old_cpu, old_memory, old_vcpu);
            vm->set_resched(false);
        }
        if (vm->hasHistory() && update_history &&
            close_cp_history(vmpool, vm.get(), VMActions::RESIZE_ACTION, ra) != 0)
        {
            error_str = "Cannot persist native resize history";
            return -1;
        }
        if (vmpool->update(vm.get()) != 0)
        {
            error_str = "Cannot persist native resize VM";
            return -1;
        }
        return 0;
    };

    const int rc = test_set_capacity(vm.get(), cpu, memory, vcpu, enforce,
                                     increase, persist_vm, error_str);
    // The VM lock remains held. The low material guard has been released and
    // all native records acknowledged before any asynchronous driver request.
    if (rc == 0 && live_resize)
        vmm->trigger_resize(vid);
    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::attach_pci(int vid, VectorAttribute * pci,
                                const RequestAttributes& ra, string& error_str)
{
    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        error_str = "Virtual machine does not exist";
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "attach PCI", error_str))
    {
        return -1;
    }

    if (!native_vm_allows_pci_change(vm.get(), pci))
    {
        error_str = "PCI replacement is not qualified for this encryption or accelerator configuration";
        return -1;
    }

    if ((vm->get_state() != VirtualMachine::POWEROFF &&
         vm->get_state() != VirtualMachine::UNDEPLOYED) ||
        vm->get_lcm_state() != VirtualMachine::LCM_INIT)
    {
        error_str = "VM in wrong state, it has to be in poweroff";
        return -1;
    }

    int hid;

    if (vm->hasHistory())
    {
        hid = vm->get_hid();
    }
    else
    {
        error_str = "Could not find host information";
        return -1;
    }

    unique_ptr<Host> host;

    if (vm->get_state() == VirtualMachine::POWEROFF)
    {
        HostShareCapacity sr;

        sr.vmid = vid;
        sr.pci.push_back(pci);

        host = hpool->get(hid);

        if ( host == nullptr )
        {
            error_str = "Could not find host information";
            return -1;
        }

        if (!host->add_pci(sr))
        {
            error_str = "Cannot assign PCI device in host. Check address and free devices";
            return -1;
        }
    }

    if ( vm->attach_pci(pci, error_str) == -1 )
    {
        return -1;
    }

    if (host)
    {
        hpool->update(host.get());
    }

    if (vm->get_state() != VirtualMachine::UNDEPLOYED)
    {
        close_cp_history(vmpool, vm.get(), VMActions::PCI_ATTACH_ACTION, ra);
    }

    vm->log("DiM", Log::INFO, "PCI device successfully attached.");

    time_t the_time = time(0);

    vm->set_running_etime(the_time);

    vmpool->update_history(vm.get());

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::detach_pci(int vid, int pci_id, const RequestAttributes& ra,
                                string&  error_str)
{
    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        error_str = "Virtual machine does not exist";
        return -1;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "detach PCI", error_str))
    {
        return -1;
    }

    if ((vm->get_state() != VirtualMachine::POWEROFF &&
         vm->get_state() != VirtualMachine::UNDEPLOYED) ||
        vm->get_lcm_state() != VirtualMachine::LCM_INIT)
    {
        error_str = "VM in wrong state, it has to be in poweroff";
        return -1;
    }

    int hid = -1;

    if (vm->hasHistory())
    {
        hid = vm->get_hid();
    }

    VectorAttribute * vpci = vm->get_pci(pci_id);

    if (vpci == nullptr)
    {
        error_str = "PCI device not found";
        return -1;
    }

    if (!native_vm_allows_pci_change(vm.get(), vpci))
    {
        error_str = "PCI replacement is not qualified for this encryption or accelerator configuration";
        return -1;
    }

    if ( vpci->vector_value("TYPE") == "NIC" )
    {
        error_str = "Use one.vm.detachnic to detach this PCI device";
        return -1;
    }

    HostShareCapacity sr;

    sr.vmid = vid;
    sr.pci.push_back(vpci);

    if (auto host = hpool->get(hid))
    {
        host->del_pci(sr);
        hpool->update(host.get());
    }

    int uid = vm->get_uid();
    int gid = vm->get_gid();

    Template quota_tmpl;
    quota_tmpl.add("CLUSTER_ID", vm->get_cid());
    quota_tmpl.add("PCI_DEV", 1);

    vm->detach_pci(vpci);

    if (vm->get_state() != VirtualMachine::UNDEPLOYED)
    {
        close_cp_history(vmpool, vm.get(), VMActions::PCI_DETACH_ACTION, ra);
    }

    vm->log("DiM", Log::INFO, "PCI device successfully deatached.");

    time_t the_time = time(0);

    vm->set_running_etime(the_time);

    vmpool->update_history(vm.get());

    vmpool->update(vm.get());

    Quotas::quota_del(Quotas::VM, uid, gid, &quota_tmpl);

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::exec(int vid, const string& cmd, const string& cmd_stdin,
                          const RequestAttributes& ra, std::string& error_str)
{
    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        error_str = "Could not execute command, VM does not exist";
        return -1;
    }

    if (memory_encryption::lifecycle_unqualified(*vm, "host-mediated guest command", error_str))
    {
        return -1;
    }

    if (vm->get_state() != VirtualMachine::ACTIVE ||
        vm->get_lcm_state() != VirtualMachine::RUNNING)
    {
        error_str = "Could not execute command, VM must be in running";
        return -1;
    }

    if (vm->get_vm_exec_status() == "EXECUTING")
    {
        error_str = "Could not execute command, a command is already being executed";
        return -1;
    }

    vm->set_state(VirtualMachine::HOTPLUG);

    vm->clear_vm_exec();
    vm->set_vm_exec_attribute("COMMAND", cmd);
    vm->set_vm_exec_attribute("STDIN", cmd_stdin);

    close_cp_history(vmpool, vm.get(), VMActions::EXEC_ACTION, ra);

    // Call driver action to execute command on VM
    vmm->trigger_exec(vm->get_oid());

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int DispatchManager::exec_cancel(int vid, const RequestAttributes& ra,
                                 std::string& error_str)
{
    auto vm = vmpool->get(vid);

    if ( vm == nullptr )
    {
        error_str = "Could not cancel command, VM does not exist";
        return -1;
    }

    if (vm->get_state() != VirtualMachine::ACTIVE ||
        vm->get_lcm_state() != VirtualMachine::RUNNING)
    {
        error_str = "Could not cancel command, VM must be in running";
        return -1;
    }

    if (vm->get_vm_exec_status() != "EXECUTING")
    {
        error_str = "Could not cancel command, there is no command being executed";
        return -1;
    }

    vm->set_state(VirtualMachine::HOTPLUG);

    close_cp_history(vmpool, vm.get(), VMActions::EXEC_CANCEL_ACTION, ra);

    // Call driver action to cancel command on VM
    vmm->trigger_exec_cancel(vm->get_oid());

    vmpool->update(vm.get());

    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
