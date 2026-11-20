#include "OneDRSAutomation.h"
#include <iostream>
#include <string>
#include <vector>

using one_drs_automation::Qualification;
static int checks = 0;
static int failures = 0;
static void check(bool ok, const std::string& name)
{
    ++checks;
    if (!ok) { ++failures; std::cerr << "FAIL " << name << '\n'; }
    else std::cout << "PASS " << name << '\n';
}
static std::string replace(std::string text, const std::string& from, const std::string& to)
{
    const auto pos = text.find(from);
    if (pos == std::string::npos) { std::cerr << "Invalid fixture\n"; std::exit(2); }
    text.replace(pos, from.size(), to);
    return text;
}
int main()
{
    const std::string binary(64, 'a'), evidence(64, 'b');
    const std::string valid = "<ONE_DRS_AUTOMATION_QUALIFICATION>"
        "<VERSION>1</VERSION><STATE>LAB_QUALIFICATION</STATE>"
        "<BINARY_SHA256>" + binary + "</BINARY_SHA256>"
        "<EVIDENCE_SHA256>" + evidence + "</EVIDENCE_SHA256>"
        "<MODES>partial,full</MODES><CLUSTER_IDS>0,100,2147483647</CLUSTER_IDS>"
        "</ONE_DRS_AUTOMATION_QUALIFICATION>";
    Qualification q;
    std::string error;
    check(one_drs_automation::parse_record(valid, binary, q, error), "valid lab record");
    check(error.empty() && q.state == "LAB_QUALIFICATION" && q.binary_sha256 == binary &&
        q.evidence_sha256 == evidence && q.qualification_sha256.size() == 64,
        "native facts retain lab state and exact identity");
    check(q.allows(0, "partial") && q.allows(100, "full") && q.allows(2147483647, "full"), "explicit cluster and mode scope");
    check(!q.allows(1, "full") && !q.allows(-1, "partial") && !q.allows(0, "unknown"), "outside scope denied");
    check(q.allows(-1, "manual") && Qualification{}.allows(0, "manual"), "manual needs no qualification");
    check(!Qualification{}.allows(0, "full"), "default disabled");
    auto before = q;
    check(one_drs_automation::parse_record(replace(valid, "LAB_QUALIFICATION", "QUALIFIED"), binary, q, error) &&
        q.state == "QUALIFIED" && q.qualification_sha256 != before.qualification_sha256,
        "qualified record has distinct approval identity");
    check(one_drs_automation::parse_record(replace(valid, "partial,full", "partial"), binary, q, error) &&
        q.allows(0, "partial") && !q.allows(0, "full"), "partial-only scope");
    check(one_drs_automation::parse_record(replace(valid, "partial,full", "full"), binary, q, error) &&
        !q.allows(0, "partial") && q.allows(0, "full"), "full-only scope");
    check(one_drs_automation::parse_record("\n" + valid + "\n", binary, q, error) &&
        q.qualification_sha256 != before.qualification_sha256, "approval binds exact bytes");

    std::vector<std::pair<std::string, std::string>> bad = {
        {"empty", ""}, {"oversize", std::string(16385, 'x')},
        {"unknown version", replace(valid, "<VERSION>1", "<VERSION>2")},
        {"unknown state", replace(valid, "LAB_QUALIFICATION", "APPROVED")},
        {"disabled does not grant", replace(valid, "LAB_QUALIFICATION", "DISABLED")},
        {"wrong binary", replace(valid, binary, std::string(64, 'c'))},
        {"uppercase evidence", replace(valid, evidence, std::string(64, 'B'))},
        {"short evidence", replace(valid, evidence, std::string(63, 'b'))},
        {"empty evidence", replace(valid, evidence, "")},
        {"bad mode", replace(valid, "partial,full", "automatic")},
        {"manual grant", replace(valid, "partial,full", "manual")},
        {"mode order", replace(valid, "partial,full", "full,partial")},
        {"mode duplicate", replace(valid, "partial,full", "partial,partial")},
        {"mode space", replace(valid, "partial,full", "partial, full")},
        {"empty mode", replace(valid, "partial,full", "")},
        {"empty clusters", replace(valid, "0,100,2147483647", "")},
        {"negative cluster", replace(valid, "0,100,2147483647", "-1")},
        {"overflow cluster", replace(valid, "0,100,2147483647", "2147483648")},
        {"oversize cluster", replace(valid, "0,100,2147483647", "99999999999999999999")},
        {"leading zero", replace(valid, "0,100,2147483647", "00")},
        {"plus cluster", replace(valid, "0,100,2147483647", "+1")},
        {"cluster whitespace", replace(valid, "0,100,2147483647", "0, 100")},
        {"duplicate cluster", replace(valid, "0,100,2147483647", "0,0")},
        {"unordered clusters", replace(valid, "0,100,2147483647", "100,0")},
        {"trailing separator", replace(valid, "0,100,2147483647", "0,")},
        {"leading separator", replace(valid, "0,100,2147483647", ",0")},
        {"empty token", replace(valid, "0,100,2147483647", "0,,100")},
        {"numeric suffix", replace(valid, "0,100,2147483647", "1x")},
        {"root attribute", replace(valid, "<ONE_DRS_AUTOMATION_QUALIFICATION>", "<ONE_DRS_AUTOMATION_QUALIFICATION id=\"1\">")},
        {"root namespace", replace(valid, "<ONE_DRS_AUTOMATION_QUALIFICATION>", "<ONE_DRS_AUTOMATION_QUALIFICATION xmlns=\"other\">")},
        {"scalar attribute", replace(valid, "<VERSION>", "<VERSION x=\"1\">")},
        {"scalar namespace", replace(valid, "<VERSION>", "<VERSION xmlns=\"other\">")},
        {"nested scalar", replace(valid, "<VERSION>1</VERSION>", "<VERSION><V>1</V></VERSION>")},
        {"scalar CDATA", replace(valid, "<VERSION>1</VERSION>", "<VERSION><![CDATA[1]]></VERSION>")},
        {"scalar comment", replace(valid, "<VERSION>1</VERSION>", "<VERSION>1<!--x--></VERSION>")},
        {"missing field", replace(valid, "<VERSION>1</VERSION>", "")},
        {"duplicate field", replace(valid, "<VERSION>1</VERSION>", "<VERSION>1</VERSION><VERSION>1</VERSION>")},
        {"unknown field", replace(valid, "<VERSION>1</VERSION>", "<VERSION>1</VERSION><NEW>1</NEW>")},
        {"child comment", replace(valid, "<VERSION>", "<!--x--><VERSION>")},
        {"text content", replace(valid, "<VERSION>", "x<VERSION>")},
        {"document comment", "<!--x-->" + valid},
        {"processing instruction", "<?bad x?>" + valid},
        {"extra document", valid + valid},
        {"doctype", "<!DOCTYPE ONE_DRS_AUTOMATION_QUALIFICATION>" + valid},
        {"external entity", "<!DOCTYPE ONE_DRS_AUTOMATION_QUALIFICATION [<!ENTITY x SYSTEM 'file:///etc/passwd'>]>" + replace(valid, evidence, "&x;")},
        {"embedded NUL", valid + std::string(1, '\0')}
    };
    std::string many;
    for (int i = 0; i < 129; ++i) many += (many.empty() ? "" : ",") + std::to_string(i);
    bad.emplace_back("too many clusters", replace(valid, "0,100,2147483647", many));
    for (const auto& fixture : bad)
    {
        q = before;
        const bool accepted = one_drs_automation::parse_record(fixture.second, binary, q, error);
        check(!accepted && !error.empty() && q.qualification_sha256 == before.qualification_sha256 &&
            q.state == before.state && q.cluster_ids == before.cluster_ids,
            fixture.first + " rejected without partial publication");
    }
    check(!one_drs_automation::parse_record(valid, std::string(64, 'A'), q, error), "invalid process digest denied");
    std::cout << "RESULT checks=" << checks << " failures=" << failures << '\n';
    return failures == 0 ? 0 : 1;
}
