// Source qualification with the actual native Attribute/ObjectXML/Proof code.
// No daemon, database activation, RPC, solver or placement is started.
#include "OneDRSAdmission.h"
#include "OneDRSAutomationPolicy.h"
#include <iostream>
#include <stdexcept>

namespace
{
unsigned checks = 0;
void require(bool value, const char* message)
{
    ++checks;
    if (!value) throw std::runtime_error(message);
}
std::string proof_xml(const std::string& extra = "", const std::string& mode = "OPTIMIZE")
{
    return "<ADMISSION_PROOF><INPUT><NONCE>" + std::string(64, 'a') +
        "</NONCE><EPOCH>" + std::string(64, 'b') + "</EPOCH><INPUT_SHA256>" +
        std::string(64, 'c') + "</INPUT_SHA256><INSTANCE>" + std::string(64, 'd') +
        "</INSTANCE><MODE>" + mode + "</MODE><RESOURCE_ID>" +
        (mode == "PLACE" ? "-1" : "100") +
        "</RESOURCE_ID></INPUT><PROTECTION>PROTECTED</PROTECTION><OUTCOME_SHA256>" +
        std::string(64, 'e') + "</OUTCOME_SHA256><STEPS>1</STEPS>" + extra + "</ADMISSION_PROOF>";
}
// The existing native serializer emits CDATA for every scalar, including
// numbers. Keep the legacy byte-format assertion independent of input syntax.
std::string native_serialized_proof(const std::string& qualification = "")
{
    std::string body = "<ADMISSION_PROOF><INPUT>";
    const auto add = [&](const char* name, const std::string& value)
    { body += '<' + std::string(name) + "><![CDATA[" + value + "]]></" + name + '>'; };
    add("NONCE", std::string(64, 'a')); add("EPOCH", std::string(64, 'b'));
    add("INPUT_SHA256", std::string(64, 'c')); add("INSTANCE", std::string(64, 'd'));
    add("MODE", "OPTIMIZE"); add("RESOURCE_ID", "100");
    body += "</INPUT>";
    add("PROTECTION", "PROTECTED"); add("OUTCOME_SHA256", std::string(64, 'e'));
    add("STEPS", "1");
    if (!qualification.empty()) add("AUTOMATION_QUALIFICATION_SHA256", qualification);
    return body + "</ADMISSION_PROOF>";
}
}

