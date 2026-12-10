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
#ifndef NATIVE_VM_MEMORY_POLICY_H_
#define NATIVE_VM_MEMORY_POLICY_H_

#include "KVMRawMemoryBoundary.h"
#include "MemoryEncryptionProfile.h"
#include "NativeLaunchReceipt.h"
#include "NativeGPUReleaseSeal.h"
#include "VirtualMachine.h"
#include "NebulaUtil.h"

// Read persisted native TEMPLATE, not user-supplied USER_TEMPLATE labels.
inline MemoryEncryptionMode native_vm_memory_mode(const VirtualMachine* vm)
{
    std::vector<const VectorAttribute*> modes, raw;
    std::vector<const SingleAttribute*> scalars;

    vm->get_template_attribute("MEMORY_ENCRYPTION", modes);
    vm->get_template_attribute("MEMORY_ENCRYPTION", scalars);

    // Reuse the stricter original confidential parser: extra fields and
    // ambiguous profiles never become an ordinary native mode.
    const auto profile = memory_encryption::from_attributes(modes, scalars);
    const auto requested = profile == memory_encryption::Profile::NONE ? MemoryEncryptionMode::NONE :
                           profile == memory_encryption::Profile::SEV ? MemoryEncryptionMode::SEV :
                           profile == memory_encryption::Profile::SEV_ES ? MemoryEncryptionMode::SEV_ES :
                           MemoryEncryptionMode::INVALID;
    std::vector<const VectorAttribute*> imported_vectors, pci_vectors;
    std::vector<const SingleAttribute*> imported_scalars, pci_scalars;
    vm->get_template_attribute("IMPORTED", imported_vectors);
    vm->get_template_attribute("IMPORTED", imported_scalars);
    vm->get_template_attribute("PCI", pci_vectors);
    vm->get_template_attribute("PCI", pci_scalars);

    std::string imported_value;
    const bool imported = !imported_vectors.empty() ||
                          imported_scalars.size() > 1 ||
                          (!imported_scalars.empty() &&
                           (!vm->get_template_attribute("IMPORTED", imported_value) ||
                            imported_value != "NO"));
    const auto mode = memory_encryption_configuration_mode(requested, imported,
                      !pci_vectors.empty() || !pci_scalars.empty());

    if (mode == MemoryEncryptionMode::INVALID)
    {
        return mode;
    }

    // Older native VMs may contain a RAW extension not admitted by the
    // current parser. Such a template is ambiguous, never ordinary.
    vm->get_template_attribute("RAW", raw);

    for (const auto* fragment : raw)
    {
        if (one_util::icasecmp(fragment->vector_value("TYPE"), "KVM") &&
                !kvm_raw_memory_safe(fragment->vector_value("DATA"), mode))
        {
            return MemoryEncryptionMode::INVALID;
        }
    }

    return mode;
}

// An outstanding native attempt persists in TEMPLATE across controller
// restarts. Even malformed records block replay; USER_TEMPLATE is irrelevant.
inline bool native_launch_pending(const VirtualMachine* vm)
{
    std::vector<const VectorAttribute*> vectors;
    std::vector<const SingleAttribute*> scalars;
    vm->get_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT", vectors);
    vm->get_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT", scalars);
    return !vectors.empty() || !scalars.empty();
}

inline std::string native_launch_pending_token(const VirtualMachine* vm)
{
    std::vector<const VectorAttribute*> vectors;
    std::vector<const SingleAttribute*> scalars;
    vm->get_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT", vectors);
    vm->get_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT", scalars);
    std::string token;
    if (!vectors.empty() || scalars.size() != 1 ||
        !vm->get_template_attribute("LS_NATIVE_LAUNCH_ATTEMPT", token) ||
        !native_launch_uuid(token))
    {
        return {};
    }
    return token;
}

inline bool native_vm_has_attribute(const VirtualMachine* vm, const std::string& name)
{
    std::vector<const VectorAttribute*> vectors;
    std::vector<const SingleAttribute*> scalars;
    vm->get_template_attribute(name, vectors);
    vm->get_template_attribute(name, scalars);
    return !vectors.empty() || !scalars.empty();
}

inline bool native_vm_exact_scalar(const VirtualMachine* vm,
        const std::string& name, std::string& value)
{
    std::vector<const VectorAttribute*> vectors;
    std::vector<const SingleAttribute*> scalars;
    vm->get_template_attribute(name, vectors);
    vm->get_template_attribute(name, scalars);
    return vectors.empty() && scalars.size() == 1 &&
           vm->get_template_attribute(name, value);
}

inline bool native_gpu_guarded(const VirtualMachine* vm)
{
    return native_vm_has_attribute(vm, "LS_V7_GPU_CREATE_ID") ||
           native_vm_has_attribute(vm, "LS_V7_GPU_RELEASE_SEAL") ||
           native_vm_has_attribute(vm, "LS_V7_GPU_REQUEST_HASH");
}

