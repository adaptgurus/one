#include "OneDRSAutomation.h"
#include "Nebula.h"

#include <openssl/evp.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <array>
#include <cerrno>
#include <cctype>
#include <climits>
#include <ctime>
#include <limits>
#include <fcntl.h>
#include <iomanip>
#include <memory>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

namespace one_drs_qualified_driver
{
bool current(const std::string& record_sha256);
}

namespace one_drs_automation
{
namespace
{
constexpr size_t MAX_RECORD_BYTES = 16384;

bool sha_valid(const std::string& value)
{
    return value.size() == 64 &&
           value.find_first_not_of("0123456789abcdef") == std::string::npos;
}
bool timestamp(const std::string& text, int64_t& result)
{
    if (text.empty() || text.size() > 19 || text[0] == '0') return false;
    uint64_t value = 0, limit = 253402300799ULL;
    for (char c: text)
    {
        if (c < '0' || c > '9' || value > (limit - unsigned(c - '0')) / 10) return false;
        value = value * 10 + unsigned(c - '0');
    }
    result = int64_t(value); return value > 0;
}

std::string digest_finish(EVP_MD_CTX* context)
{
    unsigned char bytes[EVP_MAX_MD_SIZE];
    unsigned int size = 0;
    if (EVP_DigestFinal_ex(context, bytes, &size) != 1 || size != 32) return {};
    std::ostringstream out;
    out << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < size; ++i) out << std::setw(2) << unsigned(bytes[i]);
    return out.str();
}

std::string digest_bytes(const std::string& bytes)
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>
        context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1 ||
        EVP_DigestUpdate(context.get(), bytes.data(), bytes.size()) != 1) return {};
    return digest_finish(context.get());
}

std::string binary_digest()
{
    const int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>
        context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    bool ok = context && EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) == 1;
    std::array<char, 65536> buffer;
    while (ok)
    {
        const auto size = read(fd, buffer.data(), buffer.size());
        if (size < 0 && errno == EINTR) continue;
        if (size < 0) { ok = false; break; }
        if (size == 0) break;
        ok = EVP_DigestUpdate(context.get(), buffer.data(), size) == 1;
    }
    close(fd);
    return ok ? digest_finish(context.get()) : std::string();
}

bool whitespace(const xmlChar* text)
{
    if (!text) return true;
    for (const auto* p = text; *p; ++p)
        if (*p != ' ' && *p != '\n' && *p != '\r' && *p != '\t') return false;
    return true;
}

bool scalar(xmlNodePtr node, std::string& value)
{
    if (!node || node->type != XML_ELEMENT_NODE || node->ns ||
        node->nsDef || node->properties) return false;
    value.clear();
    for (auto child = node->children; child; child = child->next)
    {
        if (child->type != XML_TEXT_NODE || !child->content) return false;
        value += reinterpret_cast<const char*>(child->content);
    }
    return true;
}

