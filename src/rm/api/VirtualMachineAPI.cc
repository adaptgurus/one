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
#include "VirtualMachineAPI.h"
#include "MemoryEncryptionProfile.h"
#include "ConfidentialNICAttachment.h"
#include "ConfidentialActiveTermination.h"
#include "LifeCycleManager.h"
#include "AcceleratorAdmission.h"
#include "NativeVMMemoryPolicy.h"
#include "VMGroupPool.h"
#include "RequestLogger.h"
#include "ClusterPool.h"
#include "DatastorePool.h"
#include "HostPool.h"
#include "OneDRSEligibility.h"
#include "OneDRSAdmission.h"
#include "OneDRSMove.h"
#include "OneDRSNativeContext.h"
#include "OneDRSFencedRecovery.h"
#include "OneDRSProduction.h"
#include "ImagePool.h"
#include "ScheduledActionPool.h"
#include "VirtualNetworkPool.h"
#include "DispatchManager.h"
#include "LifeCycleManager.h"
#include "VirtualMachineManager.h"
#include "ScopeGuard.h"
#include <functional>
#include <climits>

using namespace std;

/**
 * Helper class for deploy rollbacks
 */
struct VirtualMachineAPI::DeployGuard
{
    DeployGuard(VirtualMachineTemplate& _tmpl,
                RequestAttributes&      _att_quota,
                std::unique_ptr<VirtualMachine>& _vm,
                VirtualMachineTemplate& _quota_tmpl_running,
                VirtualMachineTemplate& _quota_tmpl,
                int _old_cid,
                int _cluster_id,
                PoolObjectAuth& _vm_perms)
        : tmpl(_tmpl)
        , att_quota(_att_quota)
        , vm(_vm)
        , quota_tmpl_running(_quota_tmpl_running)
        , quota_tmpl(_quota_tmpl)
        , old_cid(_old_cid)
        , cluster_id(_cluster_id)
        , vm_perms(_vm_perms)
    {
    }

    void operator()()
    {
        if (revert_network_quota)
        {
            SharedAPI::quota_rollback(&tmpl, Quotas::NETWORK, att_quota);
        }

        if (revert_network_lease)
        {
            VirtualMachineAPI::release_auto_networks(vm.get(), tmpl);
        }

        if (revert_running_quota)
        {
            SharedAPI::quota_rollback(&quota_tmpl_running, Quotas::VM, att_quota);
        }

        if (revert_cluster_quota)
        {
            SharedAPI::quota_rollback(&quota_tmpl, Quotas::VM, att_quota);
        }
        else if (revert_cluster_transfer)
        {
            // Remove resources back to old cluster
            quota_tmpl.replace("CLUSTER_ID", old_cid);
            Quotas::vm_add(vm_perms.uid, vm_perms.gid, &quota_tmpl);

            // Remove resources from new cluster
            quota_tmpl.replace("CLUSTER_ID", cluster_id);
            SharedAPI::quota_rollback(&quota_tmpl, Quotas::VM, att_quota);
        }
    }

    bool revert_network_quota = false;
    bool revert_network_lease = false;
    bool revert_running_quota = false;
    bool revert_cluster_quota = false;

    bool revert_cluster_transfer = false;

private:
    VirtualMachineTemplate& tmpl;
    RequestAttributes&      att_quota;

    std::unique_ptr<VirtualMachine>& vm;

    VirtualMachineTemplate& quota_tmpl_running;
    VirtualMachineTemplate& quota_tmpl;

    int old_cid;
    int cluster_id;

    PoolObjectAuth& vm_perms;
};

/* -------------------------------------------------------------------------- */
/* Static methods                                                             */
/* -------------------------------------------------------------------------- */

/**
 *  Adds extra info to the volatile disks of the given template, ds inherited
 *  attributes and TYPE
 *    @param ds_id datastore id
 *    @param vd vector of DISKS
 *    @return true if there at least one volatile disk was found
 */
