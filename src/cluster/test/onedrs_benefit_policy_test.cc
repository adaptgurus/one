// Synthetic native policy vectors; pure native validator, no daemon/provider I/O.
#include "OneDRSBenefitPolicy.h"
#include <iostream>
#include <stdexcept>

int main()
{
    using Fields = std::map<std::string, std::string>;
    const Fields enabled = {{"BENEFIT_GATE_ENABLED", "YES"},
        {"BALANCE_MIN_IMPROVEMENT", "0.05"}, {"PACK_MIN_HOST_REDUCTION", "1"},
        {"METRICS_MAX_AGE_SECONDS", "300"}};
    int checks = 0;
    const auto check = [&](const Fields& fields, bool previous, bool wanted)
    {
        std::string error;
        const bool actual = one_drs_benefit::validate(fields, previous, error);
        if (actual != wanted || (!actual && error.empty()))
            throw std::runtime_error("native benefit policy expectation failed");
        ++checks;
    };
    check({}, false, true);
    check({}, true, false);
    check(enabled, false, true);
    check(enabled, true, true);
    check({{"BENEFIT_GATE_ENABLED", "NO"}}, true, true);
    check({{"BENEFIT_GATE_ENABLED", "true"}}, false, false);
    for (const auto& name : {"BENEFIT_GATE_ENABLED", "BALANCE_MIN_IMPROVEMENT", "PACK_MIN_HOST_REDUCTION", "METRICS_MAX_AGE_SECONDS"})
        check({{name, ""}}, false, false);
    for (const auto& name : {"BALANCE_MIN_IMPROVEMENT", "PACK_MIN_HOST_REDUCTION", "METRICS_MAX_AGE_SECONDS"})
    {
        auto fields = enabled;
        fields.erase(name);
        check(fields, false, false);
    }
    for (const auto& bad : {"0", "-0.1", "1.1", "NaN", "Inf", "+0.05", "5e-2", "0.05."})
    {
        auto fields = enabled;
        fields["BALANCE_MIN_IMPROVEMENT"] = bad;
        check(fields, false, false);
    }
    for (const auto& name : {"PACK_MIN_HOST_REDUCTION", "METRICS_MAX_AGE_SECONDS"})
    {
        for (const auto& bad : {"0", "-1", "01", "+1", "1.0", "2147483648", "1e2"})
        {
            auto fields = enabled;
            fields[name] = bad;
            check(fields, false, false);
        }
        auto fields = enabled;
        fields[name] = "2147483647";
        check(fields, false, true);
    }
    auto fields = enabled;
    fields["BENEFIT_GATE_ENABLED"] = "NO";
    fields["PACK_MIN_HOST_REDUCTION"] = "0";
    check(fields, false, false);
    fields = enabled;
    fields["BALANCE_MIN_IMPROVEMENT"] = "0." + std::string(127, '0') + "1";
    check(fields, false, false);
    const std::string capability = one_drs_benefit::capability_xml();
    if (capability.find("<PRODUCTION_QUALIFICATION>UNAVAILABLE</PRODUCTION_QUALIFICATION>") == std::string::npos)
        throw std::runtime_error("capability must not manufacture production qualification");
    ++checks;
    std::cout << "PASS native policy checks=" << checks << " no_live_calls\n";
}
