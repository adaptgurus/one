#ifndef ONE_DRS_FAILURE_DOMAIN_H
#define ONE_DRS_FAILURE_DOMAIN_H

#include "Host.h"
#include "Cluster.h"
#include <cctype>
#include <algorithm>
#include <string>
#include <vector>

namespace one_drs_failure_domain
{
// Existing precedence is intentional: an explicitly chosen failure
// domain can differ from the host's zone or rack metadata. Validate
// every alias before using the first nonempty scalar. Do not let the
// template multimap silently select one of several duplicate labels.
// Read the existing explicit native cluster policy. No new global
// policy or hardware requirement is introduced at the execution boundary.
inline bool policy(const Cluster& cluster, bool& spread, bool& require_labels)
{
    spread = require_labels = false;
    std::vector<const VectorAttribute*> values;
    std::vector<const SingleAttribute*> malformed;
    cluster.get_template_attribute("ONE_DRS",values);
    cluster.get_template_attribute("ONE_DRS",malformed);
    if (!malformed.empty() || values.size()>1) return false;
    if (values.empty()) return true;
    const auto& fields=values.front()->value();
    auto flag=[&](const char* key,bool& out)
    {
        const auto it=fields.find(key);
        if (it==fields.end()) return true;
        auto value=it->second;
        const auto first=value.find_first_not_of(" \t\r\n");
        if (first==std::string::npos) return true; // legacy unset flag
        value=value.substr(first,value.find_last_not_of(" \t\r\n")-first+1);
        for (auto& c:value) c=static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        if (value!="YES" && value!="NO") return false;
        out=value=="YES";
        return true;
    };
    return flag("FAILURE_DOMAIN_SPREAD",spread) &&
           flag("REQUIRE_FAILURE_DOMAIN_LABELS",require_labels);
}

inline bool valid_label(const std::string& value)
{
    return value.size() <= 256 &&
        std::none_of(value.begin(), value.end(), [](unsigned char c)
        { return c < 0x20 || c == 0x7f; });
}

inline bool read(const Host& host, std::string& domain, bool& explicit_label)
{
    domain.clear();
    explicit_label = false;
    std::string chosen;
    for (const auto* key : {"LAYERSENTRY_FAILURE_DOMAIN", "FAILURE_DOMAIN", "ZONE", "RACK"})
    {
        std::vector<const SingleAttribute*> values;
        std::vector<const VectorAttribute*> malformed;
        host.get_template_attribute(key, values);
        host.get_template_attribute(key, malformed);
        if (!malformed.empty() || values.size() > 1) return false;
        if (values.empty()) continue;
        const auto& raw = values.front()->value();
        const auto first = raw.find_first_not_of(" \t\r\n");
        auto value = first == std::string::npos ? std::string{} :
            raw.substr(first,raw.find_last_not_of(" \t\r\n")-first+1);
        if (!valid_label(value)) return false;
        if (chosen.empty() && !value.empty()) chosen=std::move(value);
    }
    explicit_label=!chosen.empty();
    domain=explicit_label ? chosen : "host:"+std::to_string(host.get_oid());
    return true;
}
inline bool separate(const Host& target, const Host& peer, bool require_labels)
{
    std::string left,right;
    bool left_explicit=false,right_explicit=false;
    return read(target,left,left_explicit) && read(peer,right,right_explicit) &&
           (!require_labels || (left_explicit && right_explicit)) && left!=right;
}

}
#endif
