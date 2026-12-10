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
#ifndef MEMORY_ENCRYPTION_MODE_H_
#define MEMORY_ENCRYPTION_MODE_H_

#include <charconv>
#include <cstddef>
#include <system_error>
#include <string>

// Only modes with an explicit native KVM launch implementation are admitted.
// Host capability discovery alone does not imply launch support.
enum class MemoryEncryptionMode
{
    NONE, SEV, SEV_ES, INVALID
};

inline MemoryEncryptionMode memory_encryption_mode(std::size_t vectors,
        std::size_t scalars, const std::string& type)
{
    if (scalars != 0 || vectors > 1)
    {
        return MemoryEncryptionMode::INVALID;
    }

    if (vectors == 0)
    {
        return type.empty() ? MemoryEncryptionMode::NONE :
               MemoryEncryptionMode::INVALID;
    }

    if (type == "SEV")
    {
        return MemoryEncryptionMode::SEV;
    }

    if (type == "SEV-ES")
    {
        return MemoryEncryptionMode::SEV_ES;
    }

    return MemoryEncryptionMode::INVALID;
}

// An imported domain has no authoritative native launch observation. The
// joint confidential CPU/device profile is separately qualified.
inline MemoryEncryptionMode memory_encryption_configuration_mode(
        MemoryEncryptionMode mode, bool imported, bool pci_present)
{
    if (imported || (pci_present && mode != MemoryEncryptionMode::NONE))
    {
        return MemoryEncryptionMode::INVALID;
    }
    return mode;
}

// No memory-bearing lifecycle operation is qualified for a confidential
// or malformed encryption mode. Ordinary VMs keep native behavior.
inline bool memory_encryption_allows_memory_transfer(MemoryEncryptionMode mode)
{
    return mode == MemoryEncryptionMode::NONE;
}

// Explicit host capability is necessary but is not hardware attestation or
// capacity reservation. Never infer a legacy mode from a highest-mode label.
inline bool memory_encryption_host_eligible(MemoryEncryptionMode mode,
        const std::string& status, const std::string& sev,
        const std::string& sev_es, const std::string& observed_at,
        long long now, long long max_age)
{
    if (mode == MemoryEncryptionMode::NONE)
    {
        return true;
    }

    if (mode == MemoryEncryptionMode::INVALID || status != "OK" ||
            max_age <= 0 || observed_at.empty())
    {
        return false;
    }

    long long observed = 0;
    const auto result = std::from_chars(observed_at.data(),
                        observed_at.data() + observed_at.size(), observed);

    if (result.ec != std::errc() ||
            result.ptr != observed_at.data() + observed_at.size() ||
            observed <= 0 || now < observed || now - observed > max_age)
    {
        return false;
    }

    return mode == MemoryEncryptionMode::SEV ? sev == "YES" :
           mode == MemoryEncryptionMode::SEV_ES && sev_es == "YES";
}

#endif /* MEMORY_ENCRYPTION_MODE_H_ */
