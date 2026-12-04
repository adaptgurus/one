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

// The same native marker test is used by scheduler dispatch, the legacy
// conditional route and its read-only ownership discovery. Any malformed
// or partially populated enrollment marker belongs to protected custody.
inline bool enrollment_guard_required(const Host& host)
{
    for (const auto* name : {"LAYERSENTRY_ENROLLMENT_ID", "LAYERSENTRY_SITE",
         "LAYERSENTRY_MACHINE_ID", "LAYERSENTRY_CONFIG_SHA256",
         "LAYERSENTRY_PROMOTION_STATE", "LAYERSENTRY_PROMOTED_CLUSTER_ID",
         "LAYERSENTRY_NETWORK_MODE"})
    {
        std::vector<const SingleAttribute*> scalar;
        std::vector<const VectorAttribute*> vector;
        host.get_template_attribute(name, scalar);
        host.get_template_attribute(name, vector);
        if (!scalar.empty() || !vector.empty()) return true;
    }
    return false;
}

// An ownership classification, not an admission or fencing receipt.
// Production recovery is owned by the native C3 producer even on an
// unmarked host. Invalid/ambiguous configuration cannot select legacy.
inline const char* recovery_owner(const Host& host, const Cluster& cluster,
                                 const std::string& guardian)
{
    bool production=false;
    std::string error;
    if (host.get_cluster_id()!=cluster.get_oid() ||
        (!guardian.empty() && guardian!="v1") ||
        !policy(cluster,production,error)) return "HELD";
    if (enrollment_guard_required(host) && guardian.empty()) return "HELD";
    if (production) return "NATIVE_C3";
    if (!guardian.empty()) return "HELD";
    return "LEGACY_CONDITIONAL";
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

// The native template is a multimap. Reading only its first scalar would
// disagree with the optimizer and inventory on duplicate or vector tags.
inline bool environment(const VirtualMachine& vm, std::string& value)
{
    value.clear();
    std::vector<const SingleAttribute*> values;
    std::vector<const VectorAttribute*> malformed;
    vm.get_user_template_attribute("LAYERSENTRY_ENVIRONMENT", values);
    vm.get_user_template_attribute("LAYERSENTRY_ENVIRONMENT", malformed);
    if (!malformed.empty() || values.size() > 1) return false;
    if (!values.empty()) value = values.front()->value();
    return true;
}

// Native ONEDRS_BLOCKED is a migration exclusion, not a resource or
// recovery exemption. Unknown, duplicate and vector values cannot grant
// permission to perform a discretionary DRS move.
inline bool migration_blocked(const VirtualMachine& vm)
{
    std::vector<const SingleAttribute*> values;
    std::vector<const VectorAttribute*> malformed;
    vm.get_user_template_attribute("ONEDRS_BLOCKED",values);
    vm.get_user_template_attribute("ONEDRS_BLOCKED",malformed);
    if (!malformed.empty() || values.size()>1) return true;
    if (values.empty()) return false;
    std::string value=one_util::trim(values.front()->value());
    one_util::toupper(value);
    return value!="" && value!="NO" && value!="FALSE" && value!="0";
}

inline bool selected(const VirtualMachine& vm)
{
    std::string value;
    // No missing-tag default and no substring/case folding of an authority tag.
    return environment(vm,value) && value == "production";
}

inline bool eligible(const VirtualMachine& vm, const Cluster& cluster, std::string& error)
{
    bool only = false;
    if (!policy(cluster, only, error)) return false;
    if (only && !selected(vm))
    { error = "Native production policy requires one exact LAYERSENTRY_ENVIRONMENT=production scalar"; return false; }
    return true;
}

// Reuse the matching policy for final scheduler dispatch. Production-only
// selection applies to optimization and failed-source recovery, not a new
// deployment or an ordinary global live maintenance reschedule.
inline bool scheduled_target(const VirtualMachine& vm, const Host& host,
                             const Cluster& cluster, bool selective,
                             std::string& error)
{
    bool production = false;
    if (!policy(cluster, production, error)) return false;
    if (host.get_cluster_id() != cluster.get_oid() ||
        host.get_state() != Host::MONITORED || !host_ready(host, production))
    {
        error = "Native destination is not DRS-ready under the current cluster policy";
        return false;
    }
    if (selective && production && !selected(vm))
    {
        error = "Native production dispatch requires one exact production tag";
        return false;
    }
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
