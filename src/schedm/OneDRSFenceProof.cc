#include "OneDRSFenceProof.h"
#include <libxml/parser.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <algorithm>
#include <charconv>
#include <climits>
#include <limits>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>

namespace one_drs_fence_proof
{
namespace
{
constexpr const char* PROTOCOL = "ONE_DRS_FENCED_RECOVERY_V1";
constexpr const char* PRODUCTION_PROTOCOL = "ONE_DRS_FENCED_RECOVERY_V2";
constexpr const char* SCOPED_PROTOCOL = "ONE_DRS_FENCED_RECOVERY_V3";
using Doc = std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)>;
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using Bio = std::unique_ptr<BIO, decltype(&BIO_free)>;
using Ctx = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;

[[noreturn]] void invalid(const char* message) { throw std::runtime_error(message); }
bool token(const std::string& s, std::size_t bound = 255)
{
    return !s.empty() && s.size() <= bound &&
        std::all_of(s.begin(), s.end(), [](unsigned char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                   (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c == ':';
        });
}
bool hex(const std::string& s, std::size_t n)
{
    return s.size() == n && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}
std::string bytes_hex(const unsigned char* p, std::size_t size)
{
    constexpr char h[] = "0123456789abcdef";
    std::string out; out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) { out += h[p[i] >> 4]; out += h[p[i] & 15]; }
    return out;
}
std::string tag(const std::string& key, const std::string& value)
{ return '<' + key + '>' + value + "</" + key + '>'; }
template<typename T> std::string tag(const std::string& key, T value)
{ return tag(key, std::to_string(value)); }

// Only the canonical ASCII grammar emitted below is accepted. Reject markup
// extensions before libxml sees them, so even external DTD resolution cannot
// occur. No declaration, entities (including numeric references), namespace,
// attributes, CDATA, comments, or processing instructions are part of this wire.
Doc document(const std::string& xml, const char* root, std::size_t bound)
{
    if (xml.empty() || xml.size() > bound || xml.find("<!") != std::string::npos ||
        xml.find("<?") != std::string::npos || xml.find('&') != std::string::npos ||
        std::any_of(xml.begin(), xml.end(), [](unsigned char c) { return c < 32 || c > 126; }))
        invalid("Fence XML uses a forbidden encoding, entity, declaration, or size");
    Doc doc(xmlReadMemory(xml.data(), static_cast<int>(xml.size()), nullptr, "UTF-8",
                         XML_PARSE_NONET | XML_PARSE_NOERROR | XML_PARSE_NOWARNING), xmlFreeDoc);
    if (!doc || doc->intSubset || doc->extSubset) invalid("Malformed fence XML");
    auto node = xmlDocGetRootElement(doc.get());
    if (!node || node->type != XML_ELEMENT_NODE || node->ns || node->nsDef || node->properties ||
        std::string(reinterpret_cast<const char*>(node->name)) != root || node->prev || node->next)
        invalid("Unexpected fence XML root");
    return doc;
}
std::vector<xmlNodePtr> children(xmlNodePtr parent, const std::vector<std::string>& expected)
{
    std::vector<xmlNodePtr> out;
    for (auto node = parent->children; node; node = node->next)
    {
        if (node->type != XML_ELEMENT_NODE || node->ns || node->nsDef || node->properties)
            invalid("Fence XML has noncanonical children or attributes");
        if (out.size() >= expected.size() || expected[out.size()] != reinterpret_cast<const char*>(node->name))
            invalid("Fence XML has missing, duplicate, unordered, or unknown fields");
        out.push_back(node);
    }
    if (out.size() != expected.size()) invalid("Fence XML is missing required fields");
    return out;
}
std::vector<xmlNodePtr> repeated(xmlNodePtr parent, const char* name, std::size_t limit)
{
    std::vector<xmlNodePtr> out;
    for (auto node = parent->children; node; node = node->next)
    {
        if (out.size() == limit || node->type != XML_ELEMENT_NODE || node->ns || node->nsDef ||
            node->properties || std::string(reinterpret_cast<const char*>(node->name)) != name)
            invalid("Fence XML collection is malformed or exceeds its bound");
        out.push_back(node);
    }
    return out;
}
std::string text(xmlNodePtr node)
{
    if (!node->children) return "";
    if (node->children->type != XML_TEXT_NODE || node->children->next)
        invalid("Fence XML scalar has noncanonical content");
    return reinterpret_cast<const char*>(node->children->content);
}
template<typename T> T number(xmlNodePtr node)
{
    const auto value = text(node);
    if (value.empty() || (value.size() > 1 && value[0] == '0') ||
        !std::all_of(value.begin(), value.end(), [](char c) { return c >= '0' && c <= '9'; }))
        invalid("Fence XML integer is not canonical unsigned decimal");
    T result{};
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
    if (parsed.ec != std::errc() || parsed.ptr != value.data() + value.size())
        invalid("Fence XML integer overflows its native type");
    return result;
}
HostBinding host(xmlNodePtr node)
{
    const auto fields = children(node, {"ID", "NAME", "CLUSTER_ID", "UUID", "INCARNATION"});
    HostBinding value;
    value.id = number<int>(fields[0]); value.name = text(fields[1]);
    value.cluster_id = number<int>(fields[2]); value.uuid = text(fields[3]); value.incarnation = text(fields[4]);
    if (!token(value.name) || !uuid(value.uuid) || !hex64(value.incarnation)) invalid("Invalid configured host identity");
    return value;
}
VMHistory vm(xmlNodePtr node)
{
    const auto f = children(node, {"ID", "VM_STIME", "SEQUENCE", "HOST_ID", "CLUSTER_ID", "DATASTORE_ID", "HISTORY_STIME", "DEPLOY_ID"});
    VMHistory value;
    value.id = number<int>(f[0]); value.vm_stime = number<std::int64_t>(f[1]);
    value.sequence = number<int>(f[2]); value.host_id = number<int>(f[3]); value.cluster_id = number<int>(f[4]);
    value.datastore_id = number<int>(f[5]); value.history_stime = number<std::int64_t>(f[6]); value.deploy_id = text(f[7]);
    if (value.vm_stime <= 0 || value.history_stime <= 0 || !token(value.deploy_id))
        invalid("Fence VM identity lacks an acknowledged started history");
    return value;
}
Key public_key(const std::string& pem)
{
    if (pem.size() > 4096) invalid("Fence public key exceeds its bound");
    Bio input(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    Key key(input ? PEM_read_bio_PUBKEY(input.get(), nullptr, nullptr, nullptr) : nullptr, EVP_PKEY_free);
    if (!key || EVP_PKEY_base_id(key.get()) != EVP_PKEY_ED25519) invalid("Fence authority must use Ed25519");
    Bio output(BIO_new(BIO_s_mem()), BIO_free);
    if (!output || PEM_write_bio_PUBKEY(output.get(), key.get()) != 1) invalid("Cannot canonicalize fence authority key");
    char* data = nullptr;
    const auto size = BIO_get_mem_data(output.get(), &data);
    if (size < 0 || std::string(data, static_cast<std::size_t>(size)) != pem)
        invalid("Fence public key PEM is not one canonical public key");
    return key;
}
}

bool hex64(const std::string& s) { return hex(s, 64); }
bool uuid(const std::string& s)
{
    if (s.size() != 36) return false;
    for (std::size_t i = 0; i < s.size(); ++i)
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (s[i] != '-') return false; }
        else if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
    return true;
}
std::string sha256(const std::string& value)
{
    unsigned char digest[EVP_MAX_MD_SIZE]; unsigned int length = 0;
    if (EVP_Digest(value.data(), value.size(), digest, &length, EVP_sha256(), nullptr) != 1 || length != 32) return "";
    return bytes_hex(digest, length);
}
std::string random_identity()
{
    unsigned char bytes[32];
    return RAND_bytes(bytes, sizeof(bytes)) == 1 ? bytes_hex(bytes, sizeof(bytes)) : "";
}
std::string base64(const std::string& value)
{
    if (value.size() > static_cast<std::size_t>(INT_MAX / 2)) return "";
    std::string result(4 * ((value.size() + 2) / 3) + 1, '\0');
    const int size = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(&result[0]),
        reinterpret_cast<const unsigned char*>(value.data()), static_cast<int>(value.size()));
    if (size < 0) return "";
    result.resize(static_cast<std::size_t>(size)); return result;
}
bool unbase64(const std::string& value, std::string& result)
{
    result.clear();
    if (value.empty()) return true;
    if (value.size() > MAX_ENVELOPE * 4 || value.size() % 4 != 0) return false;
    result.resize(value.size() / 4 * 3);
    int size = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(&result[0]),
        reinterpret_cast<const unsigned char*>(value.data()), static_cast<int>(value.size()));
    if (size < 0) { result.clear(); return false; }
    if (value.back() == '=') --size;
    if (value.size() > 1 && value[value.size() - 2] == '=') --size;
    if (size < 0) { result.clear(); return false; }
    result.resize(static_cast<std::size_t>(size));
    if (base64(result) != value) { result.clear(); return false; }
    return true;
}
std::string HostBinding::to_xml() const
{
    return "<HOST>" + tag("ID", id) + tag("NAME", name) + tag("CLUSTER_ID", cluster_id) +
        tag("UUID", uuid) + tag("INCARNATION", incarnation) + "</HOST>";
}
std::string Configuration::to_xml() const
{
    std::string out = "<ONE_DRS_FENCE_CONFIGURATION><VERSION>1</VERSION>" + tag("REALM", realm) +
        tag("AUTHORITY_EPOCH", authority_epoch) + tag("CANDIDATE_SHA256", candidate_sha256) +
        tag("PUBLIC_KEY_SHA256", sha256(public_key_pem)) + tag("PUBLIC_KEY_PEM", base64(public_key_pem)) + "<HOSTS>";
    for (const auto& item : hosts) out += item.second.to_xml();
    return out + "</HOSTS></ONE_DRS_FENCE_CONFIGURATION>";
}
std::string VMHistory::to_xml() const
{
    return "<VM>" + tag("ID", id) + tag("VM_STIME", vm_stime) + tag("SEQUENCE", sequence) +
        tag("HOST_ID", host_id) + tag("CLUSTER_ID", cluster_id) + tag("DATASTORE_ID", datastore_id) +
        tag("HISTORY_STIME", history_stime) + tag("DEPLOY_ID", deploy_id) + "</VM>";
}
std::string Proof::to_xml() const
{
    std::string out = "<ONE_DRS_FENCE_PAYLOAD>" + tag("PROTOCOL", std::string(survivor_scope ? SCOPED_PROTOCOL : physical_evidence_sha256.empty() ? PROTOCOL : PRODUCTION_PROTOCOL)) + tag("KIND", kind) +
        tag("REALM", realm) + tag("AUTHORITY_EPOCH", authority_epoch) + tag("SEQUENCE", sequence) +
        tag("EVENT_ID", event_id) + tag("ISSUED_AT", issued_at) + tag("EXPIRES_AT", expires_at) +
        tag("CONFIGURATION_SHA256", configuration_sha256) + tag("CANDIDATE_SHA256", candidate_sha256) +
        tag("POLICY_SHA256", policy_sha256) + host.to_xml() + tag("ERROR_EPOCH", error_epoch) +
        tag("SOURCE_BOOT_ID", source_boot_id) + "<SOURCE_POWER_STATE>OFF</SOURCE_POWER_STATE>" +
        tag("CLAIM_SHA256", claim_sha256) + "<AFFECTED_VMS>";
    for (const auto& value : affected) out += value.to_xml();
    out += "</AFFECTED_VMS>";
    if (!physical_evidence_sha256.empty()) out += tag("PHYSICAL_EVIDENCE_SHA256", physical_evidence_sha256);
    if (survivor_scope)
    {
        out += "<SURVIVORS>";
        for (const auto& value : survivors) out += value.to_xml();
        out += "</SURVIVORS>";
    }
    return out + "</ONE_DRS_FENCE_PAYLOAD>";
}
std::string wrap(const std::string& payload, const std::string& signature)
{
    return "<ONE_DRS_FENCE_PROOF><VERSION>1</VERSION>" + tag("PAYLOAD", base64(payload)) +
        tag("SIGNATURE", signature) + "</ONE_DRS_FENCE_PROOF>";
}
bool parse_configuration(const std::string& xml, Configuration& config, std::string& error)
{
    try
    {
        auto doc = document(xml, "ONE_DRS_FENCE_CONFIGURATION", MAX_ENVELOPE);
        const auto f = children(xmlDocGetRootElement(doc.get()),
            {"VERSION", "REALM", "AUTHORITY_EPOCH", "CANDIDATE_SHA256", "PUBLIC_KEY_SHA256", "PUBLIC_KEY_PEM", "HOSTS"});
        Configuration value;
        if (number<int>(f[0]) != 1) invalid("Unsupported fence configuration version");
        value.realm = text(f[1]); value.authority_epoch = text(f[2]); value.candidate_sha256 = text(f[3]);
        if (!token(value.realm, 128) || !hex64(value.authority_epoch) || !hex64(value.candidate_sha256) ||
            !unbase64(text(f[5]), value.public_key_pem) || sha256(value.public_key_pem) != text(f[4]))
            invalid("Fence configuration identity or key pin is invalid");
        public_key(value.public_key_pem);
        std::set<std::string> names, uuids, incarnations;
        for (auto node : repeated(f[6], "HOST", 1024))
        {
            auto h = host(node);
            if (!value.hosts.emplace(h.id, h).second || !names.insert(h.name).second ||
                !uuids.insert(h.uuid).second || !incarnations.insert(h.incarnation).second)
                invalid("Fence host mapping contains a duplicate identity");
        }
        if (value.hosts.empty() || value.to_xml() != xml) invalid("Fence configuration is empty or noncanonical");
        config = std::move(value); error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}
bool verify(const std::string& envelope, const Configuration& config,
            const std::string& config_sha, std::int64_t now, bool fresh, Proof& proof, std::string& error)
{
    try
    {
        auto doc = document(envelope, "ONE_DRS_FENCE_PROOF", MAX_ENVELOPE);
        const auto outer = children(xmlDocGetRootElement(doc.get()), {"VERSION", "PAYLOAD", "SIGNATURE"});
        Proof p;
        const auto sig = text(outer[2]);
        if (number<int>(outer[0]) != 1 || !hex(sig, 128) || !unbase64(text(outer[1]), p.payload) ||
            wrap(p.payload, sig) != envelope) invalid("Fence envelope is not canonical version 1");
        auto inner = document(p.payload, "ONE_DRS_FENCE_PAYLOAD", MAX_ENVELOPE);
        p.survivor_scope = p.payload.find("<ONE_DRS_FENCE_PAYLOAD><PROTOCOL>ONE_DRS_FENCED_RECOVERY_V3</PROTOCOL>") == 0;
        const bool production = p.survivor_scope ||
            p.payload.find("<ONE_DRS_FENCE_PAYLOAD><PROTOCOL>ONE_DRS_FENCED_RECOVERY_V2</PROTOCOL>") == 0;
        std::vector<std::string> fields = {"PROTOCOL", "KIND", "REALM", "AUTHORITY_EPOCH", "SEQUENCE",
            "EVENT_ID", "ISSUED_AT", "EXPIRES_AT", "CONFIGURATION_SHA256", "CANDIDATE_SHA256", "POLICY_SHA256", "HOST",
            "ERROR_EPOCH", "SOURCE_BOOT_ID", "SOURCE_POWER_STATE", "CLAIM_SHA256", "AFFECTED_VMS"};
        if (production) fields.emplace_back("PHYSICAL_EVIDENCE_SHA256");
        if (p.survivor_scope) fields.emplace_back("SURVIVORS");
        const auto f = children(xmlDocGetRootElement(inner.get()), fields);
        if (text(f[0]) != (p.survivor_scope ? SCOPED_PROTOCOL : production ? PRODUCTION_PROTOCOL : PROTOCOL) ||
            text(f[14]) != "OFF") invalid("Fence purpose or power assertion is invalid");
        if (production)
        {
            p.physical_evidence_sha256 = text(f[17]);
            if (!hex64(p.physical_evidence_sha256)) invalid("Production fence lacks independently verified physical evidence binding");
        }
        p.kind = text(f[1]); p.realm = text(f[2]); p.authority_epoch = text(f[3]);
        p.sequence = number<std::uint64_t>(f[4]); p.event_id = text(f[5]);
        p.issued_at = number<std::int64_t>(f[6]); p.expires_at = number<std::int64_t>(f[7]);
        p.configuration_sha256 = text(f[8]); p.candidate_sha256 = text(f[9]); p.policy_sha256 = text(f[10]);
        p.host = host(f[11]); p.error_epoch = text(f[12]); p.source_boot_id = text(f[13]); p.claim_sha256 = text(f[15]);
        if ((p.kind != "CLAIM" && p.kind != "REFRESH" && p.kind != "REVOKE") || !p.sequence || !hex64(p.event_id) || !hex64(config_sha) ||
            p.configuration_sha256 != config_sha || p.realm != config.realm || p.authority_epoch != config.authority_epoch ||
            p.candidate_sha256 != config.candidate_sha256 || !hex64(p.policy_sha256) || !hex64(p.error_epoch) || !uuid(p.source_boot_id) ||
            (p.kind == "CLAIM" ? !p.claim_sha256.empty() : !hex64(p.claim_sha256)))
            invalid("Fence proof does not match the configured candidate, authority, or purpose");
        const auto h = config.hosts.find(p.host.id);
        if (h == config.hosts.end() || h->second.to_xml() != p.host.to_xml()) invalid("Fence host mapping does not match native custody");
        if (p.issued_at <= 0 || p.expires_at <= p.issued_at || p.expires_at - p.issued_at > MAX_TTL ||
            (fresh && (now <= 0 || p.issued_at > now + 5 || now >= p.expires_at)))
            invalid("Fence proof freshness is invalid or expired");
        int previous = -1;
        for (auto node : repeated(f[16], "VM", MAX_VMS))
        {
            auto v = vm(node);
            if (v.id <= previous || v.host_id != p.host.id || v.cluster_id != p.host.cluster_id)
                invalid("Fence affected histories must be unique, ordered, and source-bound");
            previous = v.id; p.affected.emplace_back(std::move(v));
        }
        if (p.survivor_scope)
        {
            int prior_id = -1;
            for (auto node : repeated(f[18], "HOST", 256))
            {
                auto survivor = host(node);
                const auto pinned = config.hosts.find(survivor.id);
                if (survivor.id <= prior_id || survivor.id == p.host.id ||
                    survivor.cluster_id != p.host.cluster_id || pinned == config.hosts.end() ||
                    pinned->second.to_xml() != survivor.to_xml())
                    invalid("Survivor scope does not match the exact pinned same-cluster host mapping");
                prior_id = survivor.id;
                p.survivors.emplace_back(std::move(survivor));
            }
            if ((p.kind == "REVOKE") != p.survivors.empty())
                invalid("Only revocation may carry an empty survivor scope");
        }
        if (p.to_xml() != p.payload) invalid("Fence payload is not canonical");
        unsigned char bytes[64];
        for (std::size_t i = 0; i < 64; ++i)
        {
            const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
            bytes[i] = static_cast<unsigned char>((nibble(sig[2*i]) << 4) | nibble(sig[2*i+1]));
        }
        auto key = public_key(config.public_key_pem); Ctx ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        if (!ctx || EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, key.get()) != 1 ||
            EVP_DigestVerify(ctx.get(), bytes, sizeof(bytes), reinterpret_cast<const unsigned char*>(p.payload.data()), p.payload.size()) != 1)
            invalid("Fence proof signature is invalid");
        p.envelope = envelope; proof = std::move(p); error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}
namespace
{
bool same_hold(const Proof& left, const Proof& right)
{
    return left.realm == right.realm && left.authority_epoch == right.authority_epoch &&
        left.configuration_sha256 == right.configuration_sha256 &&
        left.candidate_sha256 == right.candidate_sha256 && left.event_id == right.event_id &&
        left.host.to_xml() == right.host.to_xml() && left.error_epoch == right.error_epoch &&
        left.source_boot_id == right.source_boot_id && left.policy_sha256 == right.policy_sha256;
}
bool same_vm(const VMHistory& left, const VMHistory& right)
{
    return left.id == right.id && left.vm_stime == right.vm_stime && left.host_id == right.host_id &&
        left.cluster_id == right.cluster_id && left.datastore_id == right.datastore_id &&
        left.deploy_id == right.deploy_id;
}
}

bool refresh_transition(const Proof& prior, const Proof& incoming, std::string& error)
{
    if ((prior.kind != "CLAIM" && prior.kind != "REFRESH") || incoming.kind != "REFRESH" ||
        !same_hold(prior, incoming) || incoming.sequence <= prior.sequence ||
        incoming.claim_sha256 != sha256(prior.payload) ||
        (!prior.physical_evidence_sha256.empty() && incoming.physical_evidence_sha256.empty()) ||
        (prior.survivor_scope && !incoming.survivor_scope))
    { error = "Refresh must bind the exact active proof and unchanged physical source hold"; return false; }
    // V3 requires fresh independent observations even when a cancellation
    // pair advanced. Historical V1/V2 wire behavior remains readable.
    if (incoming.survivor_scope &&
        (incoming.issued_at <= prior.issued_at ||
         incoming.physical_evidence_sha256 == prior.physical_evidence_sha256))
    { error = "Scoped refresh requires new physical observations"; return false; }
    bool advanced = false;
    for (const auto& current : incoming.affected)
    {
        const auto old = std::lower_bound(prior.affected.begin(), prior.affected.end(), current.id,
            [](const VMHistory& v, int id) { return v.id < id; });
        if (old == prior.affected.end() || !same_vm(*old, current))
        { error = "Refresh cannot add, replace or relocate an affected VM identity"; return false; }
        if (*old == current) continue;
        if (static_cast<std::int64_t>(current.sequence) != static_cast<std::int64_t>(old->sequence) + 2 ||
            current.history_stime < old->history_stime)
        { error = "Refresh requires exactly one later canceled native admission pair"; return false; }
        advanced = true;
    }
    // A V2 production issuer may renew only after obtaining NEW, independently
    // signed compute and storage observations. Native exact_affected and
    // refresh_lineage still reject any pending driver, invented history, added
    // VM or uncompleted removal. V1 keeps its original nonrenewable semantics.
    const bool observed_again = hex64(prior.physical_evidence_sha256) && hex64(incoming.physical_evidence_sha256) &&
        incoming.physical_evidence_sha256 != prior.physical_evidence_sha256 && incoming.issued_at > prior.issued_at;
    if (!advanced && !observed_again)
    { error = "Refresh requires a current VM with a proven canceled admission; unchanged authority is not renewable"; return false; }
    error.clear(); return true;
}

std::string Record::to_xml() const
{
    std::string out = "<ONE_DRS_FENCE_RECORD><VERSION>2</VERSION>" + tag("CONFIGURATION_SHA256", configuration_sha256) +
        tag("HOST_ID", host_id) + tag("CLAIM", base64(claim)) + "<REFRESHES>";
    for (const auto& proof : refreshes) out += tag("PROOF", base64(proof));
    out += "</REFRESHES>" + tag("REVOCATION", base64(revocation)) + "<USED_EVENTS>";
    for (const auto& event : used_events) out += tag("ID", event);
    return out + "</USED_EVENTS></ONE_DRS_FENCE_RECORD>";
}
bool parse_record(const std::string& body, const Configuration& config, const std::string& config_sha,
                  Record& record, Proof& claim, Proof& revocation, std::string& error)
{
    try
    {
        auto doc = document(body, "ONE_DRS_FENCE_RECORD", 4 * MAX_ENVELOPE);
        const auto f = children(xmlDocGetRootElement(doc.get()), {"VERSION", "CONFIGURATION_SHA256", "HOST_ID", "CLAIM", "REFRESHES", "REVOCATION", "USED_EVENTS"});
        Record r;
        r.configuration_sha256 = text(f[1]); r.host_id = number<int>(f[2]);
        if (number<int>(f[0]) != 2 || r.configuration_sha256 != config_sha ||
            !unbase64(text(f[3]), r.claim) || !unbase64(text(f[5]), r.revocation) || r.claim.empty())
            invalid("Native fence record identity is malformed");
        std::set<std::string> seen;
        for (auto node : repeated(f[6], "ID", 4096))
        {
            const auto value = text(node);
            if (!hex64(value) || !seen.insert(value).second) invalid("Native fence event tombstones are malformed");
            r.used_events.push_back(value);
        }
        Proof c, v; std::string failure;
        if (!verify(r.claim, config, config_sha, 0, false, c, failure) || c.kind != "CLAIM" || c.host.id != r.host_id ||
            r.used_events.empty() || r.used_events.back() != c.event_id) invalid("Native fence claim failed durable verification");
        for (auto node : repeated(f[4], "PROOF", MAX_REFRESHES))
        {
            std::string envelope; Proof next;
            if (!unbase64(text(node), envelope) ||
                !verify(envelope, config, config_sha, 0, false, next, failure) ||
                !refresh_transition(c, next, failure))
                invalid("Native fence refresh chain failed durable verification");
            r.refreshes.push_back(envelope);
            c = std::move(next);
        }
        if (!r.revocation.empty())
        {
            if (!verify(r.revocation, config, config_sha, 0, false, v, failure) || v.kind != "REVOKE" ||
                !same_hold(c, v) || v.claim_sha256 != sha256(c.payload) || v.sequence <= c.sequence ||
                (c.survivor_scope && !v.survivor_scope) || v.affected != c.affected)
                invalid("Native fence revocation does not revoke its exact claim");
        }
        if (r.to_xml() != body) invalid("Native fence record is not canonical");
        record = std::move(r); claim = std::move(c); revocation = std::move(v); error.clear(); return true;
    }
    catch (const std::exception& e) { error = e.what(); return false; }
}
bool append_record(Record& r, const Proof& incoming, const Proof* prior, const Proof* revoked, std::string& error)
{
    if ((prior && (!revoked || revoked->envelope.empty()) && incoming.kind == "CLAIM") ||
        (prior && incoming.sequence <= (revoked && !revoked->envelope.empty() ? revoked->sequence : prior->sequence)))
    { error = "Fence context is active or this authority sequence was already consumed; use read-only info after uncertainty"; return false; }
    Record next = r;
    if (incoming.kind == "CLAIM")
    {
        if (r.used_events.size() >= 4096 || std::find(r.used_events.begin(), r.used_events.end(), incoming.event_id) != r.used_events.end())
        { error = "Fence event was already consumed or the durable tombstone bound is reached"; return false; }
        next.host_id = incoming.host.id; next.configuration_sha256 = incoming.configuration_sha256;
        next.claim = incoming.envelope; next.refreshes.clear(); next.revocation.clear(); next.used_events.push_back(incoming.event_id);
    }
    else if (incoming.kind == "REFRESH")
    {
        if (!prior || (revoked && !revoked->envelope.empty()) || next.claim.empty() ||
            next.refreshes.size() >= MAX_REFRESHES || !refresh_transition(*prior, incoming, error))
        { if (error.empty()) error = "Refresh requires an active source hold within the bounded native chain"; return false; }
        next.refreshes.push_back(incoming.envelope);
    }
    else
    {
        if (!prior || (revoked && !revoked->envelope.empty()) || incoming.kind != "REVOKE" ||
            incoming.claim_sha256 != sha256(prior->payload) || !same_hold(*prior, incoming) ||
            (prior->survivor_scope && !incoming.survivor_scope) || incoming.affected != prior->affected)
        { error = "Revocation requires the exact active native fence claim"; return false; }
        next.revocation = incoming.envelope;
    }
    if (next.to_xml().size() > 4 * MAX_ENVELOPE) { error = "Native fence record exceeds its durable bound"; return false; }
    r = std::move(next);
    error.clear(); return true;
}
}