Qualification load_record(const std::string& path, const std::string& actual_binary,
                          const one_drs_automation_runtime::Profile& profile)
{
    Qualification result;
    result.record_configured = !path.empty();
    result.binary_sha256 = actual_binary;
    if (!sha_valid(result.binary_sha256))
    {
        result.reason = "The running native binary identity is unavailable";
        return result;
    }
    if (path.empty()) return result;
    if (path.front() != '/' || path.find('\0') != std::string::npos)
    {
        result.reason = "Native automation qualification path is invalid";
        return result;
    }
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
    {
        result.reason = "Native automation qualification file cannot be opened";
        return result;
    }
    struct stat before{}, after{};
    bool ok = fstat(fd, &before) == 0 && S_ISREG(before.st_mode) &&
              before.st_uid == 0 && !(before.st_mode & 0022) &&
              before.st_size > 0 && before.st_size <= long(MAX_RECORD_BYTES);
    std::string xml;
    if (ok)
    {
        xml.resize(before.st_size);
        size_t offset = 0;
        while (offset < xml.size())
        {
            const auto size = read(fd, &xml[offset], xml.size() - offset);
            if (size < 0 && errno == EINTR) continue;
            if (size <= 0) { ok = false; break; }
            offset += size;
        }
        char extra;
        if (ok && read(fd, &extra, 1) != 0) ok = false;
    }
    if (fstat(fd, &after) != 0 || before.st_dev != after.st_dev ||
        before.st_ino != after.st_ino || before.st_size != after.st_size ||
        before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
        before.st_mtim.tv_nsec != after.st_mtim.tv_nsec ||
        before.st_ctim.tv_sec != after.st_ctim.tv_sec ||
        before.st_ctim.tv_nsec != after.st_ctim.tv_nsec) ok = false;
    close(fd);
    if (!ok)
    {
        result.reason = "Native automation qualification file has unsafe ownership or changed during reading";
        return result;
    }
    Qualification parsed;
    std::string error;
    if (!parse_record(xml, result.binary_sha256, parsed, error))
    {
        result.reason = error;
        return result;
    }
    parsed.record_configured = true;
    parsed.production_attempted = parsed.version == 2;
    result.production_attempted = parsed.production_attempted;
    if (parsed.production_attempted) result.version = 2;
    if (parsed.version == 2)
    {
        namespace runtime = one_drs_automation_runtime;
        std::string protected_xml, manifest, policies;
        std::vector<runtime::Snapshot> custody;
        runtime::Witness witness;
        if (!runtime::read_file(path, MAX_RECORD_BYTES, true, protected_xml, custody, error) ||
            protected_xml != xml ||
            !runtime::read_file(path + ".runtime.xml", 8U * 1024 * 1024, true, manifest, custody, error) ||
            !runtime::read_file(path + ".policies.xml", 65536, true, policies, custody, error) ||
            runtime::sha256(manifest) != parsed.runtime_manifest_sha256 ||
            runtime::sha256(policies) != parsed.policy_set_sha256 ||
            !runtime::parse_policies(policies, parsed.policies, error) ||
            !runtime::capture(manifest, parsed.config_sha256, profile, witness, error))
        {
            result.reason = error.empty() ? "Native production qualification binding is unavailable" : error;
            return result;
        }
        std::set<int> bound_clusters;
        for (const auto& item: parsed.policies) bound_clusters.insert(item.first);
        if (bound_clusters != parsed.cluster_ids)
        {
            result.reason = "Native production qualification policy scope does not match cluster scope";
            return result;
        }
        witness.snapshots.insert(witness.snapshots.end(), custody.begin(), custody.end());
        if (!witness.current(error)) { result.reason = error; return result; }
        parsed.runtime_witness = std::make_shared<const runtime::Witness>(std::move(witness));
        parsed.loaded_unix_seconds = std::time(nullptr);
        parsed.loaded_steady = std::chrono::steady_clock::now();
        if (parsed.loaded_unix_seconds < parsed.issued_unix_seconds ||
            parsed.loaded_unix_seconds >= parsed.expires_unix_seconds)
        {
            result.reason = "Native production qualification is not within its approved validity window";
            return result;
        }
    }
    return parsed;
}

Qualification load()
{
    std::string path;
    Nebula::instance().get_configuration_attribute("ONE_DRS_AUTOMATION_QUALIFICATION_FILE", path);
    return load_record(path, binary_digest(), one_drs_automation_runtime::Profile::production());
}

const Qualification& current()
{
    static const Qualification record = load();
    return record;
}
}

bool Qualification::runtime_binding(std::string& error) const
{
    const auto fail = [&error](const char* reason) { error = reason; return false; };
    if (version != 2 || state != "QUALIFIED")
        return fail("Native v1 production qualification lacks optimizer runtime, configuration and quality proof; Manual is required");
    if (!runtime_witness || !sha_valid(runtime_manifest_sha256) || !sha_valid(config_sha256) ||
        !sha_valid(policy_set_sha256) || runtime_witness->manifest_sha256 != runtime_manifest_sha256 ||
        runtime_witness->config_sha256 != config_sha256 || loaded_unix_seconds <= 0)
        return fail("Native production runtime or configuration binding is unavailable");
    const auto valid_time = [&]()
    {
        const auto now = std::time(nullptr);
        const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - loaded_steady).count();
        return now >= issued_unix_seconds && now < expires_unix_seconds && elapsed >= 0 &&
            elapsed < expires_unix_seconds - loaded_unix_seconds;
    };
    if (!valid_time())
        return fail("Native production qualification validity has ended or the native clock is invalid; Manual is required");
    if (!runtime_witness->current(error)) return false;
    if (!valid_time())
        return fail("Native production qualification validity ended during runtime verification; Manual is required");
    error.clear(); return true;
}
bool Qualification::allows(int cluster_id, const std::string& mode,
                           const std::string& policy_sha256, bool benefit_enabled) const
{
    if (mode == "manual") return true;
    if (!sha_valid(binary_sha256) || !sha_valid(qualification_sha256) || !sha_valid(evidence_sha256) ||
        !cluster_ids.count(cluster_id) || !modes.count(mode)) return false;
    if (version == 1 && state == "LAB_QUALIFICATION") return true;
    std::string error;
    return production_binding(cluster_id, policy_sha256, benefit_enabled, error);
}

