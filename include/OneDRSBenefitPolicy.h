#ifndef ONE_DRS_BENEFIT_POLICY_H_
#define ONE_DRS_BENEFIT_POLICY_H_

#include <algorithm>
#include <cerrno>
#include <cctype>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <map>
#include <regex>
#include <string>

namespace one_drs_benefit
{
inline bool enabled(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch) { return char(std::tolower(ch)); });
    return text == "yes";
}

// Native cluster API validation only; this grants no automation authority.
inline bool validate(const std::map<std::string, std::string>& fields,
                     bool previously_enabled, std::string& error)
{
    const auto field = [&](const std::string& name)
    {
        const auto found = fields.find(name);
        return found == fields.end() ? std::string() : found->second;
    };
    auto flag = field("BENEFIT_GATE_ENABLED");
    std::transform(flag.begin(), flag.end(), flag.begin(),
                   [](unsigned char ch) { return char(std::tolower(ch)); });
    const auto fail = [&](const std::string& reason)
    { error = reason; return false; };
    for (const auto& item : fields)
        if (item.second.empty())
            return fail(item.first + " cannot be empty");
    if (flag != "" && flag != "yes" && flag != "no")
        return fail("BENEFIT_GATE_ENABLED must be YES or NO");
    if (previously_enabled && flag.empty())
        return fail("Replacing an enabled native benefit gate requires an explicit BENEFIT_GATE_ENABLED field");
    const bool on = flag == "yes";
    const auto balance = field("BALANCE_MIN_IMPROVEMENT");
    if (on && balance.empty())
        return fail("Enabled native benefit gate requires BALANCE_MIN_IMPROVEMENT");
    if (!balance.empty())
    {
        if (balance.size() > 128 || !std::regex_match(balance, std::regex(R"(^([0-9]+)(\.[0-9]+)?$)")))
            return fail("BALANCE_MIN_IMPROVEMENT must be a finite decimal in (0,1]");
        errno = 0;
        char* end = nullptr;
        const double value = std::strtod(balance.c_str(), &end);
        if (errno || !end || *end || !std::isfinite(value) || value <= 0 || value > 1)
            return fail("BALANCE_MIN_IMPROVEMENT must be a finite decimal in (0,1]");
    }
    for (const auto& name : {"PACK_MIN_HOST_REDUCTION", "METRICS_MAX_AGE_SECONDS"})
    {
        const auto text = field(name);
        if (text.empty())
        {
            if (on) return fail(std::string("Enabled native benefit gate requires ") + name);
            continue;
        }
        if (text.size() > 10 || !std::regex_match(text, std::regex(R"(^[1-9][0-9]*$)")))
            return fail(std::string(name) + " must be a canonical integer 1..2147483647");
        unsigned long long number = 0;
        for (char ch : text) number = number * 10 + unsigned(ch - '0');
        if (number > INT_MAX)
            return fail(std::string(name) + " must be a canonical integer 1..2147483647");
    }
    error.clear();
    return true;
}

// Code capability only. Actual production authority still requires the current
// independently approved native v2 runtime/config/policy qualification and all
// live release gates; this declaration creates no record or installed authority.
inline const char* capability_xml()
{
    return "<ONE_DRS_OPTIMIZATION_QUALITY_CAPABILITIES><VERSION>2</VERSION>"
           "<BENEFIT_GATE>NATIVE_PRIMARY_OBJECTIVE</BENEFIT_GATE>"
           "<BALANCE_UNITS>ABSOLUTE_WEIGHTED_PEAK_LOAD</BALANCE_UNITS>"
           "<PACK_UNITS>USED_HOST_REDUCTION</PACK_UNITS>"
           "<REPAIR>MINIMUM_MIGRATIONS_AFTER_MINIMUM_COOLDOWN_VIOLATIONS</REPAIR>"
           "<PRODUCTION_QUALIFICATION>NATIVE_RUNTIME_CONFIG_POLICY_V2</PRODUCTION_QUALIFICATION>"
           "</ONE_DRS_OPTIMIZATION_QUALITY_CAPABILITIES>";
}
}
#endif
