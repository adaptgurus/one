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

#include "VirtualMachineManager.h"
#include "VirtualMachinePool.h"
#include "NativeVMMemoryPolicy.h"
#include "VirtualNetworkPool.h"
#include "SecurityGroupPool.h"
#include "LifeCycleManager.h"
#include "Nebula.h"
#include "NebulaLog.h"
#include "MemoryEncryptionProfile.h"
#include "NebulaUtil.h"
#include <algorithm>

using namespace std;

/* -------------------------------------------------------------------------- */
/* Helpers for the protocol function                                          */
/* -------------------------------------------------------------------------- */

static void log_message(vm_msg_t* msg)
{
    ostringstream oss;

    oss << "Message received: ";
    msg->write_to(oss);

    NebulaLog::log("VMM", Log::DEBUG, oss);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::log_error(VirtualMachine* vm,
                                      const string&   payload,
                                      const string&   msg)
{
    ostringstream oss;

    oss << msg;

    if (!payload.empty() && payload[0] != '-')
    {
        oss << ": " << payload;
        vm->set_template_error_message(oss.str());
    }

    vm->log("VMM", Log::ERROR, oss);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::log_error(int           vm_id,
                                      const string& payload,
                                      const string& msg)
{
    ostringstream oss;

    oss << msg;

    if ( auto vm = vmpool->get(vm_id) )
    {
        if (!payload.empty() && payload[0] != '-')
        {
            oss << ": " << payload;

            vm->set_template_error_message(oss.str());

            vmpool->update(vm.get());
        }

        vm->log("VMM", Log::ERROR, oss);
    }
}

/* -------------------------------------------------------------------------- */

bool VirtualMachineManager::check_vm_state(int vm_id, vm_msg_t* msg)
{
    auto vm = vmpool->get_ro(vm_id);

    if (vm == nullptr)
    {
        return false;
    }

    if (vm->capacity_admission_pending())
    {
        vm->log("VMM", Log::WARNING,
                "Ignoring driver callback before native capacity admission");
        return false;
    }

    if (vm->get_lcm_state() == VirtualMachine::LCM_INIT)
    {
        ostringstream oss;
        oss.str("");
        oss << "Ignored: ";
        msg->write_to(oss);
        vm->log("VMM", Log::WARNING, oss);

        return false;
    }

    return true;
}

/* ************************************************************************** */
/* Driver Protocol Interface                                                  */
/* ************************************************************************** */

void VirtualMachineManager::_undefined(unique_ptr<vm_msg_t> msg)
{
    NebulaLog::warn("VMM", "Received UNDEFINED msg: " + msg->payload());
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_deploy(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
    auto reply = one_drs_driver::parse(msg->type_str(), msg->status(), msg->payload());
    auto vm = vmpool->get(msg->oid());
    if (!one_drs_driver::matches(vm.get(), reply))
    {
        if (vm) vm->log("VMM", Log::WARNING, "Ignoring unbound, stale, or wrong-state native driver reply");
        else NebulaLog::warn("VMM", "Ignoring reply for an unknown native VM");
        return;
    }
    const int id = msg->oid();

    // The ordinary driver protocol is unchanged. A protected completion
    // must name the current placement and the exact native VM UUID.
    {
        if (native_vm_memory_mode(vm.get()) == MemoryEncryptionMode::INVALID)
        {
            vm->log("VMM", Log::ERROR, "Ignored deploy result for invalid native memory/RAW configuration");
            return; // Never reinterpret an invalid protected kind as ordinary.
        }
        if (memory_encryption::requires_protection(*vm))
        {
            istringstream input(reply.payload);
            string generation, evidence;
            input >> generation;
            const auto state = vm->get_lcm_state();
            const auto attempt = native_launch_pending_token(vm.get());
            const auto mode = native_vm_memory_mode(vm.get());
            if ((mode != MemoryEncryptionMode::SEV && mode != MemoryEncryptionMode::SEV_ES) ||
                !vm->confidential_generation_matches(generation) ||
                !vm->confidential_action_matches("DEPLOY") || attempt.empty() ||
                vm->get_state() != VirtualMachine::ACTIVE ||
                (state != VirtualMachine::BOOT && state != VirtualMachine::BOOT_POWEROFF &&
                 state != VirtualMachine::BOOT_UNDEPLOY && state != VirtualMachine::UNKNOWN) ||
                vm->confidential_action_result("UNKNOWN") ||
                vm->confidential_action_result("NO_EFFECT") ||
                vm->confidential_action_result("SUCCESS"))
            {
                vm->log("VMM", Log::ERROR, "Ignored unmatched or settled protected deploy result");
                return;
            }
            auto lcm = Nebula::instance().get_lcm();
            input >> evidence;
            if (evidence == "CCV2_OBSERVATION_UNAVAILABLE")
            {
                // A failed READ can never prove that an earlier dispatch had
                // no effect. Malformed observational results also change no
                // claim, status, quota, resources or historical receipt.
                const bool exact = reply.status != "SUCCESS" &&
                    native_launch_observation_unavailable(reply.payload, generation, attempt) &&
                    !vm->has_confidential_recovery_marker();
                vm->log("VMM", exact ? Log::WARNING : Log::ERROR,
                    exact ? "Original launch receipt observation unavailable; custody unchanged" :
                            "Ignored malformed protected launch observation; custody unchanged");
                return;
            }
            if (reply.status != "SUCCESS")
            {
                const auto failure = native_launch_failure(reply.payload, generation);
                if (failure == NativeLaunchFailure::INVALID)
                {
                    vm->log("VMM", Log::ERROR, "Ignored malformed protected launch failure; custody unchanged");
                    return;
                }
                const bool no_effect = failure == NativeLaunchFailure::NO_EFFECT;
                log_error(vm.get(), "", "Protected deployment failed or outcome unknown");
                if (!vm->acknowledge_confidential_action(no_effect ? "NO_EFFECT" : "UNKNOWN"))
                    return;
                if (no_effect)
                    vm->remove_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT");
                if (vmpool->update(vm.get()) != 0)
                {
                    if (no_effect)
                        vm->add_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT", attempt);
                    return;
                }
                vm.reset();
                lcm->trigger_deploy_failed_verified(id, generation, no_effect, reply);
                return;
            }
            string deploy_id;
            const auto* os = vm->get_template_attribute("OS");
            if (!native_launch_receipt(reply.payload, generation, attempt, deploy_id) ||
                !os || !one_util::icasecmp(os->vector_value("UUID"), deploy_id))
            {
                log_error(vm.get(), "", "Protected deployment generation, attempt or UUID acknowledgement mismatch");
                if (!vm->acknowledge_confidential_action("UNKNOWN") || vmpool->update(vm.get()) != 0)
                    return;
                vm.reset();
                // A malformed success has no verified native outcome to
                // consume; both the pending ticket and UNKNOWN remain held.
                return;
            }
            if (!vm->acknowledge_confidential_action("SUCCESS"))
                return;
            const string previous_id = vm->get_deploy_id();
            vm->set_deploy_id(deploy_id);
            vm->remove_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT");
            if (state == VirtualMachine::UNKNOWN)
                vm->set_state(VirtualMachine::BOOT);
            if (vmpool->update(vm.get()) != 0)
            {
                vm->add_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT", attempt);
                vm->set_deploy_id(previous_id);
                vm->set_state(state);
                vm->log("VMM", Log::ERROR, "Protected deployment acknowledgement could not be persisted");
                return;
            }
            vm.reset();
            // The native ticket remains unchanged. Pass only the validated
            // domain identity to its original deploy-id consumer.
            reply.payload = deploy_id;
            lcm->trigger_deploy_verified(id, generation, reply);
            return;
        }
    }

    if (native_launch_pending(vm.get()))
    {
        vm->log("VMM", Log::ERROR, "Native launch kind mismatch; driver custody retained");
        return;
    }
    vm.reset();
    if (reply.status == "SUCCESS")
    {
        std::istringstream input(reply.payload);
        std::string deploy_id;
        input >> deploy_id;
        if (deploy_id.empty() || deploy_id == "-")
        {
            NebulaLog::warn("VMM", "Ignoring malformed native deployment acknowledgement");
            return;
        }
    }
    auto lcm = Nebula::instance().get_lcm();
    if (reply.status == "SUCCESS") lcm->trigger_deploy_success(msg->oid(), reply);
    else lcm->trigger_deploy_failure(msg->oid(), reply);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_shutdown(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
    auto reply = one_drs_driver::parse(msg->type_str(), msg->status(), msg->payload());
    auto vm = vmpool->get(msg->oid());
    if (!one_drs_driver::matches(vm.get(), reply))
    {
        if (vm) vm->log("VMM", Log::WARNING, "Ignoring unbound, stale, or wrong-state native driver reply");
        else NebulaLog::warn("VMM", "Ignoring reply for an unknown native VM");
        return;
    }
    const int id = msg->oid();

    {
        if (memory_encryption::requires_protection(*vm))
        {
            auto lcm = Nebula::instance().get_lcm();
            istringstream input(reply.payload);
            string generation, evidence, trailing;
            input >> generation;
            const auto state = vm->get_lcm_state();
            if (!vm->confidential_generation_matches(generation) ||
                !vm->confidential_action_matches("SHUTDOWN") ||
                (state != VirtualMachine::SHUTDOWN && state != VirtualMachine::SHUTDOWN_POWEROFF &&
                 state != VirtualMachine::SHUTDOWN_UNDEPLOY))
            {
                vm->log("VMM", Log::ERROR, "Ignored unmatched protected shutdown result");
                return;
            }
            input >> evidence;
            const bool verified = reply.status == "SUCCESS" &&
                                  evidence == "CCV1_ABSENT" && !(input >> trailing);
            const bool no_effect = reply.status != "SUCCESS" &&
                                   evidence == "CCV2_NO_EFFECT" && !(input >> trailing);
            if (!vm->acknowledge_confidential_action(verified ? "SUCCESS" : (no_effect ? "NO_EFFECT" : "UNKNOWN")) ||
                vmpool->update(vm.get()) != 0)
                return;
            // Malformed SUCCESS is not a verified domain absence. Keep the
            // outstanding native ticket and the immutable UNKNOWN together.
            if (!verified && reply.status == "SUCCESS")
            {
                vm->log("VMM", Log::ERROR, "Unverified protected absence; retaining driver ticket");
                return;
            }
            vm.reset();
            if (verified)
                lcm->trigger_shutdown_verified(id, generation, reply);
            else
                lcm->trigger_shutdown_failed_verified(id, generation, no_effect, reply);
            return;
        }
    }

    vm.reset();
    auto lcm = Nebula::instance().get_lcm();
    if (reply.status == "SUCCESS") lcm->trigger_shutdown_success(msg->oid(), reply);
    else lcm->trigger_shutdown_failure(msg->oid(), reply);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_reset(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if (auto vm = vmpool->get_ro(id))
        {
            vm->log("VMM", Log::INFO, "VM successfully rebooted-hard.");
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::RESET));
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_reboot(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM successfully rebooted.");
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::REBOOT));
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_cancel(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
    auto reply = one_drs_driver::parse(msg->type_str(), msg->status(), msg->payload());
    auto vm = vmpool->get(msg->oid());
    if (!one_drs_driver::matches(vm.get(), reply))
    {
        if (vm) vm->log("VMM", Log::WARNING, "Ignoring unbound, stale, or wrong-state native driver reply");
        else NebulaLog::warn("VMM", "Ignoring reply for an unknown native VM");
        return;
    }
    const int id = msg->oid();

    {
        if (memory_encryption::requires_protection(*vm))
        {
            auto lcm = Nebula::instance().get_lcm();
            istringstream input(reply.payload);
            string generation, evidence, trailing;
            input >> generation;
            const auto state = vm->get_lcm_state();
            if (!vm->confidential_generation_matches(generation) ||
                !vm->confidential_action_matches("CANCEL") ||
                (state != VirtualMachine::SHUTDOWN && state != VirtualMachine::SHUTDOWN_POWEROFF &&
                 state != VirtualMachine::SHUTDOWN_UNDEPLOY))
            {
                vm->log("VMM", Log::ERROR, "Ignored unmatched protected shutdown result");
                return;
            }
            input >> evidence;
            const bool verified = reply.status == "SUCCESS" &&
                                  evidence == "CCV1_ABSENT" && !(input >> trailing);
            const bool no_effect = reply.status != "SUCCESS" &&
                                   evidence == "CCV2_NO_EFFECT" && !(input >> trailing);
            if (!vm->acknowledge_confidential_action(verified ? "SUCCESS" : (no_effect ? "NO_EFFECT" : "UNKNOWN")) ||
                vmpool->update(vm.get()) != 0)
                return;
            // Malformed SUCCESS is not a verified domain absence. Keep the
            // outstanding native ticket and the immutable UNKNOWN together.
            if (!verified && reply.status == "SUCCESS")
            {
                vm->log("VMM", Log::ERROR, "Unverified protected absence; retaining driver ticket");
                return;
            }
            vm.reset();
            if (verified)
                lcm->trigger_shutdown_verified(id, generation, reply);
            else
                lcm->trigger_shutdown_failed_verified(id, generation, no_effect, reply);
            return;
        }
    }

    vm.reset();
    auto lcm = Nebula::instance().get_lcm();
    if (reply.status == "SUCCESS") lcm->trigger_shutdown_success(msg->oid(), reply);
    else lcm->trigger_shutdown_failure(msg->oid(), reply);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_cleanup(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
    auto reply = one_drs_driver::parse(msg->type_str(), msg->status(), msg->payload());
    auto vm = vmpool->get_ro(msg->oid());
    if (!one_drs_driver::matches(vm.get(), reply))
    {
        if (vm) vm->log("VMM", Log::WARNING, "Ignoring unbound, stale, or wrong-state native driver reply");
        else NebulaLog::warn("VMM", "Ignoring reply for an unknown native VM");
        return;
    }
    vm.reset();
    auto lcm = Nebula::instance().get_lcm();
    lcm->trigger_cleanup_callback(msg->oid(), reply);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_checkpoint(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_save(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
    auto reply = one_drs_driver::parse(msg->type_str(), msg->status(), msg->payload());
    auto vm = vmpool->get_ro(msg->oid());
    if (!one_drs_driver::matches(vm.get(), reply))
    {
        if (vm) vm->log("VMM", Log::WARNING, "Ignoring unbound, stale, or wrong-state native driver reply");
        else NebulaLog::warn("VMM", "Ignoring reply for an unknown native VM");
        return;
    }
    vm.reset();
    auto lcm = Nebula::instance().get_lcm();
    if (reply.status == "SUCCESS") lcm->trigger_save_success(msg->oid(), reply);
    else lcm->trigger_save_failure(msg->oid(), reply);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_restore(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
    auto reply = one_drs_driver::parse(msg->type_str(), msg->status(), msg->payload());
    auto vm = vmpool->get_ro(msg->oid());
    if (!one_drs_driver::matches(vm.get(), reply))
    {
        if (vm) vm->log("VMM", Log::WARNING, "Ignoring unbound, stale, or wrong-state native driver reply");
        else NebulaLog::warn("VMM", "Ignoring reply for an unknown native VM");
        return;
    }
    vm.reset();
    auto lcm = Nebula::instance().get_lcm();
    if (reply.status == "SUCCESS") lcm->trigger_deploy_success(msg->oid(), reply);
    else lcm->trigger_deploy_failure(msg->oid(), reply);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_migrate(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
    auto reply = one_drs_driver::parse(msg->type_str(), msg->status(), msg->payload());
    auto vm = vmpool->get_ro(msg->oid());
    if (!one_drs_driver::matches(vm.get(), reply))
    {
        if (vm) vm->log("VMM", Log::WARNING, "Ignoring unbound, stale, or wrong-state native driver reply");
        else NebulaLog::warn("VMM", "Ignoring reply for an unknown native VM");
        return;
    }
    vm.reset();
    auto lcm = Nebula::instance().get_lcm();
    if (reply.status == "SUCCESS") lcm->trigger_deploy_success(msg->oid(), reply);
    else lcm->trigger_deploy_failure(msg->oid(), reply);
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_attachdisk(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM Disk successfully attached.");

            lcm->trigger_attach_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::ATTACHDISK));

        lcm->trigger_attach_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_detachdisk(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM Disk successfully detached.");

            lcm->trigger_detach_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::DETACHDISK));

        lcm->trigger_detach_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_attachnic(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (auto vm=vmpool->get(id))
    {
        if (vm->has_confidential_recovery_marker() || memory_encryption::requires_protection(*vm))
        {
            std::istringstream in(msg->payload());
            std::string generation,marker,trailing;
            if (vm->get_lcm_state()!=VirtualMachine::HOTPLUG_NIC ||
                !vm->confidential_action_matches("ATTACH_NIC") ||
                !(in>>generation) || !vm->confidential_generation_matches(generation))
                return;
            const bool success=msg->status()=="SUCCESS" &&
                static_cast<bool>(in>>marker) && marker=="CCV1_NIC_ATTACHED" && !(in>>trailing);
            if (!vm->acknowledge_confidential_action(success?"SUCCESS":"UNKNOWN") ||
                vmpool->update(vm.get())!=0)
                return;
            vm.reset();
            if (success) lcm->trigger_attach_nic_success(id);
            return; // never generic NIC cleanup on an uncertain effect
        }
    }

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM NIC Successfully attached.");

            lcm->trigger_attach_nic_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::ATTACHNIC));

        lcm->trigger_attach_nic_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_detachnic(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM NIC Successfully detached.");

            lcm->trigger_detach_nic_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::DETACHNIC));

        lcm->trigger_detach_nic_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_snapshotcreate(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        string hypervisor_id;

        istringstream is(msg->payload());

        is >> hypervisor_id;

        if ( auto vm = vmpool->get(id) )
        {
            vm->update_snapshot_id(hypervisor_id);

            vmpool->update(vm.get());

            vm->log("VMM", Log::INFO, "VM Snapshot successfully created.");

            lcm->trigger_snapshot_create_success(id);
        }
    }
    else
    {
        log_error(msg->oid(), msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::SNAPSHOTCREATE));

        lcm->trigger_snapshot_create_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_snapshotrevert(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM Snapshot successfully reverted.");

            lcm->trigger_snapshot_revert_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::SNAPSHOTREVERT));

        lcm->trigger_snapshot_revert_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_snapshotdelete(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM Snapshot successfully deleted.");

            lcm->trigger_snapshot_delete_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::SNAPSHOTDELETE));

        lcm->trigger_snapshot_delete_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_disksnapshotcreate(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS" )
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM disk snapshot successfully created.");

            lcm->trigger_disk_snapshot_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::DISKSNAPSHOTCREATE));

        lcm->trigger_disk_snapshot_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_disksnapshotrevert(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS")
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM disk state reverted.");

            lcm->trigger_disk_snapshot_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::DISKSNAPSHOTREVERT));

        lcm->trigger_disk_snapshot_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_resizedisk(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS" )
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM disk successfully resized");

            lcm->trigger_disk_resize_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::RESIZEDISK));

        lcm->trigger_disk_resize_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_updateconf(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS" )
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM update conf succesfull.");

            lcm->trigger_update_conf_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::UPDATECONF));

        lcm->trigger_update_conf_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_updatesg(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    int sgid;

    istringstream is(msg->payload());

    is >> sgid;

    if (is.fail())
    {
        NebulaLog::log("VMM", Log::ERROR, "Missing or wrong security group"
                       " id in driver message");
        return;
    }

    SecurityGroupPool* sgpool = Nebula::instance().get_secgrouppool();

    if (auto sg = sgpool->get(sgid))
    {
        if (sg->is_updating(id))
        {
            sg->del_updating(id);

            if (msg->status() == "SUCCESS")
            {
                sg->add_vm(id);
            }
            else
            {
                sg->add_error(id);
            }

            sgpool->update(sg.get());
        }
    }

    if (auto vm = vmpool->get(id))
    {
        if (msg->status() == "SUCCESS")
        {
            vm->log("VMM", Log::INFO, "VM security group updated.");
        }
        else
        {
            log_error(vm.get(), msg->payload(),
                      vm_msg_t::type_str(VMManagerMessages::UPDATESG));

            vmpool->update(vm.get());
        }
    }

    lcm->trigger_updatesg(sgid);
    return;
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_driver_cancel(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_resize(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS" )
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM hotplug resize successful");

            lcm->trigger_resize_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::RESIZE));

        lcm->trigger_resize_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_log(unique_ptr<vm_msg_t> msg)
{
    if (msg->oid() < 0)
    {
        NebulaLog::log("VMM", log_type(msg->status()[0]), msg->payload());
    }
    else if (auto vm = vmpool->get_ro(msg->oid()))
    {
        vm->log("VMM", log_type(msg->status()[0]), msg->payload());
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_backup(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();

    auto lcm = Nebula::instance().get_lcm();

    {
        auto vm = vmpool->get(id);
        if (!vm)
            return;
        if (memory_encryption::requires_protection(*vm))
        {
            std::istringstream in(msg->payload());
            std::string generation, backup_id, backup_size, format, trailing;
            in >> generation;
            if (!vm->confidential_action_matches("BACKUP") ||
                !vm->confidential_generation_matches(generation) ||
                vm->get_lcm_state() != VirtualMachine::BACKUP_POWEROFF ||
                vm->confidential_action_result("SUCCESS") ||
                vm->confidential_action_result("UNKNOWN") ||
                vm->confidential_action_result("NO_EFFECT"))
                return;
            long long size = 0;
            const bool valid = msg->status() == "SUCCESS" &&
                static_cast<bool>(in >> backup_id >> backup_size >> format) &&
                !(in >> trailing) && backup_id.size() >= 1 && backup_id.size() <= 64 &&
                std::all_of(backup_id.begin(), backup_id.end(), [](char c)
                    { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z'); }) &&
                memory_encryption::bounded_decimal(backup_size, 9223372036854775807LL, size) &&
                size > 0 && (format == "raw" || format == "qcow2");
            if (!vm->acknowledge_confidential_action(valid ? "SUCCESS" : "UNKNOWN"))
                return;
            if (valid)
            {
                vm->backups().last_backup_id(backup_id);
                vm->backups().last_backup_size(backup_size);
                vm->backups().last_backup_format(format);
            }
            if (vmpool->update(vm.get()) != 0 || !valid)
                return;
            // A duplicate ACK may not dispatch another image allocation.
            vm.reset();
            lcm->trigger_backup_success(id, generation);
            return;
        }
    }

    if (msg->status() == "SUCCESS")
    {
        string backup_id;
        string backup_size;
        string backup_format;

        istringstream is(msg->payload());

        is >> backup_id;

        is >> backup_size;

        if (!(is >> backup_format)) //Default to raw if not provided by driver
        {
            backup_format = "raw";
        }

        if ( auto vm = vmpool->get(id) )
        {
            vm->backups().last_backup_id(backup_id);

            vm->backups().last_backup_size(backup_size);

            vm->backups().last_backup_format(backup_format);

            vmpool->update(vm.get());

            vm->log("VMM", Log::INFO, "VM backup successfully created.");

            lcm->trigger_backup_success(id);
        }
    }
    else
    {
        log_error(msg->oid(), msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::BACKUP));

        lcm->trigger_backup_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_updatenic(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    int vnid;

    istringstream is(msg->payload());

    is >> vnid;

    if (is.fail())
    {
        NebulaLog::log("VMM", Log::ERROR, "Missing or wrong Virtual Network"
                       " id in driver message");
        return;
    }

    auto vnpool = Nebula::instance().get_vnpool();

    if (auto vn = vnpool->get(vnid))
    {
        if (vn->is_updating(id))
        {
            vn->del_updating(id);

            if (msg->status() == "SUCCESS")
            {
                vn->add_updated(id);
            }
            else
            {
                vn->add_error(id);

                vn->set_state(VirtualNetwork::UPDATE_FAILURE);
            }

            vnpool->update(vn.get());
        }
    }

    if (auto vm = vmpool->get(id))
    {
        if (msg->status() == "SUCCESS")
        {
            vm->remove_template_attribute("VNET_UPDATE");
            vm->log("VMM", Log::INFO, "VM nic updated.");
        }
        else
        {
            log_error(vm.get(), msg->payload(),
                      vm_msg_t::type_str(VMManagerMessages::UPDATENIC));
        }

        if (vm->get_lcm_state() == VirtualMachine::HOTPLUG_NIC)
        {
            vm->set_state(VirtualMachine::RUNNING);
        }
        else
        {
            NebulaLog::warn("VMM", "Received 'update nic' result, but VM "
                            + to_string(id) + " is in wrong state " + vm->state_str());
        }

        vmpool->update(vm.get());
    }

    if (vnid != -1)
    {
        lcm->trigger_updatevnet(vnid);
    }

    return;
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_exec(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS" )
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM command execution successful");

            lcm->trigger_exec_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::EXEC));

        lcm->trigger_exec_failure(id);
    }
}

/* -------------------------------------------------------------------------- */

void VirtualMachineManager::_exec_cancel(unique_ptr<vm_msg_t> msg)
{
    log_message(msg.get());

    int id = msg->oid();
    auto lcm = Nebula::instance().get_lcm();

    if (!check_vm_state(id, msg.get()))
    {
        return;
    }

    if (msg->status() == "SUCCESS" )
    {
        if ( auto vm = vmpool->get_ro(id) )
        {
            vm->log("VMM", Log::INFO, "VM command execution cancelled successfully");

            lcm->trigger_exec_cancel_success(id);
        }
    }
    else
    {
        log_error(id, msg->payload(),
                  vm_msg_t::type_str(VMManagerMessages::EXEC_CANCEL));

        lcm->trigger_exec_cancel_failure(id);
    }
}