int main()
{
    try
    {
        one_drs_admission::Proof proof;
        std::string error;
        const auto legacy = proof_xml();
        require(proof.from_xml(legacy, error), "legacy four-field proof refused");
        require(proof.automation_qualification_sha256.empty(), "legacy proof invented qualification");
        require(proof.to_xml() == native_serialized_proof(), "legacy proof serialization changed");
        const auto qualification = std::string(64, 'f');
        const auto tag = "<AUTOMATION_QUALIFICATION_SHA256>" + qualification +
                         "</AUTOMATION_QUALIFICATION_SHA256>";
        require(proof.from_xml(proof_xml(tag), error), "qualified five-field proof refused");
        require(proof.automation_qualification_sha256 == qualification, "qualification identity lost");
        require(proof.input.input_sha256 == std::string(64, 'c'), "original native input identity changed");
        require(proof.to_xml() == native_serialized_proof(qualification), "qualified proof serialization changed");
        require(proof.from_xml(proof.to_xml(), error) &&
                proof.automation_qualification_sha256 == qualification,
                "native qualified proof did not round trip");
        for (const auto& extra : {
            "<AUTOMATION_QUALIFICATION_SHA256></AUTOMATION_QUALIFICATION_SHA256>",
            "<AUTOMATION_QUALIFICATION_SHA256>abc</AUTOMATION_QUALIFICATION_SHA256>",
            "<AUTOMATION_QUALIFICATION_SHA256 extra=\"1\">ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff</AUTOMATION_QUALIFICATION_SHA256>",
            "<AUTOMATION_QUALIFICATION_SHA256><HASH>ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff</HASH></AUTOMATION_QUALIFICATION_SHA256>",
            "<AUTOMATION_QUALIFICATION_SHA256 xmlns=\"unexpected\">ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff</AUTOMATION_QUALIFICATION_SHA256>",
            "<UNRECOGNIZED>ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff</UNRECOGNIZED>"})
            require(!proof.from_xml(proof_xml(extra), error), "malformed qualification admitted");
        require(!proof.from_xml(proof_xml(tag + tag), error), "duplicate qualification admitted");
        require(!proof.from_xml(proof_xml(tag, "PLACE"), error), "optimizer qualification attached to PLACE");
        require(proof.from_xml(legacy, error) && proof.automation_qualification_sha256.empty(),
                "later legacy parse retained stale qualification");

        std::map<std::string, std::string> fields = {
            {"AUTOMATION", "manual"}, {"POLICY", "balance"}, {"ENABLED", "yes"},
            {"BENEFIT_GATE_ENABLED", "yes"}, {"BALANCE_MIN_IMPROVEMENT", "0.05"},
            {"PACK_MIN_HOST_REDUCTION", "1"}, {"METRICS_MAX_AGE_SECONDS", "120"},
            {"MIGRATION_COOLDOWN_SECONDS", "300"}, {"CPU_WEIGHT", "1.0"},
            {"FUTURE_NATIVE_FIELD", "a<&b"}};
        VectorAttribute original("ONE_DRS", fields);
        const auto hash = one_drs_automation_policy::sha256(&original);
        require(hash.size() == 64, "policy digest unavailable");
        require(original.value() == fields, "hashing mutated original native policy");
        require(one_drs_automation_policy::benefit_enabled(&original), "explicit native quality flag lost");
        for (const auto* mode: {"partial", "full"})
        {
            auto changed = fields; changed["AUTOMATION"] = mode;
            VectorAttribute policy("ONE_DRS", changed);
            require(one_drs_automation_policy::sha256(&policy) == hash, "mode was not separately scoped");
        }
        for (const auto& change: std::map<std::string, std::string>{
                {"BENEFIT_GATE_ENABLED", "no"}, {"BALANCE_MIN_IMPROVEMENT", "0.06"},
                {"PACK_MIN_HOST_REDUCTION", "2"}, {"METRICS_MAX_AGE_SECONDS", "121"},
                {"MIGRATION_COOLDOWN_SECONDS", "301"}, {"CPU_WEIGHT", "2.0"},
                {"FUTURE_NATIVE_FIELD", "a<&c"}})
        {
            auto changed = fields; changed[change.first] = change.second;
            VectorAttribute policy("ONE_DRS", changed);
            require(one_drs_automation_policy::sha256(&policy) != hash, "quality/objective/unknown field omitted from binding");
        }
        auto incoming = fields;
        incoming["POLICY"] = " BALANCE "; incoming["ENABLED"] = " YES ";
        incoming["BENEFIT_GATE_ENABLED"] = " YES "; incoming["CPU_WEIGHT"] = " 1.0 ";
        VectorAttribute candidate("ONE_DRS", incoming);
        require(one_drs_automation_policy::sha256(&candidate) == hash,
                "checked incoming policy differs from native stored normalization");
        require(candidate.value() == incoming, "candidate normalization mutated caller data");
        auto missing = fields; missing.erase("METRICS_MAX_AGE_SECONDS");
        VectorAttribute omitted("ONE_DRS", missing);
        require(one_drs_automation_policy::sha256(&omitted) != hash, "omitted threshold retained binding");
        require(one_drs_automation_policy::sha256(nullptr).empty(), "missing policy invented digest");
        std::cout << "PASS actual native proof and policy checks=" << checks << "\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAIL after " << checks << " checks: " << error.what() << "\n";
        return 1;
    }
}
