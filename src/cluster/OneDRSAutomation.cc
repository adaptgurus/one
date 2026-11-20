#include "OneDRSAutomation.h"
#include "Nebula.h"

#include <openssl/evp.h>
#include <libxml/parser.h>
#include <libxml/tree.h>
#include <array>
#include <cerrno>
#include <cctype>
#include <climits>
#include <fcntl.h>
#include <iomanip>
#include <memory>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>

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

Qualification load()
{
    Qualification result;
    result.binary_sha256 = binary_digest();
    if (!sha_valid(result.binary_sha256))
    {
        result.reason = "The running native binary identity is unavailable";
        return result;
    }
    std::string path;
    Nebula::instance().get_configuration_attribute("ONE_DRS_AUTOMATION_QUALIFICATION_FILE", path);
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
    return parsed;
}

const Qualification& current()
{
    static const Qualification record = load();
    return record;
}
}

bool Qualification::allows(int cluster_id, const std::string& mode) const
{
    return mode == "manual" ||
        ((state == "LAB_QUALIFICATION" || state == "QUALIFIED") &&
         sha_valid(binary_sha256) && sha_valid(qualification_sha256) &&
         sha_valid(evidence_sha256) && cluster_ids.count(cluster_id) && modes.count(mode));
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
    const std::array<std::string, 6> names = {
        "VERSION", "STATE", "BINARY_SHA256", "EVIDENCE_SHA256", "MODES", "CLUSTER_IDS"};
    std::array<std::string, 6> values;
    size_t index = 0;
    for (auto node = root->children; node; node = node->next)
    {
        if (node->type == XML_TEXT_NODE && whitespace(node->content)) continue;
        if (index >= names.size() || !xmlStrEqual(node->name, BAD_CAST names[index].c_str()) ||
            !scalar(node, values[index]))
            return fail("Native automation qualification fields are invalid or out of order");
        ++index;
    }
    if (index != names.size() || values[0] != "1" ||
        (values[1] != "LAB_QUALIFICATION" && values[1] != "QUALIFIED") ||
        values[2] != actual_binary_sha256 || !sha_valid(values[3]))
        return fail("Native automation qualification identity or state is invalid");
    Qualification candidate;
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
    candidate.reason = candidate.state == "LAB_QUALIFICATION" ?
        "Authorized for isolated lab evaluation only" :
        "Native automation qualification is bound to this binary and evidence record";
    result = std::move(candidate);
    error.clear();
    return true;
}

bool allowed(int cluster_id, const std::string& mode, std::string& error)
{
    if (mode == "manual") { error.clear(); return true; }
    const auto& record = current();
    if (!record.allows(cluster_id, mode))
    {
        error = "Native automation mode is not qualified for this binary and cluster";
        return false;
    }
    error.clear();
    return true;
}

bool authorize_change(int cluster_id, const std::string& mode,
                      const std::string& expected_qualification_sha256, std::string& error)
{
    if (!sha_valid(expected_qualification_sha256) ||
        expected_qualification_sha256 != current().qualification_sha256)
    {
        error = "Native automation qualification changed; refresh and review the current record";
        return false;
    }
    return allowed(cluster_id, mode, error);
}

std::string status_xml(int cluster_id)
{
    const auto& record = current();
    const bool bound = record.cluster_ids.count(cluster_id) != 0;
    std::string modes;
    if (record.allows(cluster_id, "partial")) modes = "partial";
    if (record.allows(cluster_id, "full")) modes += modes.empty() ? "full" : ",full";
    // All values below are fixed text or strictly validated ASCII fields.
    const auto state = bound ? record.state : std::string("DISABLED");
    const auto reason = !bound && record.state != "DISABLED" ?
        std::string("Cluster is not included in the native automation qualification") : record.reason;
    return "<ONE_DRS_AUTOMATION_QUALIFICATION><VERSION>1</VERSION><STATE>" + state +
        "</STATE><BINARY_SHA256>" + record.binary_sha256 + "</BINARY_SHA256>" +
        "<QUALIFICATION_SHA256>" + (bound ? record.qualification_sha256 : "") +
        "</QUALIFICATION_SHA256><EVIDENCE_SHA256>" + (bound ? record.evidence_sha256 : "") +
        "</EVIDENCE_SHA256><MODES>" + modes + "</MODES><REASON>" + reason +
        "</REASON><PHYSICAL_QUALIFICATION>NOT_MEASURED</PHYSICAL_QUALIFICATION>" +
        "</ONE_DRS_AUTOMATION_QUALIFICATION>";
}
}