bool parse_record(const std::string& xml, const std::string& actual_binary_sha256,
                  Qualification& result, std::string& error)
{
    const auto fail = [&error](const std::string& reason)
    { error = reason; return false; };
    if (xml.empty() || xml.size() > MAX_RECORD_BYTES || xml.find('\0') != std::string::npos ||
        xml.find("<!DOCTYPE") != std::string::npos || xml.find("<!ENTITY") != std::string::npos ||
        !sha_valid(actual_binary_sha256))
        return fail("Native automation qualification input is invalid");
    std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc(
        xmlReadMemory(xml.data(), xml.size(), "onedrs-automation.xml", nullptr,
                      XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeDoc);
    if (!doc || doc->intSubset || doc->extSubset)
        return fail("Native automation qualification XML is invalid");
    auto root = xmlDocGetRootElement(doc.get());
    if (!root || root->ns || root->nsDef || root->properties ||
        !xmlStrEqual(root->name, BAD_CAST "ONE_DRS_AUTOMATION_QUALIFICATION"))
        return fail("Native automation qualification root is invalid");
    for (auto node = doc->children; node; node = node->next)
        if (node != root && (node->type != XML_TEXT_NODE || !whitespace(node->content)))
            return fail("Native automation qualification has extra document content");
    const std::array<std::string, 11> names = {
        "VERSION", "STATE", "BINARY_SHA256", "EVIDENCE_SHA256", "MODES", "CLUSTER_IDS",
        "RUNTIME_MANIFEST_SHA256", "CONFIG_SHA256", "POLICY_SET_SHA256",
        "ISSUED_UNIX_SECONDS", "EXPIRES_UNIX_SECONDS"};
    std::array<std::string, 11> values;
    size_t index = 0;
    for (auto node = root->children; node; node = node->next)
    {
        if (node->type == XML_TEXT_NODE && whitespace(node->content)) continue;
        if (index >= names.size() || !xmlStrEqual(node->name, BAD_CAST names[index].c_str()) ||
            !scalar(node, values[index]))
            return fail("Native automation qualification fields are invalid or out of order");
        ++index;
    }
    if (((values[0] != "1" || index != 6) && (values[0] != "2" || index != 11)) ||
        (values[1] != "LAB_QUALIFICATION" && values[1] != "QUALIFIED") ||
        (values[0] == "2" && values[1] != "QUALIFIED") ||
        values[2] != actual_binary_sha256 || !sha_valid(values[3]))
        return fail("Native automation qualification identity or state is invalid");
    Qualification candidate;
    candidate.version = values[0] == "2" ? 2 : 1;
    candidate.state = values[1];
    candidate.binary_sha256 = values[2];
    candidate.evidence_sha256 = values[3];
    candidate.qualification_sha256 = digest_bytes(xml);
    if (!sha_valid(candidate.qualification_sha256))
        return fail("Native automation qualification digest is unavailable");
    if (values[4] == "partial") candidate.modes.insert("partial");
    else if (values[4] == "full") candidate.modes.insert("full");
    else if (values[4] == "partial,full") candidate.modes = {"partial", "full"};
    else return fail("Native automation qualification modes are invalid");
    std::istringstream input(values[5]);
    std::string token;
    int previous = -1;
    while (std::getline(input, token, ','))
    {
        if (token.empty() || token.size() > 10 ||
            token.find_first_not_of("0123456789") != std::string::npos)
            return fail("Native automation qualification cluster IDs are invalid");
        unsigned long long value = 0;
        for (char digit : token) value = value * 10 + digit - '0';
        if (value > INT_MAX || std::to_string(value) != token || int(value) <= previous ||
            candidate.cluster_ids.size() >= 128)
            return fail("Native automation qualification cluster IDs are not canonical");
        previous = value;
        candidate.cluster_ids.insert(previous);
    }
    if (candidate.cluster_ids.empty() || values[5].back() == ',')
        return fail("Native automation qualification cluster IDs are empty or incomplete");
    if (candidate.version == 2)
    {
        if (!sha_valid(values[6]) || !sha_valid(values[7]) || !sha_valid(values[8]) ||
            !timestamp(values[9], candidate.issued_unix_seconds) ||
            !timestamp(values[10], candidate.expires_unix_seconds) ||
            candidate.issued_unix_seconds >= candidate.expires_unix_seconds)
            return fail("Native production runtime, policy or validity binding is invalid");
        candidate.runtime_manifest_sha256 = values[6];
        candidate.config_sha256 = values[7];
        candidate.policy_set_sha256 = values[8];
    }
    candidate.reason = candidate.state == "LAB_QUALIFICATION" ?
        "Authorized for isolated lab evaluation only" :
        (candidate.version == 2 ?
         "Native production qualification is bound to the binary, runtime, configuration, policy and reviewed evidence" :
         "Native v1 production qualification lacks optimizer runtime, configuration and quality proof; Manual is required");
    result = std::move(candidate);
    error.clear();
    return true;
}

bool Qualification::production_binding(int cluster_id, const std::string& policy_sha256,
                                       bool benefit_enabled, std::string& error) const
{
    const auto policy = policies.find(cluster_id);
    if (!benefit_enabled || !sha_valid(policy_sha256) || !cluster_ids.count(cluster_id) ||
        policy == policies.end() || policy->second != policy_sha256)
    {
        error = "Native production quality policy is disabled or differs from qualification; Manual is required";
        return false;
    }
    if (!runtime_binding(error)) return false;
    if (runtime_witness->require_qualified_driver &&
        !one_drs_qualified_driver::current(qualification_sha256))
    {
        error = "Native production scheduler driver is not ready with this runtime qualification";
        return false;
    }
    error.clear(); return true;
}

bool Qualification::prepare_qualified_driver(std::string& record_sha256,
                                             std::string& error) const
{
    record_sha256.clear(); error.clear();
    if (version == 2 || production_attempted)
    {
        if (!runtime_binding(error)) return false;
        record_sha256 = qualification_sha256;
        return true;
    }
    if (record_configured && state == "DISABLED")
    {
        error = "The configured native qualification could not be validated before driver launch";
        return false;
    }
    // A clean fixed driver is usable for Manual and explicit lab evaluation.
    // An empty record identity can never satisfy current(record_sha256).
    return true;
}

bool prepare_qualified_driver(std::string& record_sha256, std::string& error)
{
    return current().prepare_qualified_driver(record_sha256, error);
}

bool allowed(int cluster_id, const std::string& mode, std::string& error,
             const std::string& policy_sha256, bool benefit_enabled)
{
    if (mode == "manual") { error.clear(); return true; }
    const auto& record = current();
    if (!record.allows(cluster_id, mode, policy_sha256, benefit_enabled))
    {
        if (record.state != "QUALIFIED" ||
            record.production_binding(cluster_id, policy_sha256, benefit_enabled, error))
            error = "Native automation mode is not qualified for this binary and cluster";
        return false;
    }
    error.clear();
    return true;
}

bool authorize_change(int cluster_id, const std::string& mode,
                      const std::string& expected_qualification_sha256, std::string& error,
                      const std::string& policy_sha256, bool benefit_enabled)
{
    if (!sha_valid(expected_qualification_sha256) ||
        expected_qualification_sha256 != current().qualification_sha256)
    {
        error = "Native automation qualification changed; refresh and review the current record";
        return false;
    }
    return allowed(cluster_id, mode, error, policy_sha256, benefit_enabled);
}

bool Qualification::optimizer_context(int cluster_id, const std::string& mode,
        const std::string& policy_sha256, bool benefit_enabled, std::string& xml,
        std::string& expected_qualification, std::string& error) const
{
    xml.clear(); expected_qualification.clear(); error.clear();
    if (mode == "manual") return true;
    if (!allows(cluster_id, mode, policy_sha256, benefit_enabled))
    {
        error = "Native optimizer requires the current scoped automation qualification";
        return false;
    }
    if (version == 1 && state == "LAB_QUALIFICATION") return true;
    if (!production_binding(cluster_id, policy_sha256, benefit_enabled, error)) return false;
    for (const auto* kind: {"INTERPRETER", "PYTHON_LIBRARY", "ENTRYPOINT", "SOLVER"})
    {
        const auto found = runtime_witness->required_entries.find(kind);
        if (found == runtime_witness->required_entries.end() || found->second.size() != 7)
        {
            error = "Native qualified executable or library identity is unavailable";
            return false;
        }
    }
    // Every value comes from the strict fixed-profile witness or a validated
    // lowercase digest. The input block precedes admission input hashing.
    xml = "<ONE_DRS_AUTOMATION_CONTEXT><VERSION>1</VERSION><PROFILE>" +
        runtime_witness->profile + "</PROFILE><QUALIFICATION_SHA256>" +
        qualification_sha256 + "</QUALIFICATION_SHA256><RUNTIME_MANIFEST_SHA256>" +
        runtime_manifest_sha256 + "</RUNTIME_MANIFEST_SHA256><CONFIG_SHA256>" +
        config_sha256 + "</CONFIG_SHA256>";
    const char* names[] = {"PATH", "TYPE", "SHA256", "MODE", "UID", "GID", "LINKS"};
    for (const auto* kind: {"INTERPRETER", "PYTHON_LIBRARY", "ENTRYPOINT", "SOLVER"})
    {
        xml += "<" + std::string(kind) + ">";
        const auto& entry = runtime_witness->required_entries.at(kind);
        for (size_t i = 0; i < entry.size(); ++i)
            xml += "<" + std::string(names[i]) + ">" + entry[i] + "</" + names[i] + ">";
        xml += "</" + std::string(kind) + ">";
    }
    xml += "</ONE_DRS_AUTOMATION_CONTEXT>";
    expected_qualification = qualification_sha256;
    return true;
}

bool optimizer_context(int cluster_id, const std::string& mode,
        const std::string& policy_sha256, bool benefit_enabled, std::string& xml,
        std::string& qualification_sha256, std::string& error)
{
    return current().optimizer_context(cluster_id, mode, policy_sha256, benefit_enabled,
        xml, qualification_sha256, error);
}

std::string status_xml(int cluster_id, const std::string& policy_sha256, bool benefit_enabled)
{
    const auto& record = current();
    const bool bound = record.cluster_ids.count(cluster_id) != 0;
    std::string binding_error;
    const bool production_proof_unavailable = record.state == "QUALIFIED" &&
        !record.production_binding(cluster_id, policy_sha256, benefit_enabled, binding_error);
    const bool active = bound && !production_proof_unavailable;
    std::string modes;
    if (active && record.modes.count("partial")) modes = "partial";
    if (active && record.modes.count("full")) modes += modes.empty() ? "full" : ",full";
    // All values below are fixed text or strictly validated ASCII fields.
    const auto state = active ? record.state : std::string("DISABLED");
    const auto reason = production_proof_unavailable ?
        binding_error :
        (!bound && record.state != "DISABLED" ?
         std::string("Cluster is not included in the native automation qualification") : record.reason);
    std::string extra;
    if (record.version == 2)
    {
        extra = "<RUNTIME_MANIFEST_SHA256>" + (active ? record.runtime_manifest_sha256 : "") +
            "</RUNTIME_MANIFEST_SHA256><CONFIG_SHA256>" + (active ? record.config_sha256 : "") +
            "</CONFIG_SHA256><POLICY_SHA256>" + (active ? policy_sha256 : "") +
            "</POLICY_SHA256><ISSUED_UNIX_SECONDS>" +
            std::to_string(active ? record.issued_unix_seconds : 0) +
            "</ISSUED_UNIX_SECONDS><EXPIRES_UNIX_SECONDS>" +
            std::to_string(active ? record.expires_unix_seconds : 0) + "</EXPIRES_UNIX_SECONDS>";
    }
    return "<ONE_DRS_AUTOMATION_QUALIFICATION><VERSION>" + std::to_string(record.version) + "</VERSION><STATE>" + state +
        "</STATE><BINARY_SHA256>" + record.binary_sha256 + "</BINARY_SHA256>" +
        "<QUALIFICATION_SHA256>" + (active ? record.qualification_sha256 : "") +
        "</QUALIFICATION_SHA256><EVIDENCE_SHA256>" + (active ? record.evidence_sha256 : "") +
        "</EVIDENCE_SHA256><MODES>" + modes + "</MODES><REASON>" + reason +
        "</REASON><PHYSICAL_QUALIFICATION>NOT_MEASURED</PHYSICAL_QUALIFICATION>" + extra +
        "</ONE_DRS_AUTOMATION_QUALIFICATION>";
}
}
