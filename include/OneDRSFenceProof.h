#ifndef ONE_DRS_FENCE_PROOF_H
#define ONE_DRS_FENCE_PROOF_H

#include <cstdint>
#include <map>
#include <string>
#include <vector>

// Dependency-bounded wire verification. This module has no native mutation,
// clock, configuration-file, or database access. Callers supply trusted inputs.
namespace one_drs_fence_proof
{
constexpr std::size_t MAX_ENVELOPE = 512 * 1024;
constexpr std::size_t MAX_VMS = 1024;
constexpr std::size_t MAX_REFRESHES = 32;
constexpr std::int64_t MAX_TTL = 45;

struct HostBinding
{
    int id = -1;
    int cluster_id = -1;
    std::string name, uuid, incarnation;
    std::string to_xml() const;
};

struct Configuration
{
    std::string realm, authority_epoch, candidate_sha256, public_key_pem;
    std::map<int, HostBinding> hosts;
    std::string to_xml() const;
};

struct VMHistory
{
    int id = -1, sequence = -1, host_id = -1, cluster_id = -1, datastore_id = -1;
    std::int64_t vm_stime = 0, history_stime = 0;
    std::string deploy_id;
    std::string to_xml() const;
    bool operator==(const VMHistory& other) const { return to_xml() == other.to_xml(); }
};

struct Proof
{
    std::string kind; // CLAIM, REFRESH or REVOKE; all attest the same source hold.
    std::string realm, authority_epoch, event_id, configuration_sha256;
    std::string candidate_sha256, policy_sha256, error_epoch, source_boot_id;
    std::string claim_sha256; // Empty for CLAIM; exact active payload SHA otherwise.
    // V2 production issuer binds independently signed compute/storage evidence.
    // Empty retains the original, nonrenewable V1 compatibility protocol.
    std::string physical_evidence_sha256;
    // V3: exact independently admitted survivor bindings. An empty set is
    // legal only for revocation. Retain V1/V2 parsing for existing custody.
    bool survivor_scope = false;
    std::vector<HostBinding> survivors;
    std::uint64_t sequence = 0;
    std::int64_t issued_at = 0, expires_at = 0;
    HostBinding host;
    std::vector<VMHistory> affected;
    std::string payload, envelope;
    std::string to_xml() const;
};

bool hex64(const std::string& value);
bool uuid(const std::string& value);
std::string sha256(const std::string& value);
std::string random_identity();
std::string base64(const std::string& value);
bool unbase64(const std::string& value, std::string& result);
bool parse_configuration(const std::string& xml, Configuration& config, std::string& error);
bool verify(const std::string& envelope, const Configuration& config,
            const std::string& configuration_sha256, std::int64_t now,
            bool require_fresh, Proof& proof, std::string& error);
std::string wrap(const std::string& payload, const std::string& signature_hex);

// Durable native-record framing. Expiry limits admission, not the lifetime of
// the registered power hold. Every retained proof is reverified on read.
struct Record
{
    int host_id = -1;
    std::string configuration_sha256, claim, revocation;
    // Keep original signed inventories, including members removed only after
    // native recovery. Each link binds the immediately preceding active proof.
    std::vector<std::string> refreshes;
    std::vector<std::string> used_events;
    std::string to_xml() const;
};
bool parse_record(const std::string& body, const Configuration& config,
                  const std::string& configuration_sha256, Record& record,
                  Proof& claim, Proof& revocation, std::string& error);
bool append_record(Record& record, const Proof& incoming,
                   const Proof* prior_claim, const Proof* prior_revocation,
                   std::string& error);
// Wire-level restrictions only. Native mutation must additionally prove every
// changed history is its exact pre-driver cancellation and every removal has
// completed recovery. No wire signature can substitute for those native facts.
bool refresh_transition(const Proof& prior, const Proof& incoming, std::string& error);
}
#endif

