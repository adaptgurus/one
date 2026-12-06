/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MEMORY_ENCRYPTION_PROFILE_H_
#define MEMORY_ENCRYPTION_PROFILE_H_

#include "Attribute.h"

#include <cstddef>
#include <ctime>
#include <string>
#include <set>
#include <vector>

// Only the exact native 7.4 KVM launch modes implemented by this driver.
// Detection of a newer hardware mode is not permission to launch it.
namespace memory_encryption
{
enum class Profile { NONE, SEV, SEV_ES, INVALID };

inline Profile classify(std::size_t blocks, std::size_t scalars,
                        std::size_t fields, const std::string& type)
{
    if (scalars != 0 || blocks > 1)
        return Profile::INVALID;
    if (blocks == 0)
        return Profile::NONE;
    if (fields != 1)
        return Profile::INVALID;
    if (type == "SEV")
        return Profile::SEV;
    if (type == "SEV-ES")
        return Profile::SEV_ES;
    return Profile::INVALID;
}

inline Profile from_attributes(const std::vector<const VectorAttribute*>& blocks,
                               const std::vector<const SingleAttribute*>& scalars)
{
    if (blocks.empty())
        return classify(0, scalars.size(), 0, "");
    return classify(blocks.size(), scalars.size(), blocks.front()->value().size(),
                    blocks.front()->vector_value("TYPE"));
}

template<typename VM>
Profile from_vm(const VM& vm)
{
    std::vector<const VectorAttribute*> blocks;
    std::vector<const SingleAttribute*> scalars;
    vm.get_template_attribute("MEMORY_ENCRYPTION", blocks);
    vm.get_template_attribute("MEMORY_ENCRYPTION", scalars);
    return from_attributes(blocks, scalars);
}

// NONE is ordinary only when the authoritative native template has no
// encryption vector. Invalid or unsupported encryption requests must not
// enter an unqualified lifecycle path.
inline bool requires_protection(Profile profile)
{
    return profile != Profile::NONE;
}

template<typename VM>
bool requires_protection(const VM& vm)
{
    return requires_protection(from_vm(vm));
}

inline const char* configured_name(Profile profile)
{
    switch (profile)
    {
        case Profile::NONE: return "STANDARD";
        case Profile::SEV: return "SEV";
        case Profile::SEV_ES: return "SEV-ES";
        default: return "UNKNOWN";
    }
}

inline bool allocation_allowed(Profile profile, bool on_hold)
{
    return profile == Profile::NONE ||
           ((profile == Profile::SEV || profile == Profile::SEV_ES) && on_hold);
}

inline bool lifecycle_unqualified(Profile profile, const std::string& operation,
                                  std::string& error)
{
    if (!requires_protection(profile))
        return false;
    error = "Operation " + operation +
            " is not qualified for the native memory-encryption profile";
    return true;
}

template<typename VM>
bool lifecycle_unqualified(const VM& vm, const std::string& operation,
                           std::string& error)
{
    return lifecycle_unqualified(from_vm(vm), operation, error);
}

template<typename T>
Profile from_template(const T& tmpl)
{
    std::vector<const VectorAttribute*> blocks;
    std::vector<const SingleAttribute*> scalars;
    tmpl.get("MEMORY_ENCRYPTION", blocks);
    tmpl.get("MEMORY_ENCRYPTION", scalars);
    return from_attributes(blocks, scalars);
}

template<typename T>
bool has_encryption_attribute(const T& tmpl)
{
    std::vector<const VectorAttribute*> blocks;
    std::vector<const SingleAttribute*> scalars;
    tmpl.get("MEMORY_ENCRYPTION", blocks);
    tmpl.get("MEMORY_ENCRYPTION", scalars);
    return !blocks.empty() || !scalars.empty();
}

// System-host probes run every 600 seconds by default. A bounded 900-second
// validity window allows ordinary probe jitter but fails closed on stale data.
// Native legacy driver baseline; a different memtune limit needs an
// explicitly qualified profile rather than unaccounted host overhead.
constexpr int LEGACY_OVERHEAD_MIB = 256;
constexpr long long LEGACY_OVERHEAD_KIB = 1024LL * LEGACY_OVERHEAD_MIB;
constexpr long long MAX_OBSERVATION_AGE = 900;
constexpr long long MAX_CLOCK_SKEW = 30;

constexpr const char* HOST_OBSERVATION_FIELDS[] = {
    "MEMORY_ENCRYPTION", "MEMORY_ENCRYPTION_PROBE_STATUS",
    "MEMORY_ENCRYPTION_RUNTIME_CHECK",
    "MEMORY_ENCRYPTION_SEV", "MEMORY_ENCRYPTION_SEV_ES",
    "MEMORY_ENCRYPTION_SEV_SNP_DETECTED", "MEMORY_ENCRYPTION_TDX_DETECTED",
    "MEMORY_ENCRYPTION_SEV_MAX_GUESTS", "MEMORY_ENCRYPTION_SEV_ES_MAX_GUESTS",
    "MEMORY_ENCRYPTION_PROBED_AT", "MEMORY_ENCRYPTION_RECEIVED_AT"
};

inline const char* capability_field(Profile profile)
{
    if (profile == Profile::SEV)
        return "MEMORY_ENCRYPTION_SEV";
    if (profile == Profile::SEV_ES)
        return "MEMORY_ENCRYPTION_SEV_ES";
    return nullptr;
}

inline bool fresh_observation(long long observed, long long received, long long now)
{
    return observed > 0 && received > 0 && now > 0 &&
           observed <= now + MAX_CLOCK_SKEW && received <= now &&
           now - observed <= MAX_OBSERVATION_AGE &&
           now - received <= MAX_OBSERVATION_AGE &&
           observed <= received + MAX_CLOCK_SKEW;
}

template<typename Host>
bool host_reports_profile(const Host& host, Profile profile, long long now)
{
    const char* field = capability_field(profile);
    if (!field)
        return false;
    std::string status;
    std::string capability;
    std::string runtime_check;
    long long observed = 0;
    long long received = 0;
    long long maximum = 0;
    const char* capacity = profile == Profile::SEV ?
                           "MEMORY_ENCRYPTION_SEV_MAX_GUESTS" :
                           "MEMORY_ENCRYPTION_SEV_ES_MAX_GUESTS";
    return host.get_template_attribute("MEMORY_ENCRYPTION_PROBE_STATUS", status) &&
           status == "OK" &&
           host.get_template_attribute("MEMORY_ENCRYPTION_RUNTIME_CHECK", runtime_check) &&
           runtime_check == "V1" &&
           host.get_template_attribute(field, capability) && capability == "YES" &&
           host.get_template_attribute(capacity, maximum) &&
           maximum > 0 && maximum <= 4294967295LL &&
           host.get_template_attribute("MEMORY_ENCRYPTION_PROBED_AT", observed) &&
           host.get_template_attribute("MEMORY_ENCRYPTION_RECEIVED_AT", received) &&
           fresh_observation(observed, received, now);
}

inline Profile reservation_profile(int id, const std::set<int>& standard,
                                   const std::set<int>& sev, const std::set<int>& sev_es)
{
    const bool ordinary = standard.count(id) != 0;
    const bool legacy = sev.count(id) != 0;
    const bool encrypted_state = sev_es.count(id) != 0;
    if (static_cast<int>(ordinary) + static_cast<int>(legacy) +
            static_cast<int>(encrypted_state) != 1)
        return Profile::INVALID;
    if (ordinary)
        return Profile::NONE;
    return legacy ? Profile::SEV : Profile::SEV_ES;
}

// maxGuests and maxESGuests describe independent hardware context pools.
// Charge unclassified assignments against BOTH pools. Never count a legacy
// assignment as known ordinary merely because its ledger entry is absent.
inline long long contexts_in_use(Profile profile, const std::set<int>& assigned,
                                 const std::set<int>& standard,
                                 const std::set<int>& sev,
                                 const std::set<int>& sev_es)
{
    long long used = 0;
    for (int id : assigned)
    {
        const auto reserved = reservation_profile(id, standard, sev, sev_es);
        if (reserved == profile || reserved == Profile::INVALID)
            ++used;
    }
    return used;
}

inline bool context_limit_allows(long long used, long long unmanaged,
                                 long long limit, bool already_reserved)
{
    if (used < 0 || unmanaged < 0 || limit <= 0 || used > limit ||
            unmanaged > limit - used)
        return false;
    return already_reserved || used + unmanaged < limit;
}

inline bool valid_for_driver(Profile profile, const std::string& driver)
{
    return profile == Profile::NONE ||
           ((profile == Profile::SEV || profile == Profile::SEV_ES) &&
            driver == "kvm");
}
}

#endif
