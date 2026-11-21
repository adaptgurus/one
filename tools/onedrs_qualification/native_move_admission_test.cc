#include "OneDRSMove.h"
#include "OneDRSMoveAdmission.h"
#include "NebulaUtil.h"
#include <chrono>
#include <future>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>

using namespace one_drs_move;

namespace
{
void require(bool value, const char* message)
{
    if (!value) throw std::runtime_error(message);
}

// The same valid native record fixture used by native_move_journal_test.cc.
// All parsing, nonce/refusal arbitration and serialization below use the
// unchanged production Journal, with only its persistent storage in memory.
Record sample()
{
    Record r; auto& s = r.snapshot; auto& q = r.request;
    s.vm_id=42;s.uid=2;s.gid=100;s.source=0;s.target=1;s.cluster=100;s.datastore=0;s.sequence=3;
    s.state=3;s.lcm=3;s.expires_at=1800000300;s.realm="f3b67d7a-0afc-4b25-926d-8163a4bd5b60";
    s.resource="ls-onedrs-rc-app-01";s.tenant="1234567890abcdef";s.grant=std::string(64,'a');
    s.vm_sha=std::string(64,'b');s.sha=std::string(64,'c');
    q.target=s.target;q.resource=s.resource;q.tenant=s.tenant;q.operation="16388a4f-d61b-4dd4-aef2-1635b6a49f6d";
    q.nonce=std::string(64,'d');q.actor="3";q.reason="Deterministic cache to native journal ownership regression";
    r.caller_uid=2;r.caller_gid=100;r.term=246;r.generation=std::string(64,'e');r.instance=std::string(64,'f');
    r.compatibility_proof_sha=std::string(64,'1');r.request_sha=one_util::sha256_digest(q.to_xml());
    return r;
}

Refusal refused(const Record& r)
{
    Refusal p;p.vm_id=r.snapshot.vm_id;p.request=r.request;p.snapshot_sha=r.snapshot.sha;
    p.request_sha=r.request_sha;p.caller_uid=r.caller_uid;p.caller_gid=r.caller_gid;p.realm=r.snapshot.realm;
    p.code="CACHE_UNAVAILABLE";p.refused_at=1800000301;p.proof=p.proof_sha();return p;
}

void ready(std::shared_future<void>& signal)
{
    require(signal.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
            "controlled interleaving timed out");
    signal.get();
}
}

int main(int argc, char** argv)
{
    try
    {
        require(argc == 2 && (std::string(argv[1]) == "--baseline" ||
                             std::string(argv[1]) == "--candidate"),
                "select exactly --baseline or --candidate");
        const bool guarded = std::string(argv[1]) == "--candidate";
        const Record original = sample();
        const Refusal refusal = refused(original);
        std::string body;
        int writes = 0;
        // The barriers order actual Journal operations; this is a deterministic
        // reproduction of the observed interleaving, not a timing lottery.
        JournalBackend backend{
            [&](std::string& out) { out = body; return true; },
            [&](const std::string& value) { body = value; ++writes; return true; },
            [](const std::string&, std::string& out) { out.clear(); return true; },
            [](const std::string&, const std::string&) { return false; }};
        bool cache_present = true;
        std::mutex cache_mutex;
        std::promise<void> cache_consumed, contender_finished;
        auto consumed = cache_consumed.get_future().share();
        auto finished = contender_finished.get_future().share();
        bool blocked = false;
        std::string owner_error, contender_error;

        auto owner = std::async(std::launch::async, [&]
        {
            std::unique_ptr<CheckedAdmission> scope;
            if (guarded)
            {
                scope = std::make_unique<CheckedAdmission>(original.snapshot.vm_id);
                require(scope->acquired(), "first caller failed to acquire ownership");
            }
            {
                std::lock_guard<std::mutex> lock(cache_mutex);
                require(cache_present, "original preflight missing before controlled consumption");
                cache_present = false;
            }
            cache_consumed.set_value();
            // Pause exactly after OneDRSMove.cc consumes/erases its cache entry,
            // before fresh collect()/start_explicit_move()/journal.prepare().
            ready(finished);
            Journal journal(original.snapshot.vm_id, backend);
            return journal.prepare(original, owner_error);
        });

        auto contender = std::async(std::launch::async, [&]
        {
            try
            {
                ready(consumed);
                std::unique_ptr<CheckedAdmission> scope;
                if (guarded)
                {
                    scope = std::make_unique<CheckedAdmission>(original.snapshot.vm_id);
                    if (!scope->acquired())
                    {
                        blocked = true;
                        contender_finished.set_value();
                        return false;
                    }
                }
                {
                    std::lock_guard<std::mutex> lock(cache_mutex);
                    require(!cache_present, "contender did not observe the original cache-miss window");
                }
                Journal journal(original.snapshot.vm_id, backend);
                const bool persisted = journal.refuse(refusal, contender_error);
                contender_finished.set_value();
                return persisted;
            }
            catch (...)
            {
                contender_finished.set_exception(std::current_exception());
                throw;
            }
        });

        const bool admitted = owner.get();
        const bool refusal_persisted = contender.get();
        Journal final(original.snapshot.vm_id, backend);
        const auto record = final.find(original.request.nonce);
        const auto rejection = final.refusal(original.request.nonce);
        std::cout << "mode=" << (guarded ? "candidate" : "baseline")
                  << " admissions=" << admitted << " refusal_writes=" << refusal_persisted
                  << " busy_contenders=" << blocked << " journal_writes=" << writes
                  << " original_record=" << (record != nullptr)
                  << " original_refusal=" << (rejection != nullptr) << '\n';
        std::cout << "owner_error=" << owner_error << '\n'
                  << "contender_error=" << contender_error << '\n';
        require(final.ready() && admitted && !refusal_persisted && blocked && writes == 1 &&
                record && !rejection && record->request.nonce == original.request.nonce &&
                record->phase == "PREPARED", "exactly one original native journal admission required");
        std::cout << "PASS_SOURCE_ONLY: original native journal claim survives concurrent cache miss\n";
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