static bool set_volatile_disk_info(VirtualMachine *vm, int ds_id)
{
    VirtualMachineDisks& disks = vm->get_disks();

    bool found = disks.volatile_info(ds_id);

    if ( found )
    {
        Nebula::instance().get_vmpool()->update(vm);
    }

    return found;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

static bool set_volatile_disk_info(int ds_id, Template& tmpl)
{
    VirtualMachineDisks disks(&tmpl, false);

    bool found = disks.volatile_info(ds_id);

    return found;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

static int set_vnc_port(VirtualMachine *vm, int cluster_id, RequestAttributes& att)
{
    Nebula& nd = Nebula::instance();
    ClusterPool * cpool = nd.get_clpool();

    VectorAttribute * graphics = vm->get_template_attribute("GRAPHICS");

    unsigned int port;
    int rc;

    if ( !graphics )
    {
        return 0;
    }
    else if ( vm->hasHistory() && vm->get_action() == VMActions::STOP_ACTION )
    {
        return 0;
    }
    else if ( graphics->vector_value("PORT", port) == 0 )
    {
        rc = cpool->set_vnc_port(cluster_id, port);

        if ( rc != 0 )
        {
            att.resp_msg = "Requested VNC port already assigned to a VM";
        }
    }
    else
    {
        rc = cpool->get_vnc_port(cluster_id, vm->get_oid(), port);

        if ( rc == 0 )
        {
            graphics->replace("PORT", port);

            nd.get_vmpool()->update(vm);
        }
        else
        {
            att.resp_msg = "No free VNC ports available in the cluster";
        }
    }

    return rc;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

static int set_migrate_vnc_port(VirtualMachine *vm, int cluster_id, bool keep)
{
    ClusterPool * cpool = Nebula::instance().get_clpool();

    VectorAttribute * graphics = vm->get_template_attribute("GRAPHICS");

    unsigned int previous_port;
    unsigned int port;

    int rc;

    // Do not update VM if no GRAPHICS or GRAPHICS/PORT defined
    if (graphics == nullptr)
    {
        return 0;
    }

    if (graphics->vector_value("PORT", previous_port) != 0)
    {
        return 0;
    }

    //live migrations need to keep VNC port
    if (keep)
    {
        rc = cpool->set_vnc_port(cluster_id, previous_port);

        port = previous_port;
    }
    else
    {
        rc = cpool->get_vnc_port(cluster_id, vm->get_oid(), port);
    }

    if ( rc != 0 )
    {
        return -1;
    }

    graphics->replace("PREVIOUS_PORT", previous_port);
    graphics->replace("PORT", port);

    return 0;
}

/* -------------------------------------------------------------------------- */
/* API                                                                        */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::update(int oid,
                                             const std::string& tmpl,
                                             int update_type,
                                             RequestAttributes& att)
{
    int rc;

    att.set_auth_op(VMActions::UPDATE_ACTION);

    if ( auto ec = basic_authorization(oid, att); ec != Request::SUCCESS )
    {
        return ec;
    }

    if ( update_type < 0 || update_type > 1 )
    {
        att.resp_msg = "Wrong update type";

        return Request::RPC_API;
    }

    auto vm = vmpool->get(oid);

    if ( vm == nullptr )
    {
        att.resp_id = oid;

        return Request::NO_EXISTS;
    }

    if (vm->driver_request_pending() || vm->capacity_admission_pending())
    {
        att.resp_msg = "Native admission or driver request is unresolved; wait for completion or reconcile before changing this VM";
        return Request::ACTION;
    }

    // Apply generic quota deltas
    auto new_tmpl = make_unique<VirtualMachineTemplate>(false, '=', "USER_TEMPLATE");

    if ( new_tmpl->parse_str_or_xml(tmpl, att.resp_msg) != 0 )
    {
        return Request::ACTION;
    }

    if ( update_type == 1 ) //append mode
    {
        auto user_tmpl = vm->clone_user_template();

        user_tmpl->merge(new_tmpl.get());

        new_tmpl.swap(user_tmpl);
    }

    // Compute quota deltas (only generic quota may appear in User template)
    bool do_quotas = false;

    for ( const string& metric : QuotaVirtualMachine::generic_metrics())
    {
        float value_new, value_old;

        bool exists_old = vm->get_user_template_attribute(metric, value_old);
        bool exists_new = new_tmpl->get(metric, value_new);

        if ( exists_old || exists_new )
        {
            float delta = value_new - value_old;

            new_tmpl->replace(metric, delta);

            do_quotas |= delta != 0;
        }
    }

    if (vm->is_running_quota())
    {
        QuotaVirtualMachine::add_running_quota_generic(*new_tmpl);
    }

    RequestAttributes att_quota(att);

    att_quota.uid = vm->get_uid();
    att_quota.gid = vm->get_gid();

    vm.reset();

    if ( do_quotas &&
         !quota_authorization(new_tmpl.get(), Quotas::VM, att_quota, att.resp_msg))
    {
        return Request::ACTION;
    }

    vm = vmpool->get(oid);

    if (update_type == 0)
    {
        rc = vm->replace_template(tmpl, !att.is_admin(), att.resp_msg);
    }
    else //if (update_type == 1)
    {
        rc = vm->append_template(tmpl, !att.is_admin(), att.resp_msg);
    }

    if ( rc != 0 )
    {
        vm.reset();

        if (do_quotas)
        {
            quota_rollback(new_tmpl.get(), Quotas::VIRTUALMACHINE, att_quota);
        }

        att.resp_msg = "Cannot update template. " + att.resp_msg;

        return Request::INTERNAL;
    }

    vmpool->update(vm.get());

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::rename(int oid,
                                             const std::string& new_name,
                                             RequestAttributes& att)
{
    att.set_auth_op(VMActions::RENAME_ACTION);

    return SharedAPI::rename(oid, new_name, att);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::deploy(int vid,
                                             int hid,
                                             bool enforce,
                                             int ds_id,
                                             const std::string& str_tmpl,
                                             RequestAttributes& att,
                                             const std::function<bool(const VirtualMachine&)>& scheduler_validate,
                                             const std::string& confidential_start_binding)
{
    // Only the explicitly enrolled original native administrator can use
    // this route. It never replaces ordinary VM/host/datastore ACLs.
    const bool protected_start = !confidential_start_binding.empty();
    if (protected_start && (!att.is_oneadmin() || !enforce || ds_id < 0 ||
        !str_tmpl.empty() || confidential_start_binding.size() != 265))
    {
        att.resp_msg = "Exact original protected recovery start required";
        return Request::AUTHORIZATION;
    }
    Nebula&             nd = Nebula::instance();
    DatastorePool * dspool = nd.get_dspool();

    VirtualMachineTemplate  tmpl;
    VirtualMachineTemplate  quota_tmpl, quota_tmpl_running;

    string hostname;
    string vmm_mad;
    int    cluster_id = -1, old_cid = -1;
    int    uid;
    int    gid;

    PoolObjectAuth host_perms, ds_perms, vm_perms;
    PoolObjectAuth * auth_ds_perms;

    string tm_mad;

    bool check_nic_auto = false;

    if (!str_tmpl.empty())
    {
        check_nic_auto = !str_tmpl.empty();

        int rc = tmpl.parse_str_or_xml(str_tmpl, att.resp_msg);

        if ( rc != 0 )
        {
            return Request::INTERNAL;
        }
    }

    auto ec = get_host_information(hid,
                                   hostname,
                                   vmm_mad,
                                   cluster_id,
                                   host_perms,
                                   att);
    if (ec != Request::SUCCESS)
    {
        return ec;
    }

    // ------------------------------------------------------------------------
    // Get information about the system DS to use (tm_mad & permissions)
    // ------------------------------------------------------------------------
    if (auto vm = vmpool->get_ro(vid))
    {
        if (vm->hasHistory() &&
            (vm->get_action() == VMActions::STOP_ACTION ||
             vm->get_action() == VMActions::UNDEPLOY_ACTION ||
             vm->get_action() == VMActions::UNDEPLOY_HARD_ACTION))
        {
            if (ds_id == -1)
            {
                ds_id = vm->get_ds_id();
            }

            check_nic_auto = false;
        }

        uid = vm->get_uid();
        gid = vm->get_gid();

        vm->get_permissions(vm_perms);

        enforce = enforce || vm->is_pinned();

        vm->get_quota_template(quota_tmpl_running, false, true);

        if (vm->hasHistory())
        {
            old_cid = vm->get_cid();
        }

        if (!vm->hasHistory() || (old_cid != -1 && (old_cid != cluster_id)))
        {
            vm->get_quota_template(quota_tmpl, true, false);
            vm->get_quota_template(quota_tmpl_running, false, true);
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    if ( ds_id == -1 ) //Use default system DS for cluster
    {
        ec = get_default_ds_information(cluster_id, ds_id, tm_mad, att);
        if (ec != Request::SUCCESS)
        {
            return ec;
        }
    }
    else //Get information from user selected system DS
    {
        set<int> ds_cluster_ids;
        bool     ds_migr, ds_live_migr, ds_migr_snap;

        ec = get_ds_information(ds_id, ds_cluster_ids, tm_mad, att, ds_migr, ds_live_migr, ds_migr_snap);

        if (ec != Request::SUCCESS)
        {
            return ec;
        }

        if (ds_cluster_ids.count(cluster_id) == 0)
        {
            ostringstream oss;

            oss << RequestLogger::object_name(PoolObjectSQL::DATASTORE) << " [" << ds_id
                << "] and " << RequestLogger::object_name(PoolObjectSQL::HOST) << " ["
                << hid << "] are not in the same "
                << RequestLogger::object_name(PoolObjectSQL::CLUSTER) << " [" << cluster_id
                << "].";

            att.resp_msg = oss.str();

            return Request::ACTION;
        }
    }

    if ( ds_id == -1 )
    {
        auth_ds_perms = 0;
    }
    else
    {
        auto ds = dspool->get_ro(ds_id);

        if ( !ds )
        {
            att.resp_obj = PoolObjectSQL::DATASTORE;
            att.resp_id  = ds_id;

            return Request::NO_EXISTS;
        }

        ds->get_permissions(ds_perms);

        auth_ds_perms = &ds_perms;
    }

    // ------------------------------------------------------------------------
    // Authorize request
    // ------------------------------------------------------------------------
    att.set_auth_op(VMActions::DEPLOY_ACTION);

    if ( check_nic_auto ) //Authorize network schedule and quotas
    {
        RequestAttributes att_quota(uid, gid, att);

        if (!att.is_admin())
        {
            string aname;

            if (tmpl.check_restricted(aname))
            {
                att.resp_msg = "NIC includes a restricted attribute " + aname;

                return Request::AUTHORIZATION;
            }
        }

        if (!quota_authorization(&tmpl, Quotas::NETWORK, att_quota, att.resp_msg))
        {
            return Request::AUTHORIZATION;
        }

        ec = vm_authorization(vid, 0, &tmpl, att, &host_perms, auth_ds_perms, 0);
    }
    else
    {
        ec = vm_authorization(vid, 0, 0, att, &host_perms, auth_ds_perms, 0);
    }

    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    std::unique_ptr<VirtualMachine> vm;

    DeployGuard deploy_guard(tmpl, att_quota, vm, quota_tmpl_running, quota_tmpl,
                             old_cid, cluster_id, vm_perms);

    deploy_guard.revert_network_quota = check_nic_auto;

    one_util::ScopeGuard scope_guard(std::ref(deploy_guard));

    if (ec != Request::SUCCESS)
    {
        return ec;
    }

    // ------------------------------------------------------------------------
    // Check request consistency:
    // - VM States are right
    // - Host capacity if required
    // ------------------------------------------------------------------------
    vm = vmpool->get(vid);

    if ( !vm )
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    if (scheduler_validate && !scheduler_validate(*vm))
    {
        att.resp_msg = "Native VM/source/placement changed after original scheduler admission";
        return Request::ACTION;
    }

    if (vm->driver_request_pending() || vm->capacity_admission_pending())
    {
        att.resp_msg = "Native admission or driver request is unresolved; wait for completion or reconcile before changing this VM";
        return Request::ACTION;
    }

    if ( vm->get_state() != VirtualMachine::PENDING &&
         vm->get_state() != VirtualMachine::HOLD &&
         vm->get_state() != VirtualMachine::STOPPED &&
         vm->get_state() != VirtualMachine::UNDEPLOYED )
    {
        att.resp_msg = "Deploy action is not available for state " + vm->state_str();

        return Request::ACTION;
    }

    std::unique_ptr<VMGroup> placement_group;
    const int group_rc = nd.get_vmgrouppool()->placement_guard(*vm, hid,
        enforce || vm->is_pinned(), placement_group, att.resp_msg);
    if (group_rc != 0)
    {
        att.group_placement_busy = group_rc == VMGroup::PLACEMENT_BUSY &&
                                   !att.plan_action.generation.empty();
        return Request::ACTION;
    }

    if (vm->has_confidential_recovery_marker() || protected_start)
    {
        std::string binding, host_constraint, ds_constraint;
        using memory_encryption::Profile;
        const auto profile = memory_encryption::from_vm(*vm);
        const accelerator_admission::NativeTemplateView<VirtualMachine> native{*vm};
        if (!protected_start || !vm->has_confidential_recovery_marker() ||
            (profile != Profile::SEV && profile != Profile::SEV_ES) ||
            vm->get_state() != VirtualMachine::HOLD ||
            vm->get_lcm_state() != VirtualMachine::LCM_INIT || vm->hasHistory() ||
            vm->get_lock_state() != PoolObjectSQL::ST_NONE ||
            vm->confidential_action_pending() || vm->confidential_action_sequence() != 0 ||
            !vm->get_deploy_id().empty() || vmm_mad != "kvm" ||
            !vm->confidential_recovery_start_binding(binding) || binding != confidential_start_binding ||
            !vm->get_user_template_attribute("SCHED_REQUIREMENTS", host_constraint) ||
            !vm->get_user_template_attribute("SCHED_DS_REQUIREMENTS", ds_constraint) ||
            host_constraint != "CLUSTER_ID = " + std::to_string(cluster_id) + " & ID = " + std::to_string(hid) ||
            ds_constraint != "ID = " + std::to_string(ds_id))
        {
            att.resp_msg = "Protected recovery VM is not the exact original held allocation";
            return Request::ACTION;
        }
        for (const auto* field : {"NIC", "NIC_ALIAS", "CONTEXT", "RAW", "TPM", "PCI", "GRAPHICS",
                                  "IMPORTED", "VMGROUP", "VROUTER", "FILESYSTEM", "MEMORY_MAX", "VCPU_MAX",
                                  "MEMORY_SLOTS", "MEMORY_RESIZE_MODE"})
        {
            if (accelerator_admission::present(native, field))
            {
                att.resp_msg = "Protected isolated recovery forbids network and unqualified attachments";
                return Request::ACTION;
            }
        }
        if (accelerator_admission::guarded(*vm))
        {
            att.resp_msg = "Protected recovery accelerator profile unavailable";
            return Request::ACTION;
        }
    }

    if (vm->get_state() == VirtualMachine::STOPPED &&
        accelerator_admission::restricted_lifecycle(*vm, "deploy from memory checkpoint", att.resp_msg))
    {
        return Request::ACTION;
    }

    // A guarded initial GPU VM cannot bypass its native release transition.
    // Check the exact persisted allocation under the original VM lock before
    // any host capacity, network or deployment-history mutation.
    if (native_gpu_guarded(vm.get()) && !vm->hasHistory() &&
        (vm->get_state() == VirtualMachine::HOLD ||
         (vm->get_state() == VirtualMachine::PENDING &&
          (!native_gpu_release_matches(vm.get()) ||
           !vmpool->gpu_create_committed(vm.get())))))
    {
        att.resp_msg = "Native GPU initial deployment requires an unchanged released allocation";
        return Request::ACTION;
    }

    if (native_launch_pending(vm.get()))
    {
        att.resp_msg = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return Request::ACTION;
    }

    if (vm->get_state() == VirtualMachine::STOPPED &&
            !native_vm_allows_memory_transfer(vm.get()))
    {
        att.resp_msg = "Checkpoint deployment is not qualified for this VM encryption or accelerator configuration";
        return Request::ACTION;
    }

    if ( !check_host(hid, enforce || vm->is_pinned(), vm.get(), att.resp_msg) )
    {
        return Request::ACTION;
    }

    if ( check_nic_auto && vm->get_auto_network_leases(&tmpl, att.resp_msg) != 0 )
    {
        return Request::ACTION;
    }

    deploy_guard.revert_network_lease = check_nic_auto;

    if ( vm->check_tm_mad_disks(tm_mad, att.resp_msg) != 0)
    {
        return Request::ACTION;
    }

    if ( vm->check_shareable_disks(vmm_mad, att.resp_msg) != 0)
    {
        return Request::ACTION;
    }

    if ( nd.get_vmm()->validate_template(vmm_mad, vm.get(), hid, cluster_id, att.resp_msg) != 0 )
    {
        return Request::ACTION;
    }

    bool do_running_quota = vm->get_state() == VirtualMachine::STOPPED ||
                            vm->get_state() == VirtualMachine::UNDEPLOYED;

    // Authorize running quota (global and cluster)
    if (do_running_quota)
    {
        quota_tmpl_running.replace("CLUSTER_ID", cluster_id);

        if ( !quota_authorization(&quota_tmpl_running, Quotas::VM, att_quota, att_quota.resp_msg))
        {
            att.resp_msg = att_quota.resp_msg;

            return Request::AUTHORIZATION;
        }

        deploy_guard.revert_running_quota = true;
    }

    // Cluster quotas
    quota_tmpl.replace("CLUSTER_ID", cluster_id);
    quota_tmpl.add("SKIP_GLOBAL_QUOTA", true);
    if (old_cid == -1)
    {
        // Cluster quota on first deploy
        quota_tmpl.merge(&quota_tmpl_running);
        if ( !quota_authorization(&quota_tmpl, Quotas::VM, att_quota, att_quota.resp_msg))
        {
            att.resp_msg = att_quota.resp_msg;

            return Request::AUTHORIZATION;
        }

        deploy_guard.revert_cluster_quota = true;
    }
    else if (old_cid != cluster_id)
    {
        // Cluster quota, deploy on different cluster
        if ( !quota_authorization(&quota_tmpl, Quotas::VM, att_quota, att_quota.resp_msg))
        {
            att.resp_msg = att_quota.resp_msg;

            return Request::AUTHORIZATION;
        }

        // Remove resources from old cluster
        quota_tmpl.replace("CLUSTER_ID", old_cid);
        Quotas::vm_del(vm_perms.uid, vm_perms.gid, &quota_tmpl);

        deploy_guard.revert_cluster_transfer = true;
    }

    // ------------------------------------------------------------------------
    // Add deployment dependent attributes to VM
    //   - volatile disk (selected system DS driver)
    //   - vnc port (free in the selected cluster)
    // ------------------------------------------------------------------------
    set_volatile_disk_info(vm.get(), ds_id);

    if (set_vnc_port(vm.get(), cluster_id, att) != 0)
    {
        return Request::ACTION;
    }

    // ------------------------------------------------------------------------
    // Add a new history record
    // ------------------------------------------------------------------------
    const int history_rc = add_history(vm.get(), hid, cluster_id, hostname, vmm_mad,
                                       tm_mad, ds_id, enforce, att);
    if (history_rc != 0)
    {
        vm->release_vnc_port();
        return history_rc == Request::ONEDRS_NO_DISPATCH ?
            Request::ONEDRS_NO_DISPATCH : Request::INTERNAL;
    }

    scope_guard.release(); // Success! Disarm the guard.

    // ------------------------------------------------------------------------
    // deploy the VM (unlocks the vm object)
    // ------------------------------------------------------------------------

    DispatchManager * dm = nd.get_dm();

    // New canonical history is already durable. Other group members now see
    // the unresolved admission even after releasing this object lock.
    placement_group.reset();
    if (dm->deploy(std::move(vm), att) != 0)
    {
        att.resp_msg = protected_start ? "Protected recovery dispatch outcome requires reconciliation" :
            "Cannot persist native deployment dispatch state";
        return Request::INTERNAL;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::action(int vid,
                                             const std::string& action_str,
                                             RequestAttributes& att)
{
    int    rc;

    ostringstream oss;
    string error;

    VMActions::Action action;

    VirtualMachineTemplate quota_tmpl;
    RequestAttributes& att_aux(att);

    VMActions::action_from_str(action_str, action);

    DispatchManager* dm = Nebula::instance().get_dm();

    // Update the authorization level for the action
    att.set_auth_op(action);

    auto auth = vm_authorization(vid, 0, 0, att, 0, 0, 0);

    if (auth != Request::SUCCESS)
    {
        return auth;
    }

    auto vm = vmpool->get_ro(vid);

    if ( !vm )
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    if (!one_drs_shared_security::action_allowed(*vm, action_str, att.resp_msg)) return Request::ACTION;

    if (vm->driver_request_pending() || vm->capacity_admission_pending())
    {
        att.resp_msg = "Native admission or driver request is unresolved; wait for completion or reconcile";
        return Request::ACTION;
    }

    if (native_launch_pending(vm.get()))
    {
        att.resp_msg = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return Request::ACTION;
    }

    if (!native_vm_allows_memory_transfer(vm.get()) &&
            (action == VMActions::STOP_ACTION ||
             action == VMActions::SUSPEND_ACTION ||
             action == VMActions::REBOOT_HARD_ACTION ||
             action == VMActions::RESCHED_ACTION ||
             (action == VMActions::RESUME_ACTION &&
              (vm->get_state() == VirtualMachine::STOPPED ||
               vm->get_state() == VirtualMachine::SUSPENDED ||
               (vm->get_state() == VirtualMachine::ACTIVE &&
                vm->get_lcm_state() == VirtualMachine::UNKNOWN)))))
    {
        att.resp_msg = "Memory checkpoint or movement is not qualified for this VM encryption or accelerator configuration";
        return Request::ACTION;
    }

    switch (action)
    {
        case VMActions::TERMINATE_ACTION:
            rc = dm->terminate(vid, false, att, error);
            break;
        case VMActions::TERMINATE_HARD_ACTION:
            rc = dm->terminate(vid, true, att, error);
            break;
        case VMActions::HOLD_ACTION:
            rc = dm->hold(vid, att, error);
            break;
        case VMActions::RELEASE_ACTION:
            rc = dm->release(vid, att, error);
            break;
        case VMActions::STOP_ACTION:
            rc = dm->stop(vid, att, error);
            break;
        case VMActions::SUSPEND_ACTION:
            rc = dm->suspend(vid, att, error);
            break;
        case VMActions::RESUME_ACTION:
            vm->get_quota_template(quota_tmpl, false, true);

            att_aux.uid = vm->get_uid();
            att_aux.gid = vm->get_gid();

            if (!quota_authorization(&quota_tmpl, Quotas::VIRTUALMACHINE, att_aux, att.resp_msg))
            {
                return Request::ACTION;
            }

            rc = dm->resume(vid, att, error);

            if (rc < 0)
            {
                quota_rollback(&quota_tmpl, Quotas::VIRTUALMACHINE, att_aux);
            }

            break;
        case VMActions::REBOOT_ACTION:
            rc = dm->reboot(vid, false, att, error);
            break;
        case VMActions::REBOOT_HARD_ACTION:
            rc = dm->reboot(vid, true, att, error);
            break;
        case VMActions::RESCHED_ACTION:
            rc = dm->resched(vid, true, att, error);
            break;
        case VMActions::UNRESCHED_ACTION:
            rc = dm->resched(vid, false, att, error);
            break;
        case VMActions::POWEROFF_ACTION:
            rc = dm->poweroff(vid, false, att, error);
            break;
        case VMActions::POWEROFF_HARD_ACTION:
            rc = dm->poweroff(vid, true, att, error);
            break;
        case VMActions::UNDEPLOY_ACTION:
            rc = dm->undeploy(vid, false, att, error);
            break;
        case VMActions::UNDEPLOY_HARD_ACTION:
            rc = dm->undeploy(vid, true, att, error);
            break;
        default:
            rc = -3;
            break;
    }

    switch (rc)
    {
        case 0:
            return Request::SUCCESS;

        case -1:
            att.resp_id = vid;
            return Request::NO_EXISTS;

        case -2:
            oss << "Error performing action \"" << action_str << "\": " << error;

            att.resp_msg = oss.str();
            return Request::ACTION;

        case -3:
            oss << "Action \"" << action_str << "\" is not supported";

            att.resp_msg = oss.str();
            return Request::ACTION;

        default:
            att.resp_msg = "Internal error. Action result not defined";
            return Request::INTERNAL;
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::migrate(int vid,
                                              int hid,
                                              bool live,
                                              bool enforce,
                                              int ds_id,
                                              int poweroff,
                                              RequestAttributes& att,
                                             const std::function<bool(const VirtualMachine&)>& scheduler_validate)
{
    Nebula& nd = Nebula::instance();

    DatastorePool * dspool = nd.get_dspool();

    string hostname;
    string vmm_mad;
    int    cluster_id;
    set<int> ds_cluster_ids;
    PoolObjectAuth host_perms, ds_perms, vm_perms;
    PoolObjectAuth * auth_ds_perms;
    VirtualMachineTemplate quota_tmpl;

    int    c_hid;
    int    c_cluster_id;
    int    c_ds_id;
    string c_tm_mad, tm_mad;

    set<int> cluster_ids;
    string   error_str;

    bool ds_migr, ds_live_migr, ds_migr_snap;

    auto ec = get_host_information(hid,
                                   hostname,
                                   vmm_mad,
                                   cluster_id,
                                   host_perms,
                                   att);

    if (ec != Request::SUCCESS)
    {
        return ec;
    }

    if (ds_id == -1)
    {
        auth_ds_perms = 0;
    }
    else
    {
        auto ds = dspool->get_ro(ds_id);

        if (ds == nullptr )
        {
            att.resp_obj = PoolObjectSQL::DATASTORE;
            att.resp_id  = ds_id;

            return Request::NO_EXISTS;
        }

        ds->get_permissions(ds_perms);

        auth_ds_perms = &ds_perms;
    }

    // ------------------------------------------------------------------------
    // Authorize request
    // ------------------------------------------------------------------------
    att.set_auth_op(VMActions::MIGRATE_ACTION);

    ec = vm_authorization(vid, 0, 0, att, &host_perms, auth_ds_perms, 0);

    if (ec != Request::SUCCESS)
    {
        return ec;
    }

    // ------------------------------------------------------------------------
    // Check request consistency:
    // - VM States are right and there is at least a history record
    // - New host is not the current one
    // - Host capacity if required
    // - Compatibility with PCI devices
    // - New host and current one are in the same cluster
    // ------------------------------------------------------------------------
    auto vm = vmpool->get(vid);

    if (vm == nullptr)
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    if (accelerator_admission::restricted_lifecycle(*vm, "migrate", att.resp_msg))
    {
        return Request::ACTION;
    }

    if (native_launch_pending(vm.get()))
    {
        att.resp_msg = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return Request::ACTION;
    }

    // Cold relocation is a separately qualified profile as well.
    if (!native_vm_allows_memory_transfer(vm.get()))
    {
        att.resp_msg = "Migration is not qualified for this VM encryption or accelerator configuration";
        return Request::ACTION;
    }

    if (scheduler_validate && !scheduler_validate(*vm))
    {
        att.resp_msg = "Native VM/source/placement changed after original scheduler admission";
        return Request::ACTION;
    }

    // History is dereferenced by the migration/custody checks below. Keep two
    // available sequence numbers for the new target and possible source rollback.
    if (!vm->hasHistory() || vm->history_sequence() < 0 ||
        vm->history_sequence() > INT_MAX - 2)
    {
        att.resp_msg = "Migration requires valid native History and rollback sequence space";
        return Request::ACTION;
    }

    const bool same_shared_ds = ds_id == -1 || ds_id == vm->get_ds_id();
    const std::string custody_action = !live && same_shared_ds &&
        vm->get_state() == VirtualMachine::ACTIVE && vm->get_lcm_state() == VirtualMachine::UNKNOWN ?
        "fenced-migrate" : !live && same_shared_ds && vm->get_state() == VirtualMachine::POWEROFF ?
        "cold-migrate" : "MIGRATE";
    if (!one_drs_shared_security::action_allowed(*vm, custody_action, att.resp_msg)) return Request::ACTION;

    if (vm->driver_request_pending() || vm->capacity_admission_pending())
    {
        att.resp_msg = "Native admission or driver request is unresolved; wait for completion or reconcile before changing this VM";
        return Request::ACTION;
    }

    if(!one_drs_move::dispatch_vm(*vm,hid,live,att,att.resp_msg))
        return Request::ACTION;

    if (!att.checked_plan_generation.empty())
    {
        if (att.checked_action_id < 0 || cluster_id != att.checked_plan_id ||
            !vm->checked_migration_supported(hid, cluster_id, ds_id, att.resp_msg))
        {
            if (att.resp_msg.empty()) att.resp_msg = "Checked migration cluster/action identity changed";
            return Request::ACTION;
        }
    }

    // Native automatic DRS plans also own a durable plan action identity.
    // They must not bypass the managed-move check just because they are
    // not an explicitly reviewed checked plan. A global UNKNOWN recovery
    // is deliberately excluded here and must consume its own fence proof.
    if (att.checked_plan_generation.empty() && !att.plan_action.generation.empty() &&
        vm->get_state() == VirtualMachine::ACTIVE && vm->get_lcm_state() == VirtualMachine::RUNNING &&
        !vm->checked_migration_supported(hid, cluster_id, ds_id, att.resp_msg,
            att.plan_action.plan_id == -1 && live))
        return Request::ACTION;

    if (vm->is_previous_history_open() ||
        (vm->get_state() != VirtualMachine::POWEROFF &&
         vm->get_state() != VirtualMachine::SUSPENDED &&
         (vm->get_state() != VirtualMachine::ACTIVE ||
          (vm->get_lcm_state() != VirtualMachine::RUNNING &&
           vm->get_lcm_state() != VirtualMachine::UNKNOWN))))
    {
        att.resp_msg = "Migrate action is not available for state " + vm->state_str();

        return Request::ACTION;
    }

    if (vm->get_state() == VirtualMachine::ACTIVE &&
        vm->get_lcm_state() == VirtualMachine::UNKNOWN)
    {
        // Direct native migrate must not opt out of the production fencing
        // and capacity boundary. Read the canonical source policy before any
        // history/quota mutation. A production C3 proof covers the original
        // datastore, not arbitrary new storage or same-host reactivation.
        auto source = nd.get_hpool()->get_ro(vm->get_hid());
        auto source_cluster = source ? nd.get_clpool()->get_ro(source->get_cluster_id()) : nullptr;
        bool production = false;
        if (!source_cluster || !one_drs_production::policy(*source_cluster, production, att.resp_msg))
        {
            if (att.resp_msg.empty()) att.resp_msg = "UNKNOWN recovery source policy is unavailable";
            return Request::ACTION;
        }
        if (production && (!enforce || !one_drs_production::selected(*vm) ||
                           hid == vm->get_hid() || (ds_id != -1 && ds_id != vm->get_ds_id())))
        {
            att.resp_msg = "Production UNKNOWN recovery requires enforced fenced admission for a production VM on a distinct host and the original system datastore";
            return Request::ACTION;
        }
    }

    if (enforce && vm->get_state() == VirtualMachine::ACTIVE &&
        vm->get_lcm_state() == VirtualMachine::UNKNOWN)
    {
        if (!one_drs_fenced_recovery::security_supported(*vm, hid, att.resp_msg))
            return Request::ACTION;
        int source_hid = -1;
        if (one_drs_fenced_recovery::known_source(*vm, source_hid, att.resp_msg, hid) !=
                one_drs_fenced_recovery::KNOWN || source_hid != vm->get_hid())
        {
            if (att.resp_msg.empty()) att.resp_msg = "Enforced UNKNOWN recovery requires an exact native fenced source";
            return Request::ACTION;
        }
    }

    if (live)
    {
        if (vm->is_pinned())
        {
            att.resp_msg = "VM with a pinned NUMA topology cannot be live-migrated";

            return Request::ACTION;
        }

        for (auto *disk : vm->get_disks())
        {
            if (disk->is_filesystem())
            {
                att.resp_msg = "VM with FILESYSTEM disks cannot be live-migrated";

                return Request::ACTION;
            }
        }
    }

    // Get System DS information from current History record
    c_ds_id  = vm->get_ds_id();
    c_tm_mad = vm->get_tm_mad();

    // Check we are not migrating to the same host and the same system DS
    c_hid = vm->get_hid();

    if (c_hid == hid && (ds_id == -1 || ds_id == c_ds_id))
    {
        ostringstream oss;

        oss << "VM is already running on host [" << c_hid << "] and datastore [" << c_ds_id << "]";

        att.resp_msg = oss.str();

        return Request::ACTION;
    }

    if (live && c_hid != hid && ds_id != -1 && ds_id != c_ds_id)
    {
        att.resp_msg = "Cannot live migrate host and datastore at the same time.";

        return Request::ACTION;
    }

    std::unique_ptr<VMGroup> placement_group;
    int group_limit = -1;
    auto group_pool = nd.get_vmgrouppool();
    if (!att.plan_action.generation.empty() &&
        group_pool->migration_limit(vm->get_cid(), group_limit, att.resp_msg) != 0)
        return Request::ACTION;
    const int group_rc = group_pool->placement_guard(*vm, hid, enforce,
        placement_group, att.resp_msg, group_limit,att.explicit_move_nonce);
    if (group_rc != 0)
    {
        att.group_placement_busy = group_rc == VMGroup::PLACEMENT_BUSY &&
                                   !att.plan_action.generation.empty();
        return Request::ACTION;
    }

    if (!att.checked_plan_generation.empty() && c_hid != hid)
    {
        // This VM lock remains held until its non-RUNNING pending state is durable.
        // No target membership may predate that native pending history.
        auto target = nd.get_hpool()->get(hid);
        if (!target || target->get_vm_ids().count(vid) != 0)
        {
            att.resp_msg = "Checked migration target already accounts for this VM";
            return Request::ACTION;
        }
        auto cluster = nd.get_clpool()->get_ro(cluster_id);
        if (!cluster || !one_drs_eligibility::validate(*vm, *target, *cluster,
                att.checked_eligibility_sha256, false, att.resp_msg, nullptr,
                placement_group.get()))
        {
            if (att.resp_msg.empty()) att.resp_msg = "Checked migration cluster eligibility is unavailable";
            return Request::ACTION;
        }
    }

    // Check the host has enough capacity
    if (c_hid != hid &&
        check_host(hid, enforce, vm.get(), att.resp_msg) == false)
    {
        return Request::ACTION;
    }

    int rc = vm->automatic_requirements(cluster_ids, error_str);

    if (rc != 0)
    {
        att.resp_msg = error_str;

        return Request::ACTION;
    }

    //Check PCI devices are compatible with migration type
    HostShareCapacity sr;

    vm->get_capacity(sr);

    if ((sr.pci.size() > 0) && (!poweroff &&
                                vm->get_state() != VirtualMachine::POWEROFF))
    {
        ostringstream oss;

        oss << "Cannot migrate VM [" << vid << "], use poweroff or poweroff-hard"
            " flag for migrating a VM with PCI devices";

        att.resp_msg = oss.str();

        return Request::ACTION;
    }

    // Check we are migrating to a compatible cluster
    if (auto host = nd.get_hpool()->get_ro(c_hid))
    {
        c_cluster_id = host->get_cluster_id();
    }
    else
    {
        att.resp_obj = PoolObjectSQL::HOST;
        att.resp_id  = c_hid;

        return Request::NO_EXISTS;
    }

    if (!cluster_ids.empty() && cluster_ids.count(cluster_id) == 0)
    {
        ostringstream oss;

        oss << "Cannot migrate  VM [" << vid << "] to host [" << hid << "]. Host is in cluster ["
            << cluster_id << "], and VM requires to be placed on cluster ["
            << one_util::join(cluster_ids, ',') << "]";

        att.resp_msg = oss.str();

        return Request::ACTION;
    }

    if (ds_id != -1 && c_ds_id != ds_id)
    {
        VirtualMachineManager * vmm = nd.get_vmm();

        const VirtualMachineManagerDriver * vmmd = vmm->get(vmm_mad);

        if ( vmmd == nullptr )
        {
            att.resp_msg = "Cannot find vmm driver: " + vmm_mad;

            return Request::ACTION;
        }

        ec = get_ds_information(ds_id, ds_cluster_ids, tm_mad, att, ds_migr, ds_live_migr, ds_migr_snap);

        if (ec != Request::SUCCESS)
        {
            return ec;
        }

        if (!ds_migr)
        {
            att.resp_msg = "System datastore migration not supported by driver";

            return Request::ACTION;
        }

        if (live && !ds_live_migr)
        {
            att.resp_msg = "Live system datastore migration not supported by driver";

            return Request::ACTION;
        }

        if (!ds_migr_snap && vm->has_disk_snapshots())
        {
            att.resp_msg = "System datastore migration with disk snapshots not supported by driver";

            return Request::ACTION;
        }

        if (c_tm_mad != tm_mad)
        {
            att.resp_msg = "Cannot migrate to a system datastore with a different driver";

            return Request::ACTION;
        }
    }
    else
    {
        ds_id  = c_ds_id;

        ec = get_ds_information(ds_id, ds_cluster_ids, tm_mad, att, ds_migr, ds_live_migr, ds_migr_snap);

        if (ec != Request::SUCCESS)
        {
            return ec;
        }
    }

    if (!ds_cluster_ids.empty() && ds_cluster_ids.count(cluster_id) == 0)
    {
        ostringstream oss;

        oss << "Cannot migrate VM [" << vid << "] to host [" << hid
            << "] and system datastore [" << ds_id << "]. Host is in cluster ["
            << cluster_id << "], and the datastore is in cluster ["
            << one_util::join(ds_cluster_ids, ',') << "]";

        att.resp_msg = oss.str();

        return Request::ACTION;
    }

    // -------------------------------------------------------------------------
    // Request a new VNC port in the new cluster
    // -------------------------------------------------------------------------
    vm->get_permissions(vm_perms);
    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    if ( c_cluster_id != cluster_id )
    {
        if ( set_migrate_vnc_port(vm.get(), cluster_id, live) == -1 )
        {
            att.resp_msg = "No free VNC port available in the new cluster";

            return Request::ACTION;
        }

        // Check cluster quotas on new cluster, remove resources from old cluster
        vm->get_quota_template(quota_tmpl, true, vm->is_running_quota());

        quota_tmpl.replace("CLUSTER_ID", cluster_id);
        quota_tmpl.add("SKIP_GLOBAL_QUOTA", true);

        if ( !quota_authorization(&quota_tmpl, Quotas::VM, att_quota, att_quota.resp_msg))
        {
            att.resp_msg = att_quota.resp_msg;
            return Request::AUTHORIZATION;
        }

        quota_tmpl.replace("CLUSTER_ID", c_cluster_id);
        quota_rollback(&quota_tmpl, Quotas::VM, att_quota);
    }

    // ------------------------------------------------------------------------
    // Add a new history record and update volatile DISK attributes
    // ------------------------------------------------------------------------

    // Final native-owned CPU observation/expiry and original caller authority
    // follow ordinary compatibility checks, immediately before VM/history
    // publication. No caller can set this server-only explicit move nonce.
    if(!att.explicit_move_nonce.empty()&&
       !one_drs_move::dispatch_vm(*vm,hid,live,att,att.resp_msg,true))return Request::ACTION;

    set_volatile_disk_info(vm.get(), ds_id);

    if (!att.checked_plan_generation.empty())
    {
        att.checked_migrate_action = live ? VMActions::LIVE_MIGRATE_ACTION :
            poweroff == 1 ? VMActions::POFF_MIGRATE_ACTION :
            poweroff == 2 ? VMActions::POFF_HARD_MIGRATE_ACTION : VMActions::MIGRATE_ACTION;
    }

    //add_history call will also update the vm
    if (add_history(vm.get(),
                    hid,
                    cluster_id,
                    hostname,
                    vmm_mad,
                    tm_mad,
                    ds_id,
                    enforce,
                    att) != 0)
    {
        vm.reset();

        // quota rollback
        if (c_cluster_id != cluster_id)
        {
            Quotas::vm_add(vm_perms.uid, vm_perms.gid, &quota_tmpl);

            Quotas::vm_del(vm_perms.uid, vm_perms.gid, &quota_tmpl);
        }

        return Request::INTERNAL;
    }

    // ------------------------------------------------------------------------
    // Migrate the VM
    // ------------------------------------------------------------------------
    DispatchManager* dm = nd.get_dm();
    placement_group.reset();

    if (live && (vm->get_lcm_state() == VirtualMachine::RUNNING ||
                 vm->get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING))
    {
        rc = dm->live_migrate(vm.get(), att);
    }
    else
    {
        rc = dm->migrate(vm.get(), poweroff, att);
    }

    if (rc != 0)
    {
        vm.reset();

        // Cluster quota rollback
        if (c_cluster_id != cluster_id)
        {
            Quotas::vm_add(vm_perms.uid, vm_perms.gid, &quota_tmpl);

            Quotas::vm_del(vm_perms.uid, vm_perms.gid, &quota_tmpl);
        }

        return Request::INTERNAL;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_save_as(int vid,
                                                   int disk_id,
                                                   const std::string& img_name,
                                                   const std::string& img_type,
                                                   int snap_id,
                                                   int& image_id,
                                                   RequestAttributes& att)
{
    att.set_auth_op(VMActions::DISK_SAVEAS_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "disk_save_as", att.resp_msg)) return Request::ACTION;

    Nebula& nd = Nebula::instance();

    ImagePool *     ipool  = nd.get_ipool();
    DatastorePool * dspool = nd.get_dspool();

    int iid_orig;

    string         ds_data;
    PoolObjectAuth ds_perms;
    long long      avail;
    bool           ds_check;

    string ds_mad;
    string tm_mad;

    string target;
    string dev_prefix;

    int       ds_id;
    string    ds_name;
    long long size;

    string iname_orig;
    string iuname_orig;

    Image::ImageType type;
    Image::DiskType  ds_disk_type;

    unique_ptr<ImageTemplate> itemplate;
    Template        img_usage;

    int    rc;
    Request::ErrorCode ec;

    att.resp_id = vid;

    // -------------------------------------------------------------------------
    // Prepare and check the VM/DISK to be saved as
    // -------------------------------------------------------------------------
    if ( auto vm = vmpool->get(vid) )
    {
        if (memory_encryption::lifecycle_unqualified(*vm, "disk export", att.resp_msg))
        {
            return Request::ACTION;
        }

        if (vm->set_saveas_state() != 0)
        {
            att.resp_msg = "VM has to be RUNNING, POWEROFF or SUSPENDED to save disks.";

            return Request::INTERNAL;
        }

        rc = vm->set_saveas_disk(disk_id, snap_id, iid_orig, size, att.resp_msg);

        if (rc == -1)
        {
            vm->clear_saveas_state();
            vm->clear_saveas_disk();

            att.resp_msg ="Cannot use DISK. " + att.resp_msg;

            return Request::INTERNAL;
        }

        vmpool->update(vm.get());
    }
    else
    {
        return Request::NO_EXISTS;
    }

    // -------------------------------------------------------------------------
    // Get the data of the Image to be saved
    // -------------------------------------------------------------------------
    if ( auto img = ipool->get_ro(iid_orig) )
    {
        ds_id   = img->get_ds_id();
        ds_name = img->get_ds_name();

        type = img->get_type();

        iname_orig  = img->get_name();
        iuname_orig = img->get_uname();

        img->get_template_attribute("TARGET", target);
        img->get_template_attribute("DEV_PREFIX", dev_prefix);
    }
    else
    {
        goto error_image;
    }

    switch (type)
    {
        case Image::OS:
        case Image::DATABLOCK:
        case Image::CDROM:
            break;

        case Image::KERNEL:
        case Image::RAMDISK:
        case Image::CONTEXT:
        case Image::BACKUP:
        case Image::FILESYSTEM:
            goto error_image_type;
    }

    // -------------------------------------------------------------------------
    // Get the data of the DataStore for the new image & size
    // -------------------------------------------------------------------------
    if ( auto ds = dspool->get_ro(ds_id) )
    {
        ds->get_permissions(ds_perms);
        ds->to_xml(ds_data);

        ds_check     = ds->get_avail_mb(avail);
        ds_disk_type = ds->get_disk_type();
        ds_mad       = ds->get_ds_mad();
        tm_mad       = ds->get_tm_mad();
    }
    else
    {
        goto error_ds;
    }


    if (ds_check && (size > avail))
    {
        goto error_size;
    }

    // -------------------------------------------------------------------------
    // Create a template for the new Image
    // -------------------------------------------------------------------------
    itemplate = make_unique<ImageTemplate>();

    itemplate->add("NAME", img_name);
    itemplate->add("SIZE", size);

    itemplate->add("SAVED_IMAGE_ID", iid_orig);
    itemplate->add("SAVED_DISK_ID", disk_id);
    itemplate->add("SAVED_VM_ID", vid);
    itemplate->set_saving();

    if (img_type.empty())
    {
        itemplate->add("TYPE", Image::type_to_str(type));
    }
    else
    {
        itemplate->add("TYPE", img_type);
    }

    if (!target.empty())
    {
        itemplate->add("TARGET", target);
    }

    if (!dev_prefix.empty())
    {
        itemplate->add("DEV_PREFIX", dev_prefix);
    }

    Image::test_set_persistent(itemplate.get(), att.uid, att.gid, false);

    img_usage.add("SIZE",      size);
    img_usage.add("DATASTORE", ds_id);

    // -------------------------------------------------------------------------
    // Authorize the operation & check quotas
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::DISK_SAVEAS_ACTION);

    ec = vm_authorization(vid, itemplate.get(), 0, att, 0, &ds_perms, 0);

    if (ec != Request::SUCCESS)
    {
        goto error_auth;
    }

    if ( !quota_authorization(&img_usage, Quotas::DATASTORE, att, att.resp_msg) )
    {
        ec = Request::AUTHORIZATION;
        goto error_auth;
    }

    // -------------------------------------------------------------------------
    // Create the image
    // -------------------------------------------------------------------------
    rc = ipool->allocate(att.uid,
                         att.gid,
                         att.uname,
                         att.gname,
                         att.umask,
                         std::move(itemplate),
                         ds_id,
                         ds_name,
                         ds_disk_type,
                         ds_data,
                         Datastore::IMAGE_DS,
                         ds_mad,
                         tm_mad,
                         "",
                         -1,
                         &image_id,
                         att.resp_msg);
    if (rc < 0)
    {
        goto error_allocate;
    }

    if ( auto ds = dspool->get(ds_id) )
    {
        ds->add_image(image_id);

        dspool->update(ds.get());
    }
    else
    {
        goto error_ds_removed;
    }

    return Request::SUCCESS;

error_image:
    att.resp_obj = PoolObjectSQL::IMAGE;
    att.resp_id  = iid_orig;
    ec = Request::NO_EXISTS;
    goto error_common;

error_image_type:
    att.resp_msg = "Cannot save an image of type " + Image::type_to_str(type);
    ec = Request::INTERNAL;
    goto error_common;

error_ds:
error_ds_removed:
    att.resp_obj = PoolObjectSQL::DATASTORE;
    att.resp_id  = ds_id;
    ec = Request::NO_EXISTS;
    goto error_common;

error_size:
    att.resp_msg = "Not enough space in datastore";
    ec = Request::ACTION;
    goto error_common;

error_auth:
    goto error_common;

error_allocate:
    att.resp_obj = PoolObjectSQL::IMAGE;
    quota_rollback(&img_usage, Quotas::DATASTORE, att);
    ec = Request::ALLOCATE;
    goto error_common;

error_common:
    if (auto vm = vmpool->get(vid))
    {
        vm->clear_saveas_state();

        vm->clear_saveas_disk();

        vmpool->update(vm.get());
    }

    return ec;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_snapshot_create(int vid,
                                                           int disk_id,
                                                           const std::string& name,
                                                           int& snap_id,
                                                           RequestAttributes& att)
{
    att.set_auth_op(VMActions::DISK_SNAPSHOT_CREATE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "disk_snapshot_create", att.resp_msg)) return Request::ACTION;

    PoolObjectAuth vm_perms;

    VirtualMachineDisk* disk;

    Template ds_deltas;
    Template vm_deltas;

    // ------------------------------------------------------------------------
    // Check request consistency (VM & disk exists, no volatile)
    // ------------------------------------------------------------------------
    bool img_ds_quota, vm_ds_quota;
    int img_id = -1;

    if (auto vm = vmpool->get_ro(vid))
    {
        auto vm_bck = vm->backups();

        if ( vm_bck.configured() && vm_bck.mode() == Backups::INCREMENT )
        {
            att.resp_msg = "Action \"disk-snapshot-create\" is not compatible with "
                           "incremental backups";

            return Request::ACTION;
        }

        disk = vm->get_disk(disk_id);

        if (disk == nullptr)
        {
            att.resp_msg = "VM disk does not exist";

            return Request::ACTION;
        }

        if (!disk->snapshot_support())
        {
            att.resp_msg = "Cannot make snapshots on disks of type: " +
                           disk->vector_value("TYPE");

            return Request::ACTION;
        }

        /* ---------------------------------------------------------------------- */
        /*  Get disk information and quota usage deltas                           */
        /* ---------------------------------------------------------------------- */
        long long ssize;
        disk->vector_value("SIZE", ssize);

        // Snapshot accounts as another disk of same size
        disk->resize_quotas(ssize, ds_deltas, vm_deltas, img_ds_quota, vm_ds_quota);

        if (vm->hasHistory() && !vm_deltas.empty())
        {
            vm_deltas.add("CLUSTER_ID", vm->get_cid());
        }

        disk->vector_value("IMAGE_ID", img_id);

        vm->get_permissions(vm_perms);
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    /* ---------- Authorization and quota update requests ---------------------- */
    att.set_auth_op(VMActions::DISK_SNAPSHOT_CREATE_ACTION);

    PoolObjectAuth img_perms;

    if (img_ds_quota)
    {
        ImagePool* ipool = Nebula::instance().get_ipool();

        if ( auto img = ipool->get_ro(img_id) )
        {
            img->get_permissions(img_perms);
        }
        else
        {
            att.resp_obj = PoolObjectSQL::IMAGE;
            att.resp_id  = img_id;

            return Request::NO_EXISTS;
        }

        auto auth = vm_authorization(vid, 0, 0, att, 0, 0, &img_perms);

        if ( auth != Request::SUCCESS )
        {
            return auth;
        }
    }
    else
    {
        auto auth = vm_authorization(vid, 0, 0, att, 0, 0, 0);

        if ( auth != Request::SUCCESS )
        {
            return auth;
        }
    }

    RequestAttributes vm_att_quota  = RequestAttributes(vm_perms.uid,
                                                        vm_perms.gid, att);
    RequestAttributes img_att_quota = RequestAttributes(img_perms.uid,
                                                        img_perms.gid, att);

    /* ---------------------------------------------------------------------- */
    /*  Check quotas for the new size in image/system datastoress             */
    /* ---------------------------------------------------------------------- */
    if ( img_ds_quota &&
         !quota_authorization(&ds_deltas, Quotas::DATASTORE, img_att_quota, att.resp_msg) )
    {
        return Request::AUTHORIZATION;
    }

    if ( vm_ds_quota &&
         !quota_authorization(&ds_deltas, Quotas::DATASTORE, vm_att_quota, att.resp_msg) )
    {
        if ( img_ds_quota )
        {
            quota_rollback(&ds_deltas, Quotas::DATASTORE, img_att_quota);
        }

        return Request::AUTHORIZATION;
    }

    if ( !vm_deltas.empty() )
    {
        if (!quota_authorization(&vm_deltas, Quotas::VM, vm_att_quota, att.resp_msg, true))
        {
            if ( img_ds_quota )
            {
                quota_rollback(&ds_deltas, Quotas::DATASTORE, img_att_quota);
            }

            if ( vm_ds_quota )
            {
                quota_rollback(&ds_deltas, Quotas::DATASTORE, vm_att_quota);
            }

            return Request::AUTHORIZATION;
        }
    }

    // ------------------------------------------------------------------------
    // Do the snapshot
    // ------------------------------------------------------------------------
    auto dm = Nebula::instance().get_dm();
    int rc = dm->disk_snapshot_create(vid, disk_id, name, snap_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        if ( img_ds_quota )
        {
            quota_rollback(&ds_deltas, Quotas::DATASTORE, img_att_quota);
        }

        if ( vm_ds_quota )
        {
            quota_rollback(&ds_deltas, Quotas::DATASTORE, vm_att_quota);
        }

        if ( !vm_deltas.empty() )
        {
            quota_rollback(&vm_deltas, Quotas::VM, vm_att_quota);
        }

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_snapshot_delete(int vid,
                                                           int disk_id,
                                                           int snap_id,
                                                           RequestAttributes& att)
{
    att.set_auth_op(VMActions::DISK_SNAPSHOT_DELETE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "disk_snapshot_delete", att.resp_msg)) return Request::ACTION;

    Nebula& nd = Nebula::instance();

    const VirtualMachineDisk * disk;

    bool persistent;
    int img_id = -1;

    if (auto vm = vmpool->get_ro(vid))
    {
        disk = vm->get_disk(disk_id);

        if (disk == nullptr)
        {
            att.resp_msg = "VM disk does not exist";

            return Request::ACTION;
        }

        if (!disk->snapshot_support())
        {
            att.resp_msg = "Snapshots are not supported on disks of type: " +
                           disk->vector_value("TYPE");

            return Request::ACTION;
        }

        persistent = disk->is_persistent();

        disk->vector_value("IMAGE_ID", img_id);
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    // Authorize the request
    att.set_auth_op(VMActions::DISK_SNAPSHOT_DELETE_ACTION);

    if (persistent)
    {
        PoolObjectAuth img_perms;

        auto ipool = nd.get_ipool();
        auto img = ipool->get_ro(img_id);

        if (img == nullptr)
        {
            att.resp_obj = PoolObjectSQL::IMAGE;
            att.resp_id  = img_id;

            return Request::NO_EXISTS;
        }

        img->get_permissions(img_perms);

        auto auth = vm_authorization(vid, 0, 0, att, 0, 0, &img_perms);

        if (auth != Request::SUCCESS)
        {
            return auth;
        }
    }
    else
    {
        auto auth = vm_authorization(vid, 0, 0, att, 0, 0, 0);

        if (auth != Request::SUCCESS)
        {
            return auth;
        }
    }

    auto dm = nd.get_dm();

    int rc = dm->disk_snapshot_delete(vid, disk_id, snap_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_snapshot_revert(int vid,
                                                           int disk_id,
                                                           int snap_id,
                                                           RequestAttributes& att)
{
    att.set_auth_op(VMActions::DISK_SNAPSHOT_REVERT_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "disk_snapshot_revert", att.resp_msg)) return Request::ACTION;

    const VirtualMachineDisk * disk;

    if (auto vm = vmpool->get_ro(vid))
    {
        disk = vm->get_disk(disk_id);

        if (disk == nullptr)
        {
            att.resp_msg = "VM disk does not exist";

            return Request::ACTION;
        }

        if (!disk->snapshot_support())
        {
            att.resp_msg = "Snapshots are not supported on disks of type: " +
                           disk->vector_value("TYPE");

            return Request::ACTION;
        }
    }

    // Authorize the request
    att.set_auth_op(VMActions::DISK_SNAPSHOT_REVERT_ACTION);

    auto auth = vm_authorization(vid, 0, 0, att, 0, 0, 0);

    if (auth != Request::SUCCESS)
    {
        return auth;
    }

    auto dm = Nebula::instance().get_dm();

    int rc = dm->disk_snapshot_revert(vid, disk_id, snap_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_snapshot_rename(int vid,
                                                           int disk_id,
                                                           int snap_id,
                                                           const std::string& new_name,
                                                           RequestAttributes& att)
{
    // Authorize the request
    att.set_auth_op(VMActions::DISK_SNAPSHOT_RENAME_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    auto vm = vmpool->get(vid);
    if ( !vm )
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    const VirtualMachineDisk* disk = vm->get_disk(disk_id);

    if ( !disk )
    {
        att.resp_msg = "VM disk does not exist";

        return Request::ACTION;
    }

    if (!disk->snapshot_support())
    {
        att.resp_msg = "Snapshots are not supported on disks of type: " +
                       disk->vector_value("TYPE");

        return Request::ACTION;
    }

    int rc = vm->rename_disk_snapshot(disk_id, snap_id, new_name, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    vmpool->update(vm.get());

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_attach(int vid,
                                                  const std::string& str_tmpl,
                                                  RequestAttributes& att)
{
    att.set_auth_op(VMActions::DISK_ATTACH_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "disk_attach", att.resp_msg)) return Request::ACTION;

    // -------------------------------------------------------------------------
    // Check if the VM is a Virtual Router
    // -------------------------------------------------------------------------
    if ( auto vm = vmpool->get_ro(vid) )
    {
        if ( !vm->hasHistory() )
        {
            att.resp_msg = "VM is not running in any host";

            return Request::ACTION;
        }

        if (vm->is_vrouter())
        {
            att.resp_msg = "Action is not supported for virtual router VMs";

            return Request::ACTION;
        }
    }
    else
    {
        att.resp_id = vid;
        att.resp_obj = PoolObjectSQL::VM;

        return Request::NO_EXISTS;
    }

    // -------------------------------------------------------------------------
    // Parse disk template
    // -------------------------------------------------------------------------
    PoolObjectAuth vm_perms;

    bool volatile_disk;

    VirtualMachineTemplate  tmpl;

    int rc = tmpl.parse_str_or_xml(str_tmpl, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::INTERNAL;
    }

    VirtualMachineTemplate deltas(tmpl);

    // -------------------------------------------------------------------------
    // Authorize the operation & check quotas
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::DISK_ATTACH_ACTION);

    if (auto vm = vmpool->get_ro(vid))
    {
        vm->get_permissions(vm_perms);

        volatile_disk = set_volatile_disk_info(vm->get_ds_id(), tmpl);

        if (vm->hasHistory())
        {
            deltas.add("CLUSTER_ID", vm->get_cid());
        }
    }
    else
    {
        att.resp_id  = vid;
        att.resp_obj = PoolObjectSQL::VM;

        return Request::NO_EXISTS;
    }

    AuthRequest ar(att.uid, att.group_ids);

    ar.add_auth(att.auth_op, vm_perms);

    VirtualMachine::set_auth_request(att.uid, ar, &tmpl, true);

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;
        return Request::AUTHORIZATION;
    }

    if (!att.is_admin())
    {
        string aname;

        if (tmpl.check_restricted(aname))
        {
            att.resp_msg = "DISK includes a restricted attribute " + aname;
            return Request::AUTHORIZATION;
        }
    }

    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    VirtualMachineDisks::extended_info(att.uid, &deltas);

    if (!quota_authorization(&deltas, Quotas::VM, att_quota, att.resp_msg, true))
    {
        att.resp_msg = std::move(att_quota.resp_msg);

        return Request::AUTHORIZATION;
    }

    if (!volatile_disk)
    {
        if ( !quota_authorization(&tmpl, Quotas::IMAGE, att_quota, att.resp_msg) )
        {
            quota_rollback(&deltas, Quotas::VM, att_quota);

            return Request::AUTHORIZATION;
        }
    }

    // Datastore quotas
    vector<unique_ptr<Template>> ds_quotas;

    VirtualMachineDisks::image_ds_quotas(&deltas, ds_quotas);

    if ( !ds_quotas.empty() &&
         !quota_authorization(ds_quotas[0].get(), Quotas::DATASTORE, att_quota, att.resp_msg))
    {
        quota_rollback(&deltas, Quotas::VM, att_quota);

        if (!volatile_disk)
        {
            quota_rollback(&tmpl, Quotas::IMAGE, att_quota);
        }

        return Request::AUTHORIZATION;
    }

    // -------------------------------------------------------------------------
    // Perform the attach
    // -------------------------------------------------------------------------

    auto dm = Nebula::instance().get_dm();

    if ( dm->attach(vid, &tmpl, att, att.resp_msg) != 0 )
    {
        quota_rollback(&deltas, Quotas::VM, att_quota);

        if (!volatile_disk)
        {
            quota_rollback(&tmpl, Quotas::IMAGE, att_quota);
        }

        if (!ds_quotas.empty())
        {
            quota_rollback(ds_quotas[0].get(), Quotas::DATASTORE, att_quota);
        }

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_detach(int vid,
                                                  int disk_id,
                                                  RequestAttributes& att)
{
    att.set_auth_op(VMActions::DISK_DETACH_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "disk_detach", att.resp_msg)) return Request::ACTION;

    // -------------------------------------------------------------------------
    // Authorize the operation
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::DISK_DETACH_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    if ( auto vm = vmpool->get_ro(vid) )
    {
        if (vm->is_vrouter())
        {
            att.resp_msg = "Action is not supported for virtual router VMs";

            return Request::ACTION;
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    const VirtualMachineDisk * disk;

    if (auto vm = vmpool->get_ro(vid))
    {
        disk = vm->get_disk(disk_id);

        if (disk == nullptr)
        {
            att.resp_msg = "VM disk does not exist";

            return Request::ACTION;
        }
    }

    auto dm = Nebula::instance().get_dm();

    int rc = dm->detach(vid, disk_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::disk_resize(int vid,
                                                  int disk_id,
                                                  const string& size_str,
                                                  RequestAttributes& att)
{
    att.set_auth_op(VMActions::DISK_RESIZE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "disk_resize", att.resp_msg)) return Request::ACTION;

    Nebula& nd = Nebula::instance();

    Template ds_deltas;
    Template vm_deltas;

    PoolObjectAuth   vm_perms;

    long long size, current_size;

    // ------------------------------------------------------------------------
    // Check request consistency (VM & disk exists, size, and no snapshots)
    // ------------------------------------------------------------------------
    if ( !one_util::str_cast(size_str, size) )
    {
        att.resp_msg = "Disk SIZE is not a valid integer";

        return Request::ACTION;
    }

    // -------------------------------------------------------------------------
    // Authorize the operation
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::DISK_RESIZE_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    bool img_ds_quota, vm_ds_quota;
    int img_id = -1;

    if ( auto vm = vmpool->get(vid) )
    {
        VirtualMachineDisk * disk = vm->get_disk(disk_id);

        if ( !disk)
        {
            att.resp_msg = "VM disk does not exist";

            return Request::ACTION;
        }

        disk->vector_value("SIZE", current_size);

        if ( size <= current_size )
        {
            att.resp_msg = "New disk size has to be greater than current one";

            return Request::ACTION;
        }

        /* ------------- Get information about the disk and image --------------- */
        disk->resize_quotas(size - current_size, ds_deltas, vm_deltas, img_ds_quota, vm_ds_quota);

        if (vm->hasHistory() && !vm_deltas.empty())
        {
            vm_deltas.add("CLUSTER_ID", vm->get_cid());
        }

        disk->vector_value("IMAGE_ID", img_id);

        vm->get_permissions(vm_perms);
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    /* ---------------------------------------------------------------------- */
    /*  Authorize the request for VM and IMAGE for persistent disks           */
    /* ---------------------------------------------------------------------- */
    PoolObjectAuth img_perms;

    if ( img_ds_quota )
    {
        if ( img_id != -1 )
        {
            auto ipool = nd.get_ipool();
            auto img = ipool->get_ro(img_id);

            if (img == nullptr)
            {
                att.resp_obj = PoolObjectSQL::IMAGE;
                att.resp_id  = img_id;

                return Request::NO_EXISTS;
            }

            img->get_permissions(img_perms);
        }

        if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, &img_perms); ec != Request::SUCCESS )
        {
            return ec;
        }
    }

    RequestAttributes img_att_quota = RequestAttributes(img_perms.uid,
                                                        img_perms.gid, att);
    RequestAttributes vm_att_quota  = RequestAttributes(vm_perms.uid,
                                                        vm_perms.gid, att);

    /* ---------------------------------------------------------------------- */
    /*  Check quotas for the new size in image/system datastoress             */
    /* ---------------------------------------------------------------------- */

    if ( img_ds_quota &&
         !quota_authorization(&ds_deltas, Quotas::DATASTORE, img_att_quota, att.resp_msg))
    {
        return Request::AUTHORIZATION;
    }

    if ( vm_ds_quota &&
         !quota_authorization(&ds_deltas, Quotas::DATASTORE, vm_att_quota, att.resp_msg))
    {
        if ( img_ds_quota )
        {
            quota_rollback(&ds_deltas, Quotas::DATASTORE, img_att_quota);
        }

        return Request::AUTHORIZATION;
    }

    if ( !vm_deltas.empty() )
    {
        if (!quota_authorization(&vm_deltas, Quotas::VM, vm_att_quota, vm_att_quota.resp_msg, true))
        {
            if ( img_ds_quota )
            {
                quota_rollback(&ds_deltas, Quotas::DATASTORE, img_att_quota);
            }

            if ( vm_ds_quota )
            {
                quota_rollback(&ds_deltas, Quotas::DATASTORE, vm_att_quota);
            }

            return Request::AUTHORIZATION;
        }
    }

    // ------------------------------------------------------------------------
    // Resize the disk
    // ------------------------------------------------------------------------
    auto dm = nd.get_dm();

    int rc = dm->disk_resize(vid, disk_id, size, att, att.resp_msg);

    if ( rc != 0 )
    {
        if ( img_ds_quota )
        {
            quota_rollback(&ds_deltas, Quotas::DATASTORE, img_att_quota);
        }

        if ( vm_ds_quota )
        {
            quota_rollback(&ds_deltas, Quotas::DATASTORE, vm_att_quota);
        }

        if ( !vm_deltas.empty() )
        {
            quota_rollback(&vm_deltas, Quotas::VM, vm_att_quota);
        }

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::confidential_attach_nic(int vid, int network_id,
        const std::string& binding, const std::string& identity, const std::string& settlement,
        const std::string& issued, const std::string& expires, const std::string& signature,
        RequestAttributes& att)
{
    if (att.uid!=0 || network_id<0)
        return Request::AUTHORIZATION;
    confidential_network::AttachGrant grant{network_id,binding,identity,settlement,issued,expires,signature};
    if (!confidential_network::signature(vid,grant))
        return Request::AUTHORIZATION;
    // No caller-controlled device template. Native IPAM assigns the lease.
    VirtualMachineTemplate tmpl;
    if (tmpl.parse_str_or_xml("NIC=[NETWORK_ID=\""+std::to_string(network_id)+"\",MODEL=\"virtio\"]",att.resp_msg)!=0)
        return Request::ACTION;
    return nic_attach(vid,tmpl,att,&grant);
}

Request::ErrorCode VirtualMachineAPI::nic_attach(int vid,
                                                 VirtualMachineTemplate& tmpl,
                                                 RequestAttributes& att,
                                                 const confidential_network::AttachGrant* grant)
{
    att.set_auth_op(VMActions::NIC_ATTACH_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "nic_attach", att.resp_msg)) return Request::ACTION;

    Nebula& nd = Nebula::instance();

    HostPool* hpool = nd.get_hpool();

    PoolObjectAuth vm_perms;

    int hid = -1;
    int cid = -1;

    bool running_quota;

    // -------------------------------------------------------------------------
    // Authorize the operation, restricted attributes & check quotas
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::NIC_ATTACH_ACTION);

    VectorAttribute * pci = tmpl.get("PCI");

    if ( pci && pci->vector_value("TYPE") != "NIC" )
    {
        att.resp_msg = "PCI device is not of type NIC";

        return Request::ACTION;
    }

    if (auto vm = vmpool->get_ro(vid))
    {
        if ((vm->has_confidential_recovery_marker() && (!grant || att.uid!=0 || !confidential_network::initial(*vm,*grant))) ||
            (!vm->has_confidential_recovery_marker() && grant))
        {
            att.resp_msg = "Protected recovery NIC mutation requires its original network authority";
            return Request::ACTION;
        }
        vm->get_permissions(vm_perms);

        running_quota = vm->is_running_quota();

        if (vm->hasHistory())
        {
            hid = vm->get_hid();
            cid = vm->get_cid();
        }

        if (pci != nullptr && vm->check_pci_attributes(pci,  att.resp_msg) != 0)
        {
            return Request::ACTION;
        }
    }
    else
    {
        att.resp_id  = vid;
        att.resp_obj = PoolObjectSQL::VM;

        return Request::NO_EXISTS;
    }

    AuthRequest ar(att.uid, att.group_ids);

    ar.add_auth(att.auth_op, vm_perms);

    VirtualMachine::set_auth_request(att.uid, ar, &tmpl, true);

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;

        return Request::AUTHORIZATION;
    }

    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    if (!att.is_admin())
    {
        string aname;

        if (tmpl.check_restricted(aname))
        {
            att.resp_msg = "NIC includes a restricted attribute " + aname;

            return Request::AUTHORIZATION;
        }
    }

    if ( !quota_authorization(&tmpl, Quotas::NETWORK, att_quota, att.resp_msg) )
    {
        return Request::AUTHORIZATION;
    }

    Template quota_tmpl;

    if (pci)
    {
        quota_tmpl.add("CLUSTER_ID", cid);
        quota_tmpl.add("PCI_NIC", 1);

        if (running_quota)
        {
            quota_tmpl.add("RUNNING_PCI_NIC", 1);
        }

        if (!quota_authorization(&quota_tmpl, Quotas::VM, att_quota, att.resp_msg))
        {
            quota_rollback(&tmpl, Quotas::NETWORK, att_quota);

            return Request::AUTHORIZATION;
        }
    }

    // -------------------------------------------------------------------------
    // PCI test and set
    // -------------------------------------------------------------------------
    HostShareCapacity sr;

    if ( pci != nullptr && hid != -1 )
    {
        sr.vmid = vid;
        sr.pci.push_back(pci);

        auto host = hpool->get(hid);

        if ( !host )
        {
            att.resp_id  = vid;
            att.resp_obj = PoolObjectSQL::HOST;

            quota_rollback(&tmpl, Quotas::NETWORK, att_quota);

            if (!quota_tmpl.empty())
            {
                quota_rollback(&quota_tmpl, Quotas::VM, att_quota);
            }

            return Request::NO_EXISTS;
        }

        if (!host->add_pci(sr))
        {
            att.resp_msg = "Cannot assign PCI device in host. Check address "
                           "and free devices";

            quota_rollback(&tmpl, Quotas::NETWORK, att_quota);

            if (!quota_tmpl.empty())
            {
                quota_rollback(&quota_tmpl, Quotas::VM, att_quota);
            }

            return Request::ACTION;
        }

        hpool->update(host.get());
    }

    // -------------------------------------------------------------------------
    // Perform the attach
    // -------------------------------------------------------------------------
    auto dm = nd.get_dm();

    int rc = dm->attach_nic(vid, &tmpl, att, att.resp_msg, grant);

    // A protected native lease/claim may already exist. An uncertain
    // result is not permission to release its quota or retry attachment.
    if (grant && rc == -3)
        return Request::ACTION;

    if ( rc != 0 )
    {
        quota_rollback(&tmpl, Quotas::NETWORK, att_quota);

        if ( pci != nullptr && hid != -1 )
        {
            if (auto host = hpool->get(hid))
            {
                host->del_pci(sr);
                hpool->update(host.get());
            }
        }

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::nic_attach(int vid,
                                                 const std::string& str_tmpl,
                                                 RequestAttributes& att)
{
    att.set_auth_op(VMActions::NIC_ATTACH_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "nic_attach", att.resp_msg)) return Request::ACTION;

    VirtualMachineTemplate  tmpl;

    // -------------------------------------------------------------------------
    // Check if the VM is a Virtual Router
    // -------------------------------------------------------------------------
    if (auto vm = vmpool->get_ro(vid))
    {
        if (vm->is_vrouter())
        {
            att.resp_msg = "Action is not supported for virtual router VMs";

            return Request::ACTION;
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    // -------------------------------------------------------------------------
    // Parse NIC template
    // -------------------------------------------------------------------------
    int rc = tmpl.parse_str_or_xml(str_tmpl, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::INTERNAL;
    }

    return nic_attach(vid, tmpl, att);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::nic_detach_helper(int vid,
                                                        int nic_id,
                                                        RequestAttributes& att)
{
    // -------------------------------------------------------------------------
    // Authorize the operation
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::NIC_DETACH_ACTION);

    if ( auto ec = basic_authorization(vid, att); ec != Request::SUCCESS)
    {
        return ec;
    }

    // -------------------------------------------------------------------------
    // Perform the detach
    // -------------------------------------------------------------------------
    auto dm = Nebula::instance().get_dm();

    if ( dm->detach_nic(vid, nic_id, att, att.resp_msg) != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::nic_detach(int vid,
                                                 int nic_id,
                                                 RequestAttributes& att)
{
    att.set_auth_op(VMActions::NIC_DETACH_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "nic_detach", att.resp_msg)) return Request::ACTION;

    // -------------------------------------------------------------------------
    // Authorize the operation
    // -------------------------------------------------------------------------
    if (auto vm = vmpool->get_ro(vid))
    {
        // Check if the VM is a Virtual Router
        if (vm->is_vrouter())
        {
            att.resp_msg = "Action is not supported for virtual router VMs";

            return Request::ACTION;
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    return nic_detach_helper(vid, nic_id, att);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::nic_update(int vid,
                                                 int nic_id,
                                                 const std::string& str_tmpl,
                                                 int append,
                                                 RequestAttributes& att)
{
    att.set_auth_op(VMActions::NIC_UPDATE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "nic_update", att.resp_msg)) return Request::ACTION;

    VirtualMachineTemplate tmpl;
    PoolObjectAuth vm_perms;

    // -------------------------------------------------------------------------
    // Check if the VM is a Virtual Router
    // -------------------------------------------------------------------------
    if (auto vm = vmpool->get(vid))
    {
        if (vm->has_confidential_recovery_marker())
        {
            att.resp_msg = "Protected recovery NIC mutation requires its original network authority";
            return Request::ACTION;
        }
        if (vm->is_vrouter())
        {
            att.resp_msg = "Action is not supported for virtual router VMs";

            return Request::ACTION;
        }

        vm->get_permissions(vm_perms);

        auto nic = vm->get_nic(nic_id);

        if (!nic)
        {
            att.resp_msg = "VM " + to_string(vid) + ": NIC " + to_string(nic_id) +
                           " does not exists";

            return Request::ACTION;
        }

        if (nic->is_alias())
        {
            att.resp_msg = "Action not supported for NIC_ALIAS";

            return Request::ACTION;
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    // -------------------------------------------------------------------------
    // Parse NIC template
    // -------------------------------------------------------------------------
    int rc = tmpl.parse_str_or_xml(str_tmpl, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::INTERNAL;
    }

    // -------------------------------------------------------------------------
    // Authorize the operation, restricted attributes & check quotas
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::NIC_UPDATE_ACTION);

    AuthRequest ar(att.uid, att.group_ids);

    ar.add_auth(att.auth_op, vm_perms);

    VirtualMachine::set_auth_request(att.uid, ar, &tmpl, true);

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;

        return Request::AUTHORIZATION;
    }

    if (!att.is_admin())
    {
        string aname;

        if (tmpl.check_restricted(aname))
        {
            att.resp_msg = "NIC includes a restricted attribute " + aname;

            return Request::AUTHORIZATION;
        }
    }

    // -------------------------------------------------------------------------
    // Perform the update
    // -------------------------------------------------------------------------
    auto dm = Nebula::instance().get_dm();

    rc = dm->update_nic(vid, nic_id, &tmpl, append, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::sg_attach(int vid,
                                                int nic_id,
                                                int sg_id,
                                                RequestAttributes& att)
{
    unique_ptr<VirtualMachineNic> nic_tmpl;

    PoolObjectAuth vm_perms;

    // Get VM attributes to authorize operation
    att.set_auth_op(VMActions::SG_ATTACH_ACTION);

    if (auto vm = vmpool->get_ro(vid))
    {
        // Check if we can add the SG
        auto nic = vm->get_nic(nic_id);

        if (!nic)
        {
            ostringstream oss;
            oss << "VM " << vid << " doesn't have NIC id " << nic_id;
            att.resp_msg = oss.str();

            return Request::INTERNAL;
        }

        // Copy VM attributes
        nic_tmpl.reset(new VirtualMachineNic(nic->vector_attribute()->clone(), nic_id));
        nic_tmpl->add_security_group(sg_id);

        vm->get_permissions(vm_perms);
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    // Authorize the operation
    AuthRequest ar(att.uid, att.group_ids);

    ar.add_auth(att.auth_op, vm_perms);

    nic_tmpl->authorize(att.uid, &ar, true);

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;

        return Request::AUTHORIZATION;
    }

    auto dm = Nebula::instance().get_dm();

    int rc = dm->attach_sg(vid, nic_id, sg_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::sg_detach(int vid,
                                                int nic_id,
                                                int sg_id,
                                                RequestAttributes& att)
{
    att.set_auth_op(VMActions::SG_DETACH_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    auto dm = Nebula::instance().get_dm();

    auto rc = dm->detach_sg(vid, nic_id, sg_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::snapshot_create(int vid,
                                                      std::string name,
                                                      int& snap_id,
                                                      RequestAttributes& att)
{
    att.set_auth_op(VMActions::SNAPSHOT_CREATE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "snapshot_create", att.resp_msg)) return Request::ACTION;

    PoolObjectAuth   vm_perms;

    int     cid = -1;

    VectorAttribute* snap = nullptr;

    // -------------------------------------------------------------------------
    // Authorize the operation
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::SNAPSHOT_CREATE_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    // Check if the action is supported for imported VMs
    if (auto vm = vmpool->get_ro(vid))
    {
        if (!native_vm_allows_memory_transfer(vm.get()))
        {
            att.resp_msg = "Full VM snapshot is not qualified for this VM encryption or accelerator configuration";
            return Request::ACTION;
        }

        auto vm_bck = vm->backups();

        if ( vm_bck.configured() && vm_bck.mode() == Backups::INCREMENT )
        {
            att.resp_msg = "Action \"snapshot-create\" is not compatible with "
                           "incremental backups";

            return Request::ACTION;
        }

        for (auto *disk : vm->get_disks())
        {
            if (disk->is_filesystem())
            {
                att.resp_msg = "Cannot create snapshot for VM with FILESYSTEM disks";

                return Request::ACTION;
            }
        }

        // get quota deltas
        snap = vm->new_snapshot(name, snap_id);
        snap = snap->clone();

        vm->get_permissions(vm_perms);

        if (vm->hasHistory())
        {
            cid = vm->get_cid();
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    Template quota_tmpl;

    quota_tmpl.add("CLUSTER_ID", cid);
    quota_tmpl.set(snap);

    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    if ( !quota_authorization(&quota_tmpl, Quotas::VM, att_quota, att.resp_msg) )
    {
        return Request::AUTHORIZATION;
    }

    auto dm = Nebula::instance().get_dm();

    int rc = dm->snapshot_create(vid, name, snap_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        quota_rollback(&quota_tmpl, Quotas::VM, att_quota);

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::snapshot_delete(int vid,
                                                      int snap_id,
                                                      RequestAttributes& att)
{
    att.set_auth_op(VMActions::SNAPSHOT_DELETE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "snapshot_delete", att.resp_msg)) return Request::ACTION;

    // -------------------------------------------------------------------------
    // Authorize the operation
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::SNAPSHOT_DELETE_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    auto dm = Nebula::instance().get_dm();

    int rc = dm->snapshot_delete(vid, snap_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::snapshot_revert(int vid,
                                                      int snap_id,
                                                      RequestAttributes& att)
{
    att.set_auth_op(VMActions::SNAPSHOT_REVERT_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "snapshot_revert", att.resp_msg)) return Request::ACTION;

    // -------------------------------------------------------------------------
    // Authorize the operation
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::SNAPSHOT_REVERT_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    if (auto vm = vmpool->get_ro(vid); vm && !native_vm_allows_memory_transfer(vm.get()))
    {
        att.resp_msg = "Full VM snapshot revert is not qualified for this VM encryption or accelerator configuration";
        return Request::ACTION;
    }

    auto dm = Nebula::instance().get_dm();

    int rc = dm->snapshot_revert(vid, snap_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::resize(int vid,
                                             const std::string& str_tmpl,
                                             bool no_overcommit,
                                             RequestAttributes& att)
{
    att.set_auth_op(VMActions::RESIZE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "resize", att.resp_msg)) return Request::ACTION;

    float ncpu, ocpu, dcpu;
    long  nmemory, omemory, dmemory;
    int   nvcpu, ovcpu, dvcpu;
    bool  update_running_quota;

    Template deltas;

    PoolObjectAuth vm_perms;

    VirtualMachineTemplate tmpl;

    if ( !att.is_admin() )
    {
        no_overcommit = true;
    }

    // -------------------------------------------------------------------------
    // Parse template
    // -------------------------------------------------------------------------
    if ( tmpl.parse_str_or_xml(str_tmpl, att.resp_msg) != 0 )
    {
        return Request::INTERNAL;
    }

    /* ---------------------------------------------------------------------- */
    /*  Authorize the operation & restricted attributes                       */
    /* ---------------------------------------------------------------------- */
    att.set_auth_op(VMActions::RESIZE_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    if (!att.is_admin())
    {
        string aname;

        if (tmpl.check_restricted(aname))
        {
            att.resp_msg = "Template includes a restricted attribute " + aname;

            return Request::AUTHORIZATION;
        }
    }

    /* ---------------------------------------------------------------------- */
    /*  Get the resize values                                                 */
    /* ---------------------------------------------------------------------- */

    tmpl.get("CPU", ncpu);
    tmpl.get("VCPU", nvcpu);
    tmpl.get("MEMORY", nmemory);

    if (ncpu < 0)
    {
        att.resp_msg = "CPU must be a positive float or integer value.";

        return Request::INTERNAL;
    }

    if (nmemory < 0)
    {
        att.resp_msg = "MEMORY must be a positive integer value.";

        return Request::INTERNAL;
    }

    if (nvcpu < 0)
    {
        att.resp_msg = "VCPU must be a positive integer value.";

        return Request::INTERNAL;
    }

    /* ---------------------------------------------------------------------- */
    /*  Compute deltas and check quotas                                       */
    /* ---------------------------------------------------------------------- */
    if ( auto vm = vmpool->get_ro(vid) )
    {
        if (vm->driver_request_pending() || vm->capacity_admission_pending())
        {
            att.resp_msg = "Native admission or driver request is unresolved; resizing is refused";
            return Request::ACTION;
        }

        vm->get_permissions(vm_perms);

        vm->get_template_attribute("MEMORY", omemory);
        vm->get_template_attribute("CPU", ocpu);
        vm->get_template_attribute("VCPU", ovcpu);

        if (vm->is_pinned())
        {
            ncpu = nvcpu;
        }

        auto state = vm->get_state();

        if (vm->hasHistory())
        {
            deltas.add("CLUSTER_ID", vm->get_cid());
        }

        update_running_quota = state == VirtualMachine::PENDING ||
                               state == VirtualMachine::HOLD || (state == VirtualMachine::ACTIVE &&
                                                                 vm->get_lcm_state() == VirtualMachine::RUNNING);
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    if (nmemory == 0)
    {
        nmemory = omemory;
    }

    if (ncpu == 0)
    {
        ncpu = ocpu;
    }

    if (nvcpu == 0)
    {
        nvcpu = ovcpu;
    }

    dcpu    = ncpu - ocpu;
    dvcpu   = nvcpu - ovcpu;
    dmemory = nmemory - omemory;

    deltas.add("MEMORY", dmemory);
    deltas.add("CPU", dcpu);
    deltas.add("VCPU", dvcpu);

    if (update_running_quota)
    {
        deltas.add("RUNNING_MEMORY", dmemory);
        deltas.add("RUNNING_CPU", dcpu);
        deltas.add("RUNNING_VCPU", dvcpu);
    }

    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    if (!quota_authorization(&deltas, Quotas::VM, att_quota, att.resp_msg, true))
    {
        return Request::AUTHORIZATION;
    }

    RequestAttributes att_rollback(vm_perms.uid, vm_perms.gid, att);

    auto dm = Nebula::instance().get_dm();

    if ( dm->resize(vid, ncpu, nvcpu, nmemory, no_overcommit, att, att.resp_msg) == -1 )
    {
        quota_rollback(&deltas, Quotas::VM, att_rollback);

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::update_conf(int vid,
                                                  const std::string& str_tmpl,
                                                  int update_type,
                                                  RequestAttributes& att)
{
    att.set_auth_op(VMActions::UPDATECONF_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "update_conf", att.resp_msg)) return Request::ACTION;

    if ( update_type < 0 || update_type > 1 )
    {
        att.resp_msg = "Wrong update type";

        return Request::RPC_API;
    }

    VirtualMachineTemplate tmpl;

    // -------------------------------------------------------------------------
    // Parse template
    // -------------------------------------------------------------------------
    int rc = tmpl.parse_str_or_xml(str_tmpl, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::INTERNAL;
    }

    if (memory_encryption::has_encryption_attribute(tmpl))
    {
        att.resp_msg = "MEMORY_ENCRYPTION is immutable native VM configuration";
        return Request::ACTION;
    }

    auto uc_tmpl = tmpl.get_updateconf_template();

    /* ---------------------------------------------------------------------- */
    /*  Authorize the operation & restricted attributes                       */
    /* ---------------------------------------------------------------------- */
    att.set_auth_op(VMActions::UPDATECONF_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    /* ---------------------------------------------------------------------- */
    /* Update VirtualMachine Configuration                                    */
    /* ---------------------------------------------------------------------- */
    auto vm = vmpool->get(vid);

    if ( !vm )
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }
    if (vm->has_confidential_recovery_marker())
    {
        att.resp_msg = "Protected recovery native configuration is immutable";
        return Request::ACTION;
    }


    if (vm->driver_request_pending() || vm->capacity_admission_pending())
    {
        att.resp_msg = "Native admission or driver request is unresolved; wait for completion or reconcile before changing this VM";
        return Request::ACTION;
    }

    if ( !att.is_admin() )
    {
        string aname;

        if ( vm->check_restricted(aname, uc_tmpl.get(), true) )
        {
            att.resp_msg = "Template includes a restricted attribute " + aname;

            return Request::AUTHORIZATION;
        }
    }

    rc = vm->updateconf(uc_tmpl.get(), att.resp_msg, update_type == 1);

    // rc = -1 (error), 0 (context changed), 1 (no context change)
    if ( rc == -1 )
    {
        return Request::INTERNAL;
    }

    /* ---------------------------------------------------------------------- */
    /* Update PORT if a new GRAPHICS section has been added & VM is deployed. */
    /* ---------------------------------------------------------------------- */
    VectorAttribute * graphics = vm->get_template_attribute("GRAPHICS");

    unsigned int port;

    VirtualMachine::VmState  state     = vm->get_state();
    VirtualMachine::LcmState lcm_state = vm->get_lcm_state();

    if (graphics != nullptr && graphics->vector_value("PORT", port) == -1 &&
        (state == VirtualMachine::ACTIVE || state == VirtualMachine::POWEROFF ||
         state == VirtualMachine::SUSPENDED))
    {
        ClusterPool * cpool = Nebula::instance().get_clpool();

        rc = cpool->get_vnc_port(vm->get_cid(), vm->get_oid(), port);

        if ( rc != 0 )
        {
            att.resp_msg = "No free VNC ports available in the cluster";

            return Request::INTERNAL;
        }

        graphics->replace("PORT", port);
    }

    vmpool->update(vm.get());

    // Apply the change for running VM
    if (state == VirtualMachine::VmState::ACTIVE &&
        lcm_state == VirtualMachine::LcmState::RUNNING && rc == 0)
    {
        auto dm = Nebula::instance().get_dm();

        if (dm->live_updateconf(std::move(vm), att, att.resp_msg) != 0)
        {
            return Request::INTERNAL;
        }
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::confidential_terminate_active(int vid,
        const std::string& binding, const std::string& identity, const std::string& settlement,
        const std::string& issued, const std::string& expires, const std::string& signature,
        RequestAttributes& att)
{
    if (att.uid != 0)
    {
        att.resp_msg = "Independent terminal custody requires native administrator";
        return Request::AUTHORIZATION;
    }
    att.set_auth_op(VMActions::TERMINATE_ACTION);
    if (auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS)
        return ec;
    confidential_destruction::ActiveTerminationGrant grant{binding, identity, settlement, issued, expires, signature};
    auto vm = vmpool->get(vid);
    if (!vm)
    {
        att.resp_id = vid;
        return Request::NO_EXISTS;
    }
    if (!confidential_destruction::verify_active(*vm, grant))
    {
        att.resp_msg = "Original active recovery terminal custody not verified";
        return Request::ACTION;
    }
    vm.reset();
    Nebula::instance().get_lcm()->trigger_confidential_termination(vid, att, grant);
    return Request::SUCCESS; // queue admission only
}

Request::ErrorCode VirtualMachineAPI::confidential_destroy_held(int vid, const std::string& binding, const std::string& settlement,
        const std::string& issued, const std::string& expires, const std::string& signature, RequestAttributes& att)
{
    if (att.uid != 0)
    {
        att.resp_msg = "Independent cleanup requires native administrator";
        return Request::AUTHORIZATION;
    }
    att.set_auth_op(VMActions::DELETE_ACTION);
    if (auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS)
        return ec;
    auto vm = vmpool->get(vid);
    if (!vm)
    {
        att.resp_id = vid;
        return Request::NO_EXISTS;
    }
    std::string error;
    if (Nebula::instance().get_dm()->confidential_delete_held(std::move(vm),
            binding, settlement, issued, expires, signature, error) != 0)
    {
        att.resp_msg = error;
        return Request::ACTION;
    }
    return Request::SUCCESS;
}

Request::ErrorCode VirtualMachineAPI::recover(int vid,
                                              int op,
                                              RequestAttributes& att)
{
    int    rc;
    string error;

    VMActions::Action action;

    switch (op)
    {
        case 0: //recover-failure
        case 1: //recover-success
            action = VMActions::RECOVER_ACTION;
            break;

        case 2: //retry
            action = VMActions::RETRY_ACTION;
            break;

        case 3: //delete
        case 5: //delete-db
            action = VMActions::DELETE_ACTION;
            break;

        case 4: //delete-recreate set same as delete in OpenNebulaTemplate
            action = VMActions::DELETE_RECREATE_ACTION;
            break;

        default:
            att.resp_msg = "Wrong recovery operation code";

            return Request::ACTION;
    }

    att.set_auth_op(action);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    auto vm = vmpool->get(vid);

    if ( !vm )
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    if (!one_drs_shared_security::recovery_allowed(*vm, op, att.resp_msg)) return Request::ACTION;

    if (native_launch_pending(vm.get()) && op != 2)
    {
        att.resp_msg = "Protected launch outcome UNKNOWN; original native reconciliation required";
        return Request::ACTION;
    }

    // Observation of an unresolved protected DEPLOY uses the existing
    // same-instance driver ticket. It cannot retire a ticket or free a plan.
    if (native_launch_pending(vm.get()))
    {
        if (!one_drs_driver::launch_observation_allowed(vm.get()))
        {
            att.resp_msg = "Original launch ticket is unavailable for observation";
            return Request::ACTION;
        }
        auto dm = Nebula::instance().get_dm();
        return dm->retry(std::move(vm), att, att.resp_msg) == 0 ?
            Request::SUCCESS : Request::ACTION;
    }

    if (!one_drs_driver::manual_recovery(vm.get(), vmpool, att.resp_msg))
    {
        return Request::ACTION;
    }

    if (op == 0 && one_drs_shared_security::cancelable_handoff(*vm, error) == one_drs_shared_security::PRESENT)
    {
        if (!Nebula::instance().get_lcm()->cancel_enforced_admission(vm, att.resp_msg)) return Request::ACTION;
        return Request::SUCCESS;
    }

    if (op == 0 && !vm->has_cleanup_identity() && vm->hasHistory() &&
        !vm->capacity_admission_pending() && !vm->is_previous_history_open())
    {
        const int retired = one_drs_admission::retire_canceled_action(*vm, att.resp_msg);
        if (retired != one_drs_admission::UNPROTECTED)
            return retired == one_drs_admission::OK ? Request::SUCCESS : Request::ACTION;
    }

    if (vm->cleanup_pending() || (op == 0 && vm->has_cleanup_identity() &&
        vm->get_state() == VirtualMachine::ACTIVE && vm->get_lcm_state() == VirtualMachine::RUNNING))
    {
        one_drs_admission::Context cleanup;
        one_drs_admission::CleanupIdentity identity;
        if (!one_drs_admission::cleanup_context_from_history(*vm, cleanup, identity, att.resp_msg))
            return Request::ACTION;
        if (op == 0 && vm->get_state() == VirtualMachine::ACTIVE &&
            vm->get_lcm_state() == VirtualMachine::RUNNING)
        {
            // Retire only an already acknowledged source restoration. This
            // cannot invent a driver outcome or recover the failed plan.
            const int ack = one_drs_admission::finish_cleanup(*vm, cleanup, identity, true, [&]()
            {
                vm->cleanup_pending(false);
                if (vmpool->update_history(vm.get()) != 0) return -1;
                return vmpool->update(vm.get());
            }, att.resp_msg);
            return ack == one_drs_admission::OK ? Request::SUCCESS : Request::ACTION;
        }
        if (op != 2)
        {
            att.resp_msg = "Source-only cleanup permits explicit retry after acknowledged failure; an unresolved driver outcome cannot be overridden";
            return Request::ACTION;
        }
        if (one_drs_admission::begin_cleanup(cleanup, vm->history_sequence(),
                identity, att.resp_msg) != one_drs_admission::OK)
            return Request::ACTION;
        if (identity.nonce != vm->cleanup_nonce() || identity.owner != vm->cleanup_owner())
        {
            att.resp_msg = "Source cleanup history does not match its durable retry authority";
            return Request::ACTION;
        }
        // The lifecycle retry below accepts only this existing unused source
        // authority, and the actual driver attempt creates a new ticket.
    }

    if (vm->checked_capacity_pending() ||
        vm->get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING)
    {
        att.resp_msg = "Checked migration admission is pending; native recovery must restore it first";
        return Request::ACTION;
    }

    if (vm->capacity_admission_pending())
    {
        if (op != 0)
        {
            att.resp_msg = "Unconsumed enforced admission can only be canceled with recover-failure";
            return Request::ACTION;
        }
        std::string why;
        if (!Nebula::instance().get_lcm()->cancel_enforced_admission(vm, why))
        {
            att.resp_msg = why;
            return Request::ACTION;
        }
        return Request::SUCCESS;
    }

    if (op == 1 && vm->capacity_enforced() && vm->capacity_admission_state())
    {
        auto target = Nebula::instance().get_hpool()->get(vm->get_hid());
        if (!target || target->get_vm_ids().count(vid) == 0)
        {
            att.resp_msg = "Enforced capacity has not been admitted; retry or recover-failure before reporting success";
            return Request::ACTION;
        }
    }

    auto dm = Nebula::instance().get_dm();

    switch (op)
    {
        case 0: //recover-failure
            rc = dm->recover(std::move(vm), false, att, error);
            break;

        case 1: //recover-success
            rc = dm->recover(std::move(vm), true, att, error);
            break;

        case 2: //retry
            rc = dm->retry(std::move(vm), att, error);
            break;

        case 3: //delete
            rc = dm->delete_vm(std::move(vm), att, error);
            break;

        case 4: //delete-recreate
            rc = dm->delete_recreate(std::move(vm), att, error);
            break;
        case 5:
            rc = dm->delete_vm_db(std::move(vm), att, error);
            break;
    }

    if ( rc != 0 )
    {
        att.resp_msg = error;

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::monitoring(int vid,
                                                 string& xml,
                                                 RequestAttributes& att)
{
    att.auth_op = AuthRequest::USE_NO_LCK;
    att.set_auth_op(VMActions::MONITOR_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    int rc = vmpool->dump_monitoring(xml, vid);

    if ( rc != 0 )
    {
        att.resp_msg = "Internal error";

        return Request::INTERNAL;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::sched_add(int vid,
                                                const std::string& str_tmpl,
                                                int& sched_id,
                                                RequestAttributes& att)
{
    att.set_auth_op(VMActions::SCHED_ADD_ACTION);

    if ( auto ec = basic_authorization(vid, att); ec != Request::SUCCESS )
    {
        return ec;
    }

    time_t stime;

    if ( auto vm = vmpool->get_ro(vid) )
    {
        stime = vm->get_stime();

        if (vm->get_state() == VirtualMachine::DONE)
        {
            att.resp_id = vid;
            att.resp_msg = "Unable to create Scheduled Action for Virtual Machine "
                           + to_string(vid) + ", it's in DONE state";

            return Request::INTERNAL;
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    /* ---------------------------------------------------------------------- */
    /* Parse input template and create ScheduledAction object                 */
    /* ---------------------------------------------------------------------- */
    auto sapool = Nebula::instance().get_sapool();

    auto tmpl = std::make_unique<Template>();

    if (tmpl->parse_str_or_xml(str_tmpl, att.resp_msg) != 0)
    {
        return Request::INTERNAL;
    }

    const VectorAttribute * va = tmpl->get("SCHED_ACTION");

    if ( !va )
    {
        att.resp_msg = "No SCHED_ACTION attribute in template";

        return Request::ACTION;
    }

    sched_id = sapool->allocate(PoolObjectSQL::VM, vid, stime, va, att.resp_msg);

    if ( sched_id < 0 )
    {
        return Request::ACTION;
    }

    /* ---------------------------------------------------------------------- */
    /* Update the VirtualMachine to add the new ScheduledAction               */
    /* ---------------------------------------------------------------------- */
    if (auto vm = vmpool->get(vid))
    {
        vm->sched_actions().add(sched_id);

        vmpool->update(vm.get());
    }
    else
    {
        att.resp_id = vid;

        // VM no longer exists, cleanup the Scheduled Action
        if (auto sa = sapool->get(sched_id))
        {
            string err;
            sapool->drop(sa.get(), err);
        }

        return Request::NO_EXISTS;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::sched_update(int vid,
                                                   int sched_id,
                                                   const std::string& str_tmpl,
                                                   RequestAttributes& att)
{
    att.set_auth_op(VMActions::SCHED_UPDATE_ACTION);

    if ( auto ec = basic_authorization(vid, att); ec != Request::SUCCESS )
    {
        return ec;
    }

    /* ---------------------------------------------------------------------- */
    /* Parse input template and get SCHED_ACTION attribute                    */
    /* ---------------------------------------------------------------------- */
    auto tmpl = std::make_unique<Template>();

    if (tmpl->parse_str_or_xml(str_tmpl, att.resp_msg) != 0)
    {
        return Request::INTERNAL;
    }

    const VectorAttribute * v_sa = tmpl->get("SCHED_ACTION");

    if ( v_sa == nullptr )
    {
        att.resp_msg = "No SCHED_ACTION attribute in template";

        return Request::INTERNAL;
    }

    /* ---------------------------------------------------------------------- */
    /* Check Scheduled Action association                                     */
    /* ---------------------------------------------------------------------- */
    time_t stime;

    if ( auto vm = vmpool->get(vid) )
    {
        stime = vm->get_stime();

        if (!vm->sched_actions().contains(sched_id))
        {
            std::ostringstream oss;
            oss << "SCHED_ACTION with id = " << sched_id << " doesn't exist";

            att.resp_msg = oss.str();

            return Request::INTERNAL;
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    /* ---------------------------------------------------------------------- */
    /* Update the ScheduledAction                                             */
    /* ---------------------------------------------------------------------- */
    auto sapool = Nebula::instance().get_sapool();

    if (auto sa = sapool->get(sched_id))
    {
        if (sa->parse(v_sa, stime, att.resp_msg) == -1)
        {
            return Request::INTERNAL;
        }

        sapool->update(sa.get());
    }
    else
    {
        std::ostringstream oss;
        oss << "Unable to get Scheduled Action id = " << sched_id
            << ". It doesn't exist or is malformed.";

        att.resp_msg = oss.str();

        return Request::INTERNAL;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::sched_delete(int vid,
                                                   int sched_id,
                                                   RequestAttributes& att)
{
    att.set_auth_op(VMActions::SCHED_UPDATE_ACTION);

    if ( auto ec = basic_authorization(vid, att); ec != Request::SUCCESS )
    {
        return ec;
    }

    if ( auto vm = vmpool->get(vid) )
    {
        if ( vm->sched_actions().del(sched_id) == -1 )
        {
            att.resp_obj = PoolObjectSQL::SCHEDULEDACTION;
            att.resp_id  = sched_id;

            return Request::NO_EXISTS;
        }

        vmpool->update(vm.get());
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    auto& nd    = Nebula::instance();
    auto sapool = nd.get_sapool();

    if (auto sa = sapool->get(sched_id))
    {
        if (sapool->drop(sa.get(), att.resp_msg) != 0)
        {
            return Request::ACTION;
        }
    }
    else
    {
        att.resp_obj = PoolObjectSQL::SCHEDULEDACTION;
        att.resp_id = sched_id;

        return Request::NO_EXISTS;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::backup(int vid,
                                             int backup_ds_id,
                                             bool reset,
                                             int bj_id,
                                             RequestAttributes& att,
                                             const std::string& confidential_expected)
{
    att.set_auth_op(VMActions::BACKUP_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "backup", att.resp_msg)) return Request::ACTION;

    if (!confidential_expected.empty() &&
        (!att.is_oneadmin() || !reset || bj_id != -1 || confidential_expected.size() > 128))
    {
        att.resp_msg = "Protected disk-only backup requires explicit native owner admission";
        return Request::AUTHORIZATION;
    }

    Nebula&        nd = Nebula::instance();
    DatastorePool* dspool = nd.get_dspool();

    PoolObjectAuth vm_perms;
    PoolObjectAuth ds_perms;
    Template       quota_tmpl;

    Backups::Mode mode;
    int li_id;
    int bk_id = -1;
    long long backup_size = 0;

    // ------------------------------------------------------------------------
    // Get VM & Backup Information
    // ------------------------------------------------------------------------
    if ( auto vm = vmpool->get(vid) )
    {
        vm->get_permissions(vm_perms);

        backup_size = vm->backup_size(quota_tmpl);

        mode  = vm->backups().mode();
        li_id = vm->backups().last_increment_id();

        bk_id = vm->backups().incremental_backup_id();

        int vm_bj_id = vm->backups().backup_job_id();

        bool interactive = vm->backups().interactive();

        if ( bj_id == -1 && vm_bj_id != -1)
        {
            att.resp_msg = "Unable to start an individual backup for the Virtual Machine"
                           ", it is part of Backup Job ID " + to_string(bj_id);

            return Request::INTERNAL;
        }

        for (auto *disk : vm->get_disks())
        {
            if (disk->is_filesystem())
            {
                att.resp_msg = "Cannot backup VM with FILESYSTEM disks";

                return Request::ACTION;
            }

            if (interactive && !disk->support_interactive())
            {
                att.resp_msg = "Disk does not support interactive backup: "
                               + to_string(disk->get_disk_id());

                return Request::ACTION;
            }
        }
    }
    else
    {
        att.resp_id  = vid;

        return Request::NO_EXISTS;
    }

    // Incremental backups use the current datastore if not resetting the chain
    if ( mode == Backups::INCREMENT && !reset && li_id != -1 )
    {
        ImagePool* ipool = nd.get_ipool();

        if (auto img = ipool->get_ro(bk_id))
        {
            backup_ds_id = img->get_ds_id();
        }
        else
        {
            att.resp_obj = PoolObjectSQL::IMAGE;
            att.resp_id  = bk_id;

            return Request::NO_EXISTS;
        }
    }

    if ( auto ds = dspool->get_ro(backup_ds_id) )
    {
        if (!confidential_expected.empty() && ds->get_ds_mad() != "rsync")
        {
            att.resp_msg = "Protected FULL archive requires the original retained rsync Backup format";
            return Request::ACTION;
        }
        if (ds->get_type() != Datastore::BACKUP_DS)
        {
            att.resp_msg = "Datastore needs to be of type BACKUP";

            return Request::ACTION;
        }

        long long free_mb;
        bool check_capacity = ds->get_avail_mb(free_mb);

        if (check_capacity && free_mb < backup_size)
        {
            att.resp_msg = "Not enough free space on target datastore";

            return Request::ACTION;
        }

        ds->get_permissions(ds_perms);
    }
    else
    {
        att.resp_obj = PoolObjectSQL::DATASTORE;
        att.resp_id  = backup_ds_id;

        return Request::NO_EXISTS;
    }

    // ------------------------------------------------------------------------
    // Authorize request (VM and Datastore access)
    // ------------------------------------------------------------------------
    att.auth_op = AuthRequest::ADMIN;
    att.set_auth_op(VMActions::BACKUP_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, &ds_perms, 0); ec != Request::SUCCESS)
    {
        return ec;
    }

    // -------------------------------------------------------------------------
    // Check backup datastore quotas (size or number of backups)
    //
    // Reserves maximal possible quota size for the backup, the value is updated
    // after backup success notification from driver
    // -------------------------------------------------------------------------
    quota_tmpl.add("DATASTORE", backup_ds_id);

    if ( mode == Backups::FULL || li_id == -1 || reset )
    {
        quota_tmpl.add("IMAGES", 1);
    }
    else
    {
        quota_tmpl.add("IMAGES", 0);
    }


    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    if ( !quota_authorization(&quota_tmpl, Quotas::DATASTORE, att_quota, att.resp_msg) )
    {
        return Request::AUTHORIZATION;
    }

    // ------------------------------------------------------------------------
    // Create backup
    // ------------------------------------------------------------------------
    auto dm = nd.get_dm();

    if (dm->backup(vid, backup_ds_id, reset, att, att.resp_msg, confidential_expected) < 0)
    {
        quota_rollback(&quota_tmpl, Quotas::DATASTORE, att_quota);

        return Request::INTERNAL;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::backup_cancel(int vid,
                                     RequestAttributes& att)
{
    // Authorize request (VM access)
    att.auth_op = AuthRequest::ADMIN;
    att.set_auth_op(VMActions::BACKUP_CANCEL_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    // Cancel the backup, VM state is checked in DM
    auto dm = Nebula::instance().get_dm();

    if (dm->backup_cancel(vid, att, att.resp_msg) != 0)
    {
        return Request::INTERNAL;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::restore(int vid,
                               int image_id,
                               int increment_id,
                               int disk_id,
                               RequestAttributes& att)
{
    att.set_auth_op(VMActions::RESTORE_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "restore", att.resp_msg)) return Request::ACTION;

    Nebula& nd = Nebula::instance();
    ImagePool *ipool  = nd.get_ipool();

    // Authorize request
    att.auth_op = AuthRequest::ADMIN;
    att.set_auth_op(VMActions::RESTORE_ACTION);

    PoolObjectAuth vm_perms, img_perms;

    if (auto vm = vmpool->get_ro(vid))
    {
        vm->get_permissions(vm_perms);

        if (disk_id != -1 && !vm->get_disk(disk_id))
        {
            att.resp_msg = "VM disk does not exist";

            return Request::ACTION;
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    if (auto img = ipool->get_ro(image_id))
    {
        if (img->get_type() != Image::BACKUP)
        {
            att.resp_msg = "Image has to be of type BACKUP";

            return Request::ACTION;
        }

        if (increment_id > img->last_increment_id())
        {
            att.resp_msg = "Wrong increment";

            return Request::ACTION;
        }

        img->get_permissions(img_perms);
    }
    else
    {
        att.resp_obj = PoolObjectSQL::IMAGE;
        att.resp_id  = image_id;

        return Request::NO_EXISTS;
    }

    AuthRequest ar(att.uid, att.group_ids);

    ar.add_auth(att.auth_op, vm_perms);
    ar.add_auth(AuthRequest::USE, img_perms);

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;

        return Request::AUTHORIZATION;
    }

    auto dm = nd.get_dm();

    if (dm->restore(vid, image_id, increment_id, disk_id, att, att.resp_msg) != 0)
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::pci_attach(int vid,
                                                 const std::string& str_tmpl,
                                                 RequestAttributes& att)
{
    att.set_auth_op(VMActions::PCI_ATTACH_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "pci_attach", att.resp_msg)) return Request::ACTION;

    att.set_auth_op(VMActions::PCI_ATTACH_ACTION);

        // -------------------------------------------------------------------------
    // Parse PCI template and check PCI attributes
    // -------------------------------------------------------------------------
    VirtualMachineTemplate  tmpl;

    int cid = -1;

    int rc = tmpl.parse_str_or_xml(str_tmpl, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::INTERNAL;
    }

    VectorAttribute * pci = tmpl.get("PCI");

    if ( pci == nullptr )
    {
        att.resp_msg = "PCI attribute not found";

        return Request::ACTION;
    }
    else if ( pci->vector_value("TYPE") == "NIC" )
    {
        att.resp_msg = "Use one.vm.attachnic to attach this PCI device";

        return Request::ACTION;
    }
    else if ( VirtualMachine::check_pci_attributes(pci, att.resp_msg) != 0)
    {
        return Request::ACTION;
    }

    // -------------------------------------------------------------------------
    // Authorize the operation, restricted attributes
    // -------------------------------------------------------------------------
    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    if (!att.is_admin())
    {
        string aname;

        if (tmpl.check_restricted(aname))
        {
            att.resp_msg = "PCI includes a restricted attribute " + aname;

            return Request::AUTHORIZATION;
        }
    }

    PoolObjectAuth vm_perms;

    if (auto vm = pool->get_ro<VirtualMachine>(vid))
    {
        if (!native_vm_allows_pci_change(vm.get(), pci))
        {
            att.resp_msg = "PCI replacement is not qualified for this encryption or accelerator configuration";
            return Request::ACTION;
        }

        vm->get_permissions(vm_perms);

        if (vm->hasHistory())
        {
            cid = vm->get_cid();
        }
    }
    else
    {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    RequestAttributes att_quota(vm_perms.uid, vm_perms.gid, att);

    Template quota_tmpl;
    quota_tmpl.add("CLUSTER_ID", cid);
    quota_tmpl.add("PCI_DEV", 1);

    if (!quota_authorization(&quota_tmpl, Quotas::VM, att_quota, att.resp_msg))
    {
        return Request::AUTHORIZATION;
    }

    // -------------------------------------------------------------------------
    // Perform the attach
    // -------------------------------------------------------------------------
    auto dm = Nebula::instance().get_dm();
    rc = dm->attach_pci(vid, pci, att, att.resp_msg);

    if ( rc != 0 )
    {
        quota_rollback(&quota_tmpl, Quotas::VM, att_quota);

        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::pci_detach(int vid,
                                                int pci_id,
                                                RequestAttributes& att)
{
    att.set_auth_op(VMActions::PCI_DETACH_ACTION);
    if (auto authorization = basic_authorization(vid, att); authorization != Request::SUCCESS) return authorization;
    if (auto enrolled = vmpool->get_ro(vid))
        if (!one_drs_shared_security::action_allowed(*enrolled, "pci_detach", att.resp_msg)) return Request::ACTION;

    // -------------------------------------------------------------------------
    // Authorize the operation, restricted attributes
    // -------------------------------------------------------------------------
    att.set_auth_op(VMActions::PCI_DETACH_ACTION);

    if (auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS)
    {
        return ec;
    }

    // -------------------------------------------------------------------------
    // Perform the detach
    // -------------------------------------------------------------------------
    auto dm = Nebula::instance().get_dm();

    int rc = dm->detach_pci(vid, pci_id, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::exec(int vid,
                                           const std::string& cmd,
                                           const std::string& cmd_stdin,
                                           RequestAttributes& att)
{
    // Authorize the operation
    att.set_auth_op(VMActions::EXEC_ACTION);

    if (auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS)
    {
        return ec;
    }

    // Perform the exec
    DispatchManager * dm = Nebula::instance().get_dm();

    int rc = dm->exec(vid, cmd, cmd_stdin, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::exec_retry(int vid, RequestAttributes& att)
{
    // Authorize the operation
    att.set_auth_op(VMActions::EXEC_RETRY_ACTION);

    if (auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS)
    {
        return ec;
    }

    // Perform the exec retry
    auto vm = vmpool->get_ro(vid);

    if (!vm) {
        att.resp_id = vid;

        return Request::NO_EXISTS;
    }

    string cmd       = vm->get_vm_exec_command();
    string cmd_stdin = vm->get_vm_exec_stdin();

    DispatchManager * dm = Nebula::instance().get_dm();

    int rc = dm->exec(vid, cmd, cmd_stdin, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::exec_cancel(int vid, RequestAttributes& att)
{
    // Authorize the operation
    att.set_auth_op(VMActions::EXEC_CANCEL_ACTION);

    if (auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS)
    {
        return ec;
    }

    // Perform the exec cancel
    DispatchManager * dm = Nebula::instance().get_dm();

    int rc = dm->exec_cancel(vid, att, att.resp_msg);

    if ( rc != 0 )
    {
        return Request::ACTION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* Helpers                                                                    */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::vm_authorization(int                     oid,
                                                       ImageTemplate *         tmpl,
                                                       VirtualMachineTemplate* vtmpl,
                                                       RequestAttributes&      att,
                                                       PoolObjectAuth *        host_perm,
                                                       PoolObjectAuth *        ds_perm,
                                                       PoolObjectAuth *        img_perm)
{
    PoolObjectAuth vm_perms;

    if (auto object = vmpool->get_ro(oid))
    {
        object->get_permissions(vm_perms);
    }
    else
    {
        att.resp_id = oid;

        return Request::NO_EXISTS;
    }

    AuthRequest ar(att.uid, att.group_ids);

    ar.add_auth(att.auth_op, vm_perms);

    if (host_perm != nullptr)
    {
        ar.add_auth(AuthRequest::MANAGE, *host_perm);
    }

    if (tmpl != nullptr)
    {
        string t_xml;

        ar.add_create_auth(att.uid, att.gid, PoolObjectSQL::IMAGE,
                           tmpl->to_xml(t_xml));
    }

    if ( vtmpl != nullptr )
    {
        VirtualMachine::set_auth_request(att.uid, ar, vtmpl, true);
    }

    if ( ds_perm != nullptr )
    {
        ar.add_auth(AuthRequest::USE, *ds_perm);
    }

    if ( img_perm != nullptr )
    {
        ar.add_auth(AuthRequest::MANAGE, *img_perm);
    }

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;

        return Request::AUTHORIZATION;
    }

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::get_host_information(int     hid,
                                                           string& name,
                                                           string& vmm,
                                                           int&    cluster_id,
                                                           PoolObjectAuth&    host_perms,
                                                           RequestAttributes& att)
{
    HostPool * hpool = Nebula::instance().get_hpool();
    auto       host  = hpool->get_ro(hid);

    if ( !host )
    {
        att.resp_obj = PoolObjectSQL::HOST;
        att.resp_id  = hid;

        return Request::NO_EXISTS;
    }

    if ( host->get_state() == Host::OFFLINE )
    {
        att.resp_msg = "Host is offline, cannot use it to deploy VM";

        return Request::ACTION;
    }

    name = host->get_name();
    vmm  = host->get_vmm_mad();

    cluster_id = host->get_cluster_id();

    host->get_permissions(host_perms);

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::get_ds_information(int ds_id,
                                                         set<int>& ds_cluster_ids,
                                                         string& tm_mad,
                                                         RequestAttributes& att,
                                                         bool& ds_migr,
                                                         bool& ds_live_migr,
                                                         bool& ds_migr_snap)
{
    auto ds = Nebula::instance().get_dspool()->get_ro(ds_id);

    ds_cluster_ids.clear();

    if ( ds == nullptr )
    {
        att.resp_obj = PoolObjectSQL::DATASTORE;
        att.resp_id  = ds_id;

        return Request::NO_EXISTS;
    }

    if ( ds->get_type() != Datastore::SYSTEM_DS )
    {
        ostringstream oss;

        oss << "Trying to use " << RequestLogger::object_name(PoolObjectSQL::DATASTORE)
            << " [" << ds_id << "] to deploy the VM, but it is not of type"
            << " system datastore.";

        att.resp_msg = oss.str();

        return Request::INTERNAL;
    }

    ds_cluster_ids = ds->get_cluster_ids();

    tm_mad = ds->get_tm_mad();

    ds->get_template_attribute("DS_MIGRATE", ds_migr);
    ds->get_template_attribute("DS_LIVE_MIGRATE", ds_live_migr);
    ds->get_template_attribute("DS_MIGRATE_SNAP", ds_migr_snap);

    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::get_default_ds_information(int cluster_id,
                                                                 int& ds_id,
                                                                 string& tm_mad,
                                                                 RequestAttributes& att)
{
    ClusterPool* clpool = Nebula::instance().get_clpool();

    bool ds_migr, ds_live_migr, ds_migr_snap;

    set<int> ds_ids;

    ds_id = -1;

    if ( auto cluster = clpool->get_ro(cluster_id) )
    {
        ds_ids = cluster->get_datastore_ids();

        ds_id = Cluster::get_default_system_ds(ds_ids);
    }
    else
    {
        att.resp_obj = PoolObjectSQL::CLUSTER;
        att.resp_id  = cluster_id;

        return Request::NO_EXISTS;
    }

    if ( ds_id == -1 )
    {
        ostringstream oss;

        oss << RequestLogger::object_name(PoolObjectSQL::CLUSTER) << " [" << cluster_id
            << "] does not have any " << RequestLogger::object_name(PoolObjectSQL::DATASTORE)
            << " of type " << Datastore::type_to_str(Datastore::SYSTEM_DS)
            << ".";

        att.resp_msg = oss.str();

        return Request::ACTION;
    }

    set<int> ds_cluster_ids;

    return get_ds_information(ds_id, ds_cluster_ids, tm_mad, att, ds_migr, ds_live_migr, ds_migr_snap);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

bool VirtualMachineAPI::check_host(int hid,
                                   bool enforce,
                                   VirtualMachine* vm,
                                   string& error)
{
    HostPool * hpool = Nebula::instance().get_hpool();

    bool   test = true;
    string capacity_error;

    HostShareCapacity sr;

    vm->get_capacity(sr);

    auto host = hpool->get_ro(hid);

    if ( !host )
    {
        error = "Host no longer exists";
        return false;
    }

    if ( enforce || memory_encryption::requires_protection(sr.encryption_profile) )
    {
        test = host->test_capacity(sr, capacity_error, enforce);
    }

    if (!test)
    {
        ostringstream oss;

        oss << RequestLogger::object_name(PoolObjectSQL::VM) << " [" << vm->get_oid()
            << "] does not fit in " << RequestLogger::object_name(PoolObjectSQL::HOST) << " ["
            << hid << "]. " << capacity_error;

        error = oss.str();
    }

    return test;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::vmgroup_add(int vid,
                                                  int vmg_id,
                                                  const std::string& role,
                                                  RequestAttributes& att)
{
    att.set_auth_op(VMActions::VMGROUP_ADD_ACTION);

    // Authorize VM
    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    // Authorize VMGroup
    PoolObjectAuth vmg_perms;
    auto vmgrouppool = Nebula::instance().get_vmgrouppool();
    auto vmg         = vmgrouppool->get_ro(vmg_id);

    if ( vmg )
    {
        vmg->get_permissions(vmg_perms);
    }
    else
    {
        att.resp_id  = vmg_id;
        att.resp_obj = PoolObjectSQL::VMGROUP;

        return Request::NO_EXISTS;
    }

    AuthRequest ar(att.uid, att.group_ids);
    ar.add_auth(AuthRequest::USE, vmg_perms);

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;
        return Request::AUTHORIZATION;
    }

    auto vm = vmpool->get(vid);

    if ( !vm )
    {
        att.resp_id = vid;
        return Request::NO_EXISTS;
    }

    if (vm->driver_request_pending() || vm->capacity_admission_pending() ||
        vm->get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING)
    {
        att.resp_msg = "VMGroup membership cannot change during checked migration admission";
        return Request::ACTION;
    }
    if (accelerator_admission::restricted_lifecycle(*vm, "VM group placement", att.resp_msg))
        return Request::ACTION;

    // Check the VM is not a member of VM Group
    if ( vm->get_template_attribute("VMGROUP") != nullptr )
    {
        att.resp_msg = "VM is already part of a VM Group";

        return Request::ACTION;
    }

    // The authoritative group lock must cover both the affinity decision and
    // publication. The earlier read-only object was used only for authorization.
    vmg = vmgrouppool->get(vmg_id);
    if (!vmg)
    {
        att.resp_id = vmg_id;
        att.resp_obj = PoolObjectSQL::VMGROUP;
        return Request::NO_EXISTS;
    }
    vmg->get_permissions(vmg_perms);
    AuthRequest current_auth(att.uid, att.group_ids);
    current_auth.add_auth(AuthRequest::USE, vmg_perms);
    if (UserPool::authorize(current_auth) != 0)
    {
        att.resp_msg = current_auth.message;
        return Request::AUTHORIZATION;
    }
    int current_host = -1;
    if (VMGroup::placement_host(*vm, current_host, att.resp_msg) != 0 ||
        vmg->check_membership_change(vid, att.resp_msg) != 0)
        return Request::ACTION;
    for (auto current_role : vmg->roles())
    {
        if (current_role->name() != role && current_role->get_vms().count(vid) != 0)
        {
            att.resp_msg = "Native VMGroup already records this VM in a different role";
            return Request::ACTION;
        }
    }
    if (current_host >= 0 &&
        vmg->check_placement(vid, current_host, role, att.resp_msg, -1, false) != 0)
        return Request::ACTION;

    // Add to VMGroup
    unique_ptr<VectorAttribute> va = make_unique<VectorAttribute>("VMGROUP");

    va->replace("VMGROUP_ID", vmg_id);
    va->replace("ROLE", role);

    if (vmg->add_vm(role, vid) != 0)
    {
        att.resp_msg = "Role does not exist in native VMGroup";
        return Request::ACTION;
    }
    if (vmgrouppool->update(vmg.get()) != 0)
    {
        att.resp_msg = "Cannot persist native VMGroup membership";
        return Request::INTERNAL;
    }
    vm->set_template_attribute(va.release());
    if (vmpool->update(vm.get()) != 0)
    {
        // Do not guess whether an ambiguous write committed. Reverse membership
        // blocks new placement; retrying this same native operation reconciles it.
        att.resp_msg = "Cannot persist VM membership; native group remains unresolved";
        return Request::INTERNAL;
    }
    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAPI::vmgroup_del(int vid,
                                                  RequestAttributes& att)
{
    att.set_auth_op(VMActions::VMGROUP_DEL_ACTION);

    if ( auto ec = vm_authorization(vid, 0, 0, att, 0, 0, 0); ec != Request::SUCCESS )
    {
        return ec;
    }

    auto vm = vmpool->get(vid);

    if ( !vm )
    {
        att.resp_id = vid;
        return Request::NO_EXISTS;
    }

    if (vm->driver_request_pending() || vm->capacity_admission_pending() ||
        vm->get_lcm_state() == VirtualMachine::CHECKED_MIGRATE_PENDING)
    {
        att.resp_msg = "VMGroup membership cannot change during checked migration admission";
        return Request::ACTION;
    }

    auto membership = vm->get_template_attribute("VMGROUP");
    if (!membership) return Request::SUCCESS;
    int gid = -1;
    int current_host = -1;
    if (membership->vector_value("VMGROUP_ID", gid) != 0 || gid < 0 ||
        VMGroup::placement_host(*vm, current_host, att.resp_msg) != 0)
    {
        if (att.resp_msg.empty()) att.resp_msg = "Native VMGroup membership identity is invalid";
        return Request::ACTION;
    }
    auto group_pool = Nebula::instance().get_vmgrouppool();
    auto group = group_pool->get(gid);
    if (!group)
    {
        att.resp_obj = PoolObjectSQL::VMGROUP;
        att.resp_id = gid;
        return Request::NO_EXISTS;
    }
    // Exclude only this explicitly removed VM so the same operation can repair
    // a group-row success followed by a failed VM-row update.
    if (group->check_membership_change(vid, att.resp_msg) != 0)
        return Request::ACTION;
    if (group->del_vm(membership->vector_value("ROLE"), vid) != 0)
    {
        att.resp_msg = "Native VMGroup role is unavailable";
        return Request::ACTION;
    }
    if (group_pool->update(group.get()) != 0)
    {
        att.resp_msg = "Cannot persist native VMGroup removal";
        return Request::INTERNAL;
    }
    vm->remove_template_attribute("VMGROUP");
    if (vmpool->update(vm.get()) != 0)
    {
        att.resp_msg = "Cannot persist VM membership removal; native group remains unresolved";
        return Request::INTERNAL;
    }
    return Request::SUCCESS;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

int VirtualMachineAPI::add_history(VirtualMachine * vm,
                                   int              hid,
                                   int              cid,
                                   const string&    hostname,
                                   const string&    vmm_mad,
                                   const string&    tm_mad,
                                   int              ds_id,
                                   bool             enforce,
                                   RequestAttributes& att)
{
    one_drs_admission::MutationScope publication;
    if (!publication.ready() && enforce)
    {
        att.resp_msg = "Native admission publication is unavailable or unresolved";
        publication.finish(0);
        return -1;
    }
    const int proof = one_drs_admission::require_demand_proof(
        cid, vm->get_oid(), hid, enforce, true, att.resp_msg);
    if (proof != one_drs_admission::OK)
    {
        // Only a native first-placement refusal, before any History attempt,
        // can be retried by the scheduler as an undispatched operation.
        if (publication.finish(0) == 0 && proof == one_drs_admission::PROOF_REQUIRED &&
            att.plan_action.plan_id == -1 && !att.plan_action.generation.empty() &&
            !att.scheduler_history_attempted && !vm->hasHistory() &&
            vm->get_state() == VirtualMachine::PENDING)
            return Request::ONEDRS_NO_DISPATCH;
        return -1;
    }
    if (vm->hasHistory() && (vm->history_sequence() < 0 || vm->history_sequence() == INT_MAX))
    {
        att.resp_msg = "Native History sequence cannot be advanced";
        publication.finish(0);
        return -1;
    }
    const int origin_state = vm->get_state(), origin_lcm = vm->get_lcm_state();
    const bool fenced_origin = enforce && origin_state == VirtualMachine::ACTIVE &&
                               origin_lcm == VirtualMachine::UNKNOWN && vm->hasHistory();
    const int source_sequence = fenced_origin ? vm->history_sequence() : -1;
    const time_t source_history_stime = fenced_origin ? vm->get_history_stime() : 0;
    const time_t source_vm_stime = fenced_origin ? vm->get_stime() : 0;
    const int source_hid = fenced_origin ? vm->get_hid() : -1;
    const int source_cid = fenced_origin ? vm->get_cid() : -1;
    const int source_ds = fenced_origin ? vm->get_ds_id() : -1;
    const std::string source_deploy_id = fenced_origin ? vm->get_deploy_id() : "";
    vm->add_history(hid, cid, hostname, vmm_mad, tm_mad, ds_id);
    if (fenced_origin)
        vm->enforced_source_identity(source_sequence, source_history_stime, source_vm_stime,
                                     source_hid, source_cid, source_ds, source_deploy_id);
    vm->recovery_attempt_nonce(att.recovery_attempt_nonce);
    vm->capacity_enforced(enforce);
    if (enforce) vm->enforced_admission_origin(origin_state, origin_lcm);
    att.capacity_admission_sequence = vm->history_sequence();
    vm->plan_id(att.plan_action.plan_id);
    vm->action_id(att.plan_action.action_id);
    vm->plan_action_generation(att.plan_action.generation);

    if (!att.checked_plan_generation.empty())
    {
        vm->plan_id(att.checked_plan_id);
        vm->action_id(att.checked_action_id);
        vm->checked_plan_generation(att.checked_plan_generation);
        vm->checked_eligibility_sha256(att.checked_eligibility_sha256);
        vm->checked_plan_term(att.checked_plan_term);
        vm->checked_capacity_pending(true);
        vm->set_action(att.checked_migrate_action, att.uid, att.gid, att.req_id);
        vm->set_stime(time(nullptr));
        vm->set_state(VirtualMachine::CHECKED_MIGRATE_PENDING);
    }

    att.scheduler_history_attempted = true;
    if (((enforce || !att.plan_action.generation.empty() || !att.checked_plan_generation.empty()) ?
         vmpool->upsert_checked_history(vm) : vmpool->insert_history(vm)) != 0)
    {
        att.resp_msg = "Cannot update virtual machine history";
        publication.finish(-1);
        return -1;
    }

    if ( vmpool->update(vm) != 0 )
    {
        att.resp_msg = "Cannot update virtual machine";
        publication.finish(-1);
        return -1;
    }
    if (publication.finish(0) != 0)
    {
        att.resp_msg = "Native admission publication epoch remains unresolved";
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

void VirtualMachineAPI::release_auto_networks(VirtualMachine* vm, VirtualMachineTemplate& tmpl)
{
    if (!vm)
    {
        return;
    }

    vector<VectorAttribute *> nics;
    tmpl.get("NIC", nics);

    int vid = vm->get_oid();
    auto vnpool = Nebula::instance().get_vnpool();

    for (auto nic : nics)
    {
        const string& mode = nic->vector_value("NETWORK_MODE");

        int net_id = -1;
        if (one_util::icasecmp(mode, "AUTO") && nic->vector_value("NETWORK_ID", net_id) == 0 && net_id >= 0)
        {
            if (auto vnet = vnpool->get(net_id))
            {
                int nic_id = 0;
                nic->vector_value("NIC_ID", nic_id);

                auto vm_nic = vm->get_nic(nic_id);

                if (!vm_nic)
                {
                    continue;
                }

                int ar_id;

                if (nic->vector_value("AR_ID", ar_id) == 0)
                {
                    vnet->free_addr(ar_id, PoolObjectSQL::VM, vid, vm_nic);
                }
                else
                {
                    vnet->free_addr(PoolObjectSQL::VM, vid, vm_nic);
                }

                vnpool->update(vnet.get());
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAllocateAPI::allocate(const std::string& str_tmpl,
                                                       bool hold,
                                                       int& oid,
                                                       RequestAttributes& att)
{
    on_hold = hold;

    return SharedAPI::allocate(str_tmpl, ClusterPool::NONE_CLUSTER_ID, oid, att);
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAllocateAPI::pool_allocate(std::unique_ptr<Template> tmpl,
                                                            int& id,
                                                            RequestAttributes& att)
{
    auto sapool = Nebula::instance().get_sapool();

    std::vector<int> sa_ids;

    bool sa_error = false;

    time_t stime  = time(0);

    /* ---------------------------------------------------------------------- */
    /* Save SCHED_ACTION attributes for allocation                            */
    /* ---------------------------------------------------------------------- */
    std::vector<unique_ptr<VectorAttribute>> sas;

    tmpl->remove("SCHED_ACTION", sas);

    /* ---------------------------------------------------------------------- */
    /* Allocate VirtualMachine object                                         */
    /* ---------------------------------------------------------------------- */
    VirtualMachineTemplate tmpl_back(*tmpl);

    auto tmpl_ptr = static_cast<VirtualMachineTemplate*>(tmpl.release());

    unique_ptr<VirtualMachineTemplate> ttmpl(tmpl_ptr);

    int rc = vmpool->allocate(att.uid, att.gid, att.uname, att.gname, att.umask,
                              std::move(ttmpl), &id, att.resp_msg, on_hold);

    if ( rc < 0 )
    {
        goto error_drop_vm;
    }

    /* ---------------------------------------------------------------------- */
    /* Create ScheduleAction and associate to the VM                          */
    /* ---------------------------------------------------------------------- */
    for (const auto& sa : sas)
    {
        int sa_id = sapool->allocate(PoolObjectSQL::VM, id, stime, sa.get(), att.resp_msg);

        if (sa_id < 0)
        {
            sa_error = true;
            break;
        }

        sa_ids.push_back(sa_id);
    }

    /* ---------------------------------------------------------------------- */
    /* Error creating a SCHED_ACTION rollback created objects                 */
    /* ---------------------------------------------------------------------- */
    if (sa_error)
    {
        sapool->drop_sched_actions(sa_ids);

        goto error_drop_vm;
    }

    /* ---------------------------------------------------------------------- */
    /* Associate SCHED_ACTIONS to the VM                                      */
    /* ---------------------------------------------------------------------- */
    if ( auto vm = vmpool->get(id) )
    {
        for (const auto sa_id: sa_ids)
        {
            vm->sched_actions().add(sa_id);
        }

        vmpool->update(vm.get());
    }
    else
    {
        att.resp_msg = "VM deleted while setting up SCHED_ACTION";

        sapool->drop_sched_actions(sa_ids);

        return Request::INTERNAL;
    }

    return Request::SUCCESS;

error_drop_vm:
    vector<unique_ptr<Template>> ds_quotas;

    tmpl_back.update_quota_attributes();

    QuotaVirtualMachine::add_running_quota_generic(tmpl_back);

    quota_rollback(&tmpl_back, Quotas::VIRTUALMACHINE, att);

    VirtualMachineDisks::extended_info(att.uid, &tmpl_back);

    VirtualMachineDisks::image_ds_quotas(&tmpl_back, ds_quotas);

    for (auto& quota : ds_quotas)
    {
        quota_rollback(quota.get(), Quotas::DATASTORE, att);
    }

    return Request::INTERNAL;
}

/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */

Request::ErrorCode VirtualMachineAllocateAPI::allocate_authorization(Template *tmpl,
                                                                     RequestAttributes&  att,
                                                                     PoolObjectAuth *cluster_perms)
{
    AuthRequest ar(att.uid, att.group_ids);
    string      t64;
    string      aname;

    VirtualMachineTemplate * ttmpl = static_cast<VirtualMachineTemplate *>(tmpl);

    // ------------ Check template for restricted attributes -------------------

    if (!att.is_admin())
    {
        if (ttmpl->check_restricted(aname))
        {
            att.resp_msg = "VM Template includes a restricted attribute "+aname;

            return Request::AUTHORIZATION;
        }
    }

    // ------------------ Authorize VM create operation ------------------------

    ar.add_create_auth(att.uid, att.gid, request.auth_object(), tmpl->to_xml(t64));

    VirtualMachine::set_auth_request(att.uid, ar, ttmpl, true);

    if (UserPool::authorize(ar) == -1)
    {
        att.resp_msg = ar.message;

        return Request::AUTHORIZATION;
    }

    // ---------------------- Check Quotas & Topology --------------------------

    if (VirtualMachine::parse_topology(ttmpl, att.resp_msg) != 0)
    {
        return Request::ALLOCATE;
    }

    VirtualMachineTemplate aux_tmpl(*ttmpl);

    VirtualMachineDisks::extended_info(att.uid, &aux_tmpl);

    aux_tmpl.update_quota_attributes();

    QuotaVirtualMachine::add_running_quota_generic(aux_tmpl);

    if ( !quota_authorization(&aux_tmpl, Quotas::VIRTUALMACHINE, att, att.resp_msg) )
    {
        return Request::AUTHORIZATION;
    }

    vector<unique_ptr<Template>> ds_quotas;
    vector<unique_ptr<Template>> applied;

    bool ds_quota_auth = true;

    VirtualMachineDisks::image_ds_quotas(&aux_tmpl, ds_quotas);

    for (auto& quota : ds_quotas)
    {
        if ( !quota_authorization(quota.get(), Quotas::DATASTORE, att, att.resp_msg) )
        {
            ds_quota_auth = false;
        }
        else
        {
            applied.push_back(move(quota));
        }
    }

    if ( ds_quota_auth == false )
    {
        quota_rollback(&aux_tmpl, Quotas::VIRTUALMACHINE, att);

        for (auto& quota : applied)
        {
            quota_rollback(quota.get(), Quotas::DATASTORE, att);
        }
    }

    return ds_quota_auth ? Request::SUCCESS : Request::AUTHORIZATION;
}
