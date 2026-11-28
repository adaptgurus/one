#ifndef ONE_DRS_AUTOMATION_POLICY_H_
#define ONE_DRS_AUTOMATION_POLICY_H_

#include "Attribute.h"
#include "OneDRSAutomationRuntime.h"
#include "OneDRSBenefitPolicy.h"

namespace one_drs_automation_policy
{
// Match the existing native Cluster validator's stored representation. This
// lets the checked update compare an incoming policy before it mutates the
// cluster, while ordinary validation/readback binds the same final bytes.
// Unknown fields remain in the map and are bound without normalization.
inline std::string sha256(const VectorAttribute* policy)
{
    if (!policy) return {};
    auto values = policy->value();
    values.erase("AUTOMATION"); // The record scopes permitted modes separately.
    for (const auto* name : {
        "BENEFIT_GATE_ENABLED", "PRODUCTION_ONLY", "POLICY", "MIGRATION_THRESHOLD",
        "HOST_MIGRATION_THRESHOLD", "DS_MIGRATION_THRESHOLD", "ENABLED",
        "FAILURE_DOMAIN_SPREAD", "REQUIRE_FAILURE_DOMAIN_LABELS",
        "COMBINED_FAILURE_MODES", "HOST_FAILURE_TOLERANCE",
        "FAILURE_DOMAIN_TOLERANCE", "MIGRATION_COOLDOWN_SECONDS",
        "MIN_HEALTHY_HOSTS", "MAX_FAILURE_SCENARIOS", "MAX_GROUP_MIGRATIONS",
        "ALLOW_PLACEMENT_OVERRIDE", "MAX_PLACEMENT_OVERRIDE_SECONDS",
        "CPU_RESERVE_PERCENT", "MEMORY_RESERVE_PERCENT", "CPU_USAGE_WEIGHT",
        "CPU_WEIGHT", "MEMORY_WEIGHT", "NET_WEIGHT", "DISK_WEIGHT", "PREDICTIVE"})
    {
        auto value = values.find(name);
        if (value == values.end()) continue;
        auto normalized = one_util::trim(value->second);
        one_util::tolower(normalized);
        // Cluster::validate_field only replaces nonempty normalized values.
        if (!normalized.empty()) value->second = std::move(normalized);
    }
    VectorAttribute normalized("ONE_DRS", values);
    std::ostringstream xml;
    normalized.to_xml(xml);
    return one_drs_automation_runtime::sha256(xml.str());
}

inline bool benefit_enabled(const VectorAttribute* policy)
{
    return policy && one_drs_benefit::enabled(
        one_util::trim(policy->vector_value("BENEFIT_GATE_ENABLED")));
}
}
#endif