inline bool native_vm_requires_gpu_lifecycle_qualification(const VirtualMachine* vm)
{
    if (native_gpu_guarded(vm))
    {
        return true;
    }
    std::vector<const VectorAttribute*> pci;
    std::vector<const SingleAttribute*> scalars;
    vm->get_template_attribute("PCI",pci);
    vm->get_template_attribute("PCI",scalars);
    if (!scalars.empty())
    {
        return true;
    }
    for (const auto* attr : pci)
    {
        if (native_pci_requires_qualified_lifecycle(attr->value()))
        {
            return true;
        }
    }
    return false;
}

inline bool native_vm_allows_memory_transfer(const VirtualMachine* vm)
{
    return !native_launch_pending(vm) &&
           memory_encryption_allows_memory_transfer(native_vm_memory_mode(vm)) &&
           !native_vm_requires_gpu_lifecycle_qualification(vm);
}

// Legacy in-flight checkpoint/migration states cannot be replayed or
// declared successful through the generic manual recovery route.
inline bool native_vm_has_unqualified_memory_recovery(const VirtualMachine* vm)
{
    if (native_vm_allows_memory_transfer(vm) ||
        vm->get_state()!=VirtualMachine::ACTIVE)
    {
        return false;
    }
    switch (vm->get_lcm_state())
    {
        case VirtualMachine::MIGRATE:
        case VirtualMachine::SAVE_STOP:
        case VirtualMachine::SAVE_SUSPEND:
        case VirtualMachine::SAVE_MIGRATE:
        case VirtualMachine::BOOT_MIGRATE:
        case VirtualMachine::BOOT_MIGRATE_FAILURE:
        case VirtualMachine::BOOT_SUSPENDED:
        case VirtualMachine::BOOT_STOPPED:
        case VirtualMachine::BOOT_STOPPED_FAILURE:
        case VirtualMachine::PROLOG_RESUME:
        case VirtualMachine::PROLOG_RESUME_FAILURE:
        case VirtualMachine::PROLOG_MIGRATE:
        case VirtualMachine::PROLOG_MIGRATE_FAILURE:
        case VirtualMachine::PROLOG_MIGRATE_POWEROFF:
        case VirtualMachine::PROLOG_MIGRATE_POWEROFF_FAILURE:
        case VirtualMachine::PROLOG_MIGRATE_SUSPEND:
        case VirtualMachine::PROLOG_MIGRATE_SUSPEND_FAILURE:
        case VirtualMachine::PROLOG_MIGRATE_UNKNOWN:
        case VirtualMachine::PROLOG_MIGRATE_UNKNOWN_FAILURE:
        case VirtualMachine::EPILOG_STOP:
        case VirtualMachine::EPILOG_STOP_FAILURE:
            return true;
        default:
            return false;
    }
}

inline bool native_vm_allows_pci_change(const VirtualMachine* vm,
        const VectorAttribute* device)
{
    return device && native_vm_allows_memory_transfer(vm) &&
           !native_pci_requires_qualified_lifecycle(device->value());
}

inline std::string native_gpu_current_seal(const VirtualMachine* vm)
{
    std::string create_id, template_id;
    std::vector<const VectorAttribute*> pci;
    std::vector<const SingleAttribute*> scalars;
    if (!native_vm_exact_scalar(vm, "LS_V7_GPU_CREATE_ID", create_id) ||
        !native_vm_exact_scalar(vm, "TEMPLATE_ID", template_id) ||
        native_vm_memory_mode(vm) != MemoryEncryptionMode::NONE ||
        native_vm_has_attribute(vm, "RAW") || native_vm_has_attribute(vm, "IMPORTED") ||
        native_launch_pending(vm) || !vm->get_deploy_id().empty())
    {
        return {};
    }
    vm->get_template_attribute("PCI", pci);
    vm->get_template_attribute("PCI", scalars);
    if (!scalars.empty())
    {
        return {};
    }
    std::vector<NativeGPUSelector> selectors;
    for (const auto* attr : pci)
    {
        selectors.push_back(attr->value());
    }
    const auto bytes = native_gpu_release_bytes(vm->get_oid(), vm->get_uid(),
            vm->get_gid(), vm->get_name(), template_id, create_id, selectors);
    return bytes.empty() ? std::string{} : one_util::sha256_digest(bytes);
}

inline bool native_gpu_release_matches(const VirtualMachine* vm)
{
    std::string expected;
    return native_vm_exact_scalar(vm, "LS_V7_GPU_RELEASE_SEAL", expected) &&
           native_gpu_hex(expected, 64) && expected == native_gpu_current_seal(vm);
}

#endif /* NATIVE_VM_MEMORY_POLICY_H_ */
