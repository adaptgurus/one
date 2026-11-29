#ifndef ONE_DRS_PRODUCTION_H_
#define ONE_DRS_PRODUCTION_H_

#include "Cluster.h"
#include "Host.h"
#include "NebulaUtil.h"
#include "VirtualMachine.h"

// Selection is independent of capacity accounting. Surviving resident VMs of
// every environment remain commitments in the native reserve input.
namespace one_drs_production
{
inline bool policy(const Cluster& cluster, bool& only, std::string& error)
{
    only = false;
    // template_xml() is an attribute fragment, not a TEMPLATE document.
    // Read the authoritative typed vector without reparsing XML fragments.
    std::vector<const VectorAttribute*> policies;
    std::vector<const SingleAttribute*> malformed;
    cluster.get_template_attribute("ONE_DRS", policies);
    cluster.get_template_attribute("ONE_DRS", malformed);
    if (!malformed.empty() || policies.size() > 1)
    { error = "Ambiguous native production workload policy"; return false; }
    if (policies.empty()) return true;
    const auto& fields = policies.front()->value();
    const auto flag = fields.find("PRODUCTION_ONLY");
    if (flag == fields.end()) return true; // Legacy absent flag remains compatible.
    std::string value = one_util::trim(flag->second);
    one_util::toupper(value);
    if (value != "YES" && value != "NO")
    { error = "PRODUCTION_ONLY must explicitly be YES or NO"; return false; }
    only = value == "YES";
    return true;
}

// Both historical readiness names describe the same admission boundary.
// An explicit denial, duplicate or malformed value dominates any affirmative.
// Production requires at least one affirmative; legacy unlabelled hosts retain
// their existing eligibility when no readiness field is present.
inline bool host_ready(const Host& host, bool require_explicit)
{
    bool affirmative = false;
    for (const auto* name : {"DRS_READY", "LAYERSENTRY_DRS_READY"})
    {
        std::vector<const SingleAttribute*> values;
        std::vector<const VectorAttribute*> malformed;
        host.get_template_attribute(name, values);
        host.get_template_attribute(name, malformed);
        if (!malformed.empty() || values.size() > 1) return false;
        if (values.empty()) continue;
        std::string value = one_util::trim(values.front()->value());
        one_util::toupper(value);
        if (value != "YES" && value != "TRUE" && value != "1") return false;
        affirmative = true;
    }
    return affirmative || !require_explicit;
}

inline std::string environment(const VirtualMachine& vm)
{
    std::string value;
    vm.get_user_template_attribute("LAYERSENTRY_ENVIRONMENT", value);
    return value;
}

inline bool selected(const VirtualMachine& vm)
{
    // No missing-tag default and no substring/case folding of an authority tag.
    return environment(vm) == "production";
}

inline bool eligible(const VirtualMachine& vm, const Cluster& cluster, std::string& error)
{
    bool only = false;
    if (!policy(cluster, only, error)) return false;
    if (only && !selected(vm))
    { error = "Native production policy requires LAYERSENTRY_ENVIRONMENT=production"; return false; }
    return true;
}

inline const char* capability_xml()
{
    return "<ONE_DRS_PRODUCTION_CAPABILITIES><VERSION>1</VERSION>"
        "<SELECTOR>EXACT_USER_TEMPLATE_PRODUCTION</SELECTOR>"
        "<ACCOUNTING>ALL_SURVIVING_RESIDENTS</ACCOUNTING>"
        "<RECOVERY>NATIVE_FENCED_PRODUCTION_ONLY</RECOVERY>"
        "<CASCADE>HOLD_OPTIMIZATION_REVALIDATE_RECOVERY</CASCADE>"
        "<FENCING>DUAL_AUTHORITY_PHYSICAL_EVIDENCE_V3_SURVIVOR_SCOPE</FENCING>"
        "</ONE_DRS_PRODUCTION_CAPABILITIES>";
}
}
#endif
