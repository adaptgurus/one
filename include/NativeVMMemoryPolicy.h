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
#include "NativeLaunchReceipt.h"
#include "VirtualMachine.h"
#include "NebulaUtil.h"

// Read persisted native TEMPLATE, not user-supplied USER_TEMPLATE labels.
inline MemoryEncryptionMode native_vm_memory_mode(const VirtualMachine* vm)
{
    std::vector<const VectorAttribute*> modes, raw;
    std::vector<const SingleAttribute*> scalars;

    vm->get_template_attribute("MEMORY_ENCRYPTION", modes);
    vm->get_template_attribute("MEMORY_ENCRYPTION", scalars);

    const auto requested = memory_encryption_mode(modes.size(), scalars.size(),
                           modes.empty() ? "" : modes.front()->vector_value("TYPE"));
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

inline bool native_vm_allows_memory_transfer(const VirtualMachine* vm)
{
    return memory_encryption_allows_memory_transfer(native_vm_memory_mode(vm));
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

#endif /* NATIVE_VM_MEMORY_POLICY_H_ */
