#include "OneDRSFenceProof.h"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <algorithm>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>

namespace w = one_drs_fence_proof;
using Key = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
int checks = 0;
void check(bool value, const std::string& name)
{
    if (!value) throw std::runtime_error("FAIL " + name);
    ++checks; std::cout << "PASS " << name << '\n';
}
Key keypair()
{
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> c(EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr), EVP_PKEY_CTX_free);
    EVP_PKEY* value = nullptr;
    if (!c || EVP_PKEY_keygen_init(c.get()) != 1 || EVP_PKEY_keygen(c.get(), &value) != 1) throw std::runtime_error("keygen failed");
    return Key(value, EVP_PKEY_free);
}
std::string pem(EVP_PKEY* key)
{
    std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
    if (!bio || PEM_write_bio_PUBKEY(bio.get(), key) != 1) throw std::runtime_error("public key failed");
    char* text = nullptr; const auto size = BIO_get_mem_data(bio.get(), &text);
    return std::string(text, static_cast<std::size_t>(size));
}
std::string sign(const std::string& payload, EVP_PKEY* key)
{
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    unsigned char bytes[64]; std::size_t size = sizeof(bytes);
    if (!ctx || EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, key) != 1 ||
        EVP_DigestSign(ctx.get(), bytes, &size, reinterpret_cast<const unsigned char*>(payload.data()), payload.size()) != 1 || size != 64)
        throw std::runtime_error("sign failed");
    constexpr char h[] = "0123456789abcdef"; std::string signature;
    for (auto b : bytes) { signature += h[b >> 4]; signature += h[b & 15]; }
    return w::wrap(payload, signature);
}
std::string changed(std::string text, const std::string& before, const std::string& after)
{
    const auto i = text.find(before);
    if (i == std::string::npos) throw std::runtime_error("bad test mutation");
    text.replace(i, before.size(), after); return text;
}

