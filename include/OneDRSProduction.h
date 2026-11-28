#ifndef ONE_DRS_PRODUCTION_H_
#define ONE_DRS_PRODUCTION_H_

#include "Cluster.h"
#include "ObjectXML.h"
#include "NebulaUtil.h"
#include "VirtualMachine.h"

// Selection is independent of capacity accounting. Surviving resident VMs of
// every environment remain commitments in the native reserve input.
namespace one_drs_production
{
inline bool policy(const Cluster& cluster, bool& only, std::string& error)
{
    only = false;
    std::string body, value;
    cluster.template_xml(body);
    ObjectXML xml(body);
    const auto count = xml.count_nodes("/TEMPLATE/ONE_DRS/PRODUCTION_ONLY");
    if (count == 0) return true; // Existing non-production policy stays compatible.
    if (count != 1 || xml.xpath(value, "/TEMPLATE/ONE_DRS/PRODUCTION_ONLY", "") != 0)
    { error = "Ambiguous native production workload policy"; return false; }
    value = one_util::trim(value);
    one_util::toupper(value);
    if (value != "YES" && value != "NO")
    { error = "PRODUCTION_ONLY must explicitly be YES or NO"; return false; }
    only = value == "YES";
    return true;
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
        "<FENCING>DUAL_AUTHORITY_PHYSICAL_EVIDENCE_V2</FENCING>"
        "</ONE_DRS_PRODUCTION_CAPABILITIES>";
}
}
#endif