int main()
{
    try
    {
        auto key = keypair(); auto wrong_key = keypair();
        w::Configuration config;
        config.realm = "owned-qualification"; config.authority_epoch = std::string(64, 'a');
        config.candidate_sha256 = std::string(64, 'b'); config.public_key_pem = pem(key.get());
        w::HostBinding host;
        host.id = 0; host.cluster_id = 3; host.name = "compute-01.test";
        host.uuid = "7f0e6ce9-dd5d-4598-a863-5fac81b27bc1"; host.incarnation = std::string(64, 'c');
        config.hosts[0] = host;
        const auto xml = config.to_xml(); const auto config_sha = w::sha256(xml);
        w::Configuration parsed_config; std::string error;
        check(w::parse_configuration(xml, parsed_config, error) && parsed_config.to_xml() == xml, "canonical configured public key and exact host map roundtrip");
        auto c2 = config; c2.hosts[1] = host; c2.hosts[1].id = 1;
        check(!w::parse_configuration(c2.to_xml(), parsed_config, error), "duplicate physical host mapping refused");
        check(!w::parse_configuration(changed(xml, "<VERSION>1</VERSION>", "<VERSION>01</VERSION>"), parsed_config, error), "noncanonical configuration integer refused");
        check(!w::parse_configuration(changed(xml, "<PUBLIC_KEY_SHA256>" + w::sha256(config.public_key_pem), "<PUBLIC_KEY_SHA256>" + std::string(64, '0')), parsed_config, error), "wrong key pin refused");
        c2 = config; c2.public_key_pem += "garbage";
        check(!w::parse_configuration(c2.to_xml(), parsed_config, error), "appended PEM material refused");

        w::Proof p;
        p.kind = "CLAIM"; p.realm = config.realm; p.authority_epoch = config.authority_epoch;
        p.sequence = 17; p.event_id = std::string(64, 'd'); p.issued_at = 1700000000; p.expires_at = p.issued_at + 45;
        p.configuration_sha256 = config_sha; p.candidate_sha256 = config.candidate_sha256;
        p.policy_sha256 = std::string(64, 'e'); p.host = host; p.error_epoch = std::string(64, 'f');
        p.source_boot_id = "3f3f7e61-e460-48af-868a-d806f9c7afb2";
        w::VMHistory vm;
        vm.id = 12; vm.vm_stime = 1600000000; vm.sequence = 4; vm.host_id = 0;
        vm.cluster_id = 3; vm.datastore_id = 0; vm.history_stime = 1699999990; vm.deploy_id = "one-12";
        p.affected.push_back(vm);
        vm.id = 19; vm.sequence = 7; vm.deploy_id = "one-19"; p.affected.push_back(vm);
        w::Proof verified;
        const auto envelope = sign(p.to_xml(), key.get());
        check(w::verify(envelope, config, config_sha, p.issued_at + 1, true, verified, error) && verified.payload == p.to_xml(), "real Ed25519 claim with exact two-VM history inventory");
        p = verified;
        check(!w::verify(sign(p.payload, wrong_key.get()), config, config_sha, p.issued_at, true, verified, error), "foreign signature refused");
        check(!w::verify(changed(envelope, "<VERSION>1</VERSION>", "<VERSION>2</VERSION>"), config, config_sha, p.issued_at, true, verified, error), "outer protocol version refused");
        check(!w::verify(envelope + " ", config, config_sha, p.issued_at, true, verified, error), "trailing outer encoding ambiguity refused");
        check(!w::verify(envelope, config, std::string(64, '0'), p.issued_at, true, verified, error), "foreign configured authority generation refused");
        check(!w::verify(envelope, config, config_sha, p.expires_at, true, verified, error), "expiry boundary refuses registration");
        check(w::verify(envelope, config, config_sha, p.expires_at - 1, true, verified, error), "one second before expiry remains admissible");
        check(!w::verify(envelope, config, config_sha, p.issued_at - 6, true, verified, error), "future proof beyond clock bound refused");
        check(w::verify(envelope, config, config_sha, p.issued_at - 5, true, verified, error), "documented five-second clock bound");
        check(w::verify(envelope, config, config_sha, p.expires_at + 100000, false, verified, error), "persisted hold does not silently expire into permission to restart");

        const auto bad_payload = [&](const std::string& value, const std::string& name) {
            w::Proof out; std::string reason;
            check(!w::verify(sign(value, key.get()), config, config_sha, p.issued_at, true, out, reason) && !reason.empty(), name);
        };
        const auto bad_proof = [&](w::Proof value, const std::string& name) { bad_payload(value.to_xml(), name); };
        bad_payload(changed(p.payload, "ONE_DRS_FENCED_RECOVERY_V1", "UNRELATED_PRODUCT_V1"), "cross-purpose signature refused");
        bad_payload("<!DOCTYPE ONE_DRS_FENCE_PAYLOAD [<!ENTITY x 'owned'>]>" + p.payload, "signed internal DTD refused before parse");
        bad_payload("<!DOCTYPE ONE_DRS_FENCE_PAYLOAD SYSTEM 'file:///etc/passwd'>" + p.payload, "signed external DTD refused before parse");
        bad_payload(changed(p.payload, "owned-qualification", "owned&#45;qualification"), "numeric entity ambiguity refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", "<KIND>CLAIM</KIND><KIND>CLAIM</KIND>"), "duplicate signed field refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", "<KIND>CLAIM</KIND><EXTRA>1</EXTRA>"), "unknown signed field refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", ""), "missing signed field refused");
        bad_payload(changed(p.payload, "<SEQUENCE>17</SEQUENCE>", "<SEQUENCE>017</SEQUENCE>"), "leading-zero authority sequence refused");
        bad_payload(changed(p.payload, "<SEQUENCE>17</SEQUENCE>", "<SEQUENCE>18446744073709551616</SEQUENCE>"), "uint64 authority sequence overflow refused");
        bad_payload(changed(p.payload, "<ID>12</ID>", "<ID>2147483648</ID>"), "native int VM ID overflow refused");
        bad_payload(changed(p.payload, "<ID>12</ID>", "<ID>-12</ID>"), "negative native VM identity refused");
        bad_payload(changed(p.payload, "<ISSUED_AT>1700000000</ISSUED_AT>", "<ISSUED_AT>9223372036854775808</ISSUED_AT>"), "int64 time overflow refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", "<KIND value='CLAIM'>CLAIM</KIND>"), "signed attribute ambiguity refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", "<KIND><![CDATA[CLAIM]]></KIND>"), "CDATA grammar refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", "<KIND>CLAIM</KIND><!-- comment -->"), "signed comment refused");
        bad_payload("<?xml version='1.0'?>" + p.payload, "XML declaration encoding ambiguity refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", "<KIND>CL\nAIM</KIND>"), "control character in signed content refused");
        bad_payload(changed(p.payload, "<ONE_DRS_FENCE_PAYLOAD>", "<ONE_DRS_FENCE_PAYLOAD xmlns='urn:foreign'>"), "namespace ambiguity refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND>", "<KIND><X>CLAIM</X></KIND>"), "nested scalar injection refused");
        bad_payload(changed(p.payload, "<KIND>CLAIM</KIND><REALM>owned-qualification</REALM>", "<REALM>owned-qualification</REALM><KIND>CLAIM</KIND>"), "reordered signed fields refused");
        bad_payload(changed(p.payload, "<SOURCE_POWER_STATE>OFF</SOURCE_POWER_STATE>", "<SOURCE_POWER_STATE>UNKNOWN</SOURCE_POWER_STATE>"), "uncertain source power cannot grant recovery");
        bad_payload(std::string(w::MAX_ENVELOPE + 1, 'x'), "overlong signed input refused");
        auto q = p; q.sequence = 0; bad_proof(q, "zero authority sequence refused");
        q = p; q.realm = "other"; bad_proof(q, "other realm refused");
        q = p; q.authority_epoch = std::string(64, '0'); bad_proof(q, "old signing authority epoch refused");
        q = p; q.candidate_sha256 = std::string(64, '0'); bad_proof(q, "wrong native candidate refused");
        q = p; q.host.incarnation = std::string(64, '0'); bad_proof(q, "reused native ID with different incarnation refused");
        q = p; q.host.uuid = p.source_boot_id; bad_proof(q, "foreign physical UUID refused");
        q = p; q.host.name = "elsewhere.test"; bad_proof(q, "renamed source outside pinned mapping refused");
        q = p; q.host.cluster_id = 4; bad_proof(q, "other native cluster refused");
        q = p; q.error_epoch.clear(); bad_proof(q, "missing native ERROR event refused");
        q = p; q.policy_sha256 = ""; bad_proof(q, "unbound native policy refused");
        q = p; q.expires_at = p.issued_at + 46; bad_proof(q, "excessive freshness lease refused");
        q = p; q.expires_at = p.issued_at; bad_proof(q, "zero-duration freshness lease refused");
        q = p; q.affected[0].host_id = 1; bad_proof(q, "VM history on another source refused");
        q = p; q.affected[0].cluster_id = 4; bad_proof(q, "VM history in another cluster refused");
        q = p; q.affected[0].history_stime = 0; bad_proof(q, "pre-driver unstarted VM history refused");
        q = p; q.affected[0].vm_stime = 0; bad_proof(q, "missing VM creation identity refused");
        q = p; q.affected[0].deploy_id.clear(); bad_proof(q, "missing native deployment identity refused");
        q = p; q.affected[1].id = q.affected[0].id; bad_proof(q, "duplicate affected VM refused");
        q = p; std::reverse(q.affected.begin(), q.affected.end()); bad_proof(q, "unordered affected VM inventory refused");
        q = p; q.claim_sha256 = std::string(64, '0'); bad_proof(q, "CLAIM cannot masquerade as a revocation");
        q = p; q.affected.clear();
        for (std::size_t i = 0; i <= w::MAX_VMS; ++i) { auto v = vm; v.id = static_cast<int>(i); q.affected.push_back(v); }
        bad_proof(q, "oversized affected inventory refused");

        w::Record record;
        check(w::append_record(record, p, nullptr, nullptr, error), "first native claim admission");
        w::Record loaded; w::Proof old_claim, old_revoke;
        check(w::parse_record(record.to_xml(), config, config_sha, loaded, old_claim, old_revoke, error), "durable restart re-verifies signature and exact claim");
        check(!w::append_record(loaded, p, &old_claim, nullptr, error), "lost registration reply cannot replay authority sequence");
        q = p; q.sequence = 18; q.event_id = std::string(64, '1'); q.envelope = sign(q.to_xml(), key.get());
        check(!w::append_record(loaded, q, &old_claim, nullptr, error), "new event cannot replace an active unresolved source hold");
        auto revoke = p; revoke.kind = "REVOKE"; revoke.sequence = 19; revoke.claim_sha256 = w::sha256(p.payload);
        revoke.issued_at += 10; revoke.expires_at += 10;
        check(w::verify(sign(revoke.to_xml(), key.get()), config, config_sha, revoke.issued_at, true, revoke, error), "real signed revocation verifies exact claim binding");
        q = revoke; q.source_boot_id = host.uuid;
        check(!w::append_record(loaded, q, &old_claim, nullptr, error), "revocation for wrong source boot refused");
        q = revoke; q.error_epoch = std::string(64, '0');
        check(!w::append_record(loaded, q, &old_claim, nullptr, error), "revocation for different native ERROR epoch refused");
        q = revoke; q.claim_sha256 = std::string(64, '0');
        check(!w::append_record(loaded, q, &old_claim, nullptr, error), "revocation for different claim hash refused");
        q = revoke; q.affected[0].sequence++;
        check(!w::append_record(loaded, q, &old_claim, nullptr, error), "revocation cannot change affected source histories");
        check(w::append_record(loaded, revoke, &old_claim, nullptr, error), "exact higher-sequence revocation admitted");
        const auto durable = loaded.to_xml();
        check(w::parse_record(durable, config, config_sha, loaded, old_claim, old_revoke, error) && !old_revoke.envelope.empty(), "durable revocation survives restart");
        check(!w::append_record(loaded, revoke, &old_claim, &old_revoke, error), "lost revocation reply cannot replay after restart");
        q = p; q.sequence = 20; q.envelope = sign(q.to_xml(), key.get());
        check(!w::append_record(loaded, q, &old_claim, &old_revoke, error), "old event cannot be refreshed with a new sequence");
        q.event_id = std::string(64, '2'); q.envelope = sign(q.to_xml(), key.get());
        check(w::append_record(loaded, q, &old_claim, &old_revoke, error), "new acknowledged failure may use a new event after revocation");
        check(loaded.used_events.size() == 2, "earlier event tombstone retained");
        check(!w::parse_record(changed(durable, "<HOST_ID>0</HOST_ID>", "<HOST_ID>1</HOST_ID>"), config, config_sha, loaded, old_claim, old_revoke, error), "corrupted durable host identity refused");
        check(!w::parse_record(durable.substr(0, durable.size() - 1), config, config_sha, loaded, old_claim, old_revoke, error), "torn durable record refused");
        check(!w::parse_record(changed(durable, "<USED_EVENTS>", "<USED_EVENTS><ID>" + p.event_id + "</ID>"), config, config_sha, loaded, old_claim, old_revoke, error), "duplicate durable tombstone refused");

        // Source-wire fixtures only: the native adapter must separately prove
        // the server-owned no-driver lineage and every recovered-member removal.
        const auto seal = [&](w::Proof value) {
            w::Proof result;
            if (!w::verify(sign(value.to_xml(), key.get()), config, config_sha,
                           value.issued_at, true, result, error))
                throw std::runtime_error("refresh fixture signing failed: " + error);
            return result;
        };
        w::Record chain;
        check(w::append_record(chain, p, nullptr, nullptr, error), "refresh fixture starts with a durable original hold");
        auto refresh = p;
        refresh.kind = "REFRESH"; refresh.sequence++;
        refresh.claim_sha256 = w::sha256(p.payload);
        refresh.issued_at += 10; refresh.expires_at += 10;
        refresh.affected[0].sequence += 2; refresh.affected[0].history_stime += 10;
        refresh = seal(refresh);
        check(w::refresh_transition(p, refresh, error), "signed refresh wire binds one canceled-pair cursor advance");
        const auto refuse_refresh = [&](w::Proof bad, const std::string& name) {
            check(!w::refresh_transition(p, bad, error), name);
        };
        q = refresh; q.claim_sha256 = std::string(64, '0');
        refuse_refresh(q, "refresh with another active payload CAS refuses");
        q = refresh; q.sequence = p.sequence;
        refuse_refresh(q, "refresh cannot reuse authority sequence");
        q = refresh; q.event_id = std::string(64, '0');
        refuse_refresh(q, "refresh cannot mint a new physical event");
        q = refresh; q.source_boot_id = host.uuid;
        refuse_refresh(q, "refresh cannot change witnessed boot identity");
        q = refresh; q.host.incarnation = std::string(64, '0');
        refuse_refresh(q, "refresh cannot change native host incarnation");
        q = refresh; q.error_epoch = std::string(64, '0');
        refuse_refresh(q, "refresh cannot cross native ERROR epochs");
        q = refresh; q.policy_sha256 = std::string(64, '0');
        refuse_refresh(q, "refresh cannot change configured recovery policy");
        q = refresh; q.affected[0].vm_stime++;
        refuse_refresh(q, "refresh cannot reuse a VM ID with another creation time");
        q = refresh; q.affected[0].deploy_id = "another-deployment";
        refuse_refresh(q, "refresh cannot change deployment identity");
        q = refresh; q.affected[0].datastore_id++;
        refuse_refresh(q, "refresh cannot change source datastore");
        q = refresh; q.affected[0].id = 13;
        refuse_refresh(q, "refresh cannot add an affected VM");
        q = refresh; q.affected[0].sequence--;
        refuse_refresh(q, "refresh cannot accept a single unclosed admission cursor");
        q = refresh; q.affected[0].sequence += 2;
        refuse_refresh(q, "refresh cannot skip multiple unacknowledged cancellation pairs");
        q = refresh; q.affected[0].history_stime = p.affected[0].history_stime - 1;
        refuse_refresh(q, "refresh cannot regress source history time");
        q = refresh; q.affected = p.affected;
        refuse_refresh(q, "unchanged active hold is not renewable");
        q = refresh; q.affected.clear();
        refuse_refresh(q, "empty source uses recovery revocation rather than refresh");
        check(!w::verify(refresh.envelope, config, config_sha, refresh.expires_at, true, verified, error),
              "stale refresh refuses before any native publication");
        check(!w::verify(sign(refresh.payload, wrong_key.get()), config, config_sha, refresh.issued_at, true, verified, error),
              "refresh requires the configured witness signature");
        check(w::append_record(chain, refresh, &p, nullptr, error), "explicit higher-sequence refresh appends to the active hold");
        check(chain.claim == p.envelope && chain.refreshes.size() == 1 && chain.used_events.size() == 1,
              "refresh retains the original inventory and event tombstone");
        const auto refreshed_record = chain.to_xml();
        check(w::parse_record(refreshed_record, config, config_sha, loaded, old_claim, old_revoke, error) &&
              old_claim.payload == refresh.payload && old_revoke.envelope.empty(),
              "restart re-verifies the entire chain and returns the exact active refresh");
        check(!w::append_record(chain, refresh, &old_claim, nullptr, error) && chain.to_xml() == refreshed_record,
              "lost refresh response never replays or alters durable authority");
        q = refresh; q.sequence++; q.claim_sha256 = w::sha256(p.payload);
        q.affected[0].sequence += 2; q.affected[0].history_stime++;
        q = seal(q);
        check(!w::append_record(chain, q, &old_claim, nullptr, error), "stale active-payload refresh cannot overwrite a newer one");
        check(!w::parse_record(changed(refreshed_record, "<REFRESHES>", "<REFRESHES><PROOF>" + w::base64(refresh.envelope) + "</PROOF>"),
                              config, config_sha, loaded, old_claim, old_revoke, error),
              "duplicate persisted refresh link refuses restart");
        q = refresh; q.sequence++; q.claim_sha256 = w::sha256(refresh.payload);
        q.affected[0].sequence += 2; q.affected[0].history_stime++;
        q.affected.pop_back(); q = seal(q);
        check(w::append_record(chain, q, &refresh, nullptr, error) && chain.claim == p.envelope && chain.refreshes.size() == 2,
              "wire removal retains prior inventory for mandatory native recovered-member reconciliation");
        check(w::parse_record(chain.to_xml(), config, config_sha, loaded, old_claim, old_revoke, error) && old_claim.affected.size() == 1,
              "refreshed subset retains complete signed chain through restart");
        auto active = q;
        while (chain.refreshes.size() < w::MAX_REFRESHES)
        {
            q = active; q.sequence++; q.claim_sha256 = w::sha256(active.payload);
            q.affected[0].sequence += 2; q.affected[0].history_stime++;
            q = seal(q);
            if (!w::append_record(chain, q, &active, nullptr, error))
                throw std::runtime_error("bounded chain fixture failed: " + error);
            active = q;
        }
        check(w::parse_record(chain.to_xml(), config, config_sha, loaded, old_claim, old_revoke, error) &&
              loaded.refreshes.size() == w::MAX_REFRESHES && old_claim.payload == active.payload,
              "maximum 32-link refresh chain is durably bounded and verified");
        q = active; q.sequence++; q.claim_sha256 = w::sha256(active.payload);
        q.affected[0].sequence += 2; q.affected[0].history_stime++;
        q = seal(q);
        const auto bounded = chain.to_xml();
        check(!w::append_record(chain, q, &active, nullptr, error) && chain.to_xml() == bounded,
              "33rd refresh refuses without changing the active hold");
        revoke = active; revoke.kind = "REVOKE"; revoke.sequence++;
        revoke.claim_sha256 = w::sha256(active.payload); revoke = seal(revoke);
        check(w::append_record(chain, revoke, &active, nullptr, error) &&
              w::parse_record(chain.to_xml(), config, config_sha, loaded, old_claim, old_revoke, error),
              "exact final revocation retains all refreshed inventories");
        q.sequence = revoke.sequence + 1; q = seal(q);
        check(!w::append_record(chain, q, &active, &revoke, error), "revoked physical hold cannot be refreshed");
        q = p; q.sequence = revoke.sequence + 1; q.event_id = std::string(64, '4'); q = seal(q);
        check(w::append_record(chain, q, &active, &revoke, error) && chain.refreshes.empty() && chain.used_events.size() == 2,
              "a new acknowledged event starts a new chain while retaining prior event tombstones");
        std::string decoded;
        check(w::unbase64(w::base64(p.payload), decoded) && decoded == p.payload, "canonical base64 roundtrip");
        check(!w::unbase64("Zh==", decoded), "nonzero base64 padding bits refused");
        check(!w::unbase64("Zg==\n", decoded), "base64 whitespace refused");
        const auto random = w::random_identity();
        check(w::hex64(random) && random != w::random_identity(), "unpredictable native incarnation generation");
        std::cout << "RESULT PASS " << checks << " checks\n";
        return 0;
    }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
