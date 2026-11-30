#include "OneDRSFencedRecovery.h"
#include "OneDRSFenceProof.h"
#include "OneDRSSharedSecurity.h"
#include "OneDRSProduction.h"
#include "OneDRSAdmission.h"
#include "ClusterPool.h"
#include "HostPool.h"
#include "Nebula.h"
#include "VirtualMachinePool.h"
#include "VirtualMachineManager.h"
#include "VirtualMachineManagerDriver.h"
#include "SchedulerManager.h"
#include "PlanManager.h"
#include "LifeCycleManager.h"
#include "DispatchManager.h"
#include "RaftManager.h"
#include <openssl/evp.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <set>

namespace one_drs_fenced_recovery
{
namespace
{
namespace wire = one_drs_fence_proof;
std::mutex authority_guard;
std::once_flag configuration_once;
wire::Configuration configuration;
std::string configuration_sha, configuration_error;
bool configuration_enabled = false;

struct FD
{
    int value = -1;
    explicit FD(int fd = -1): value(fd) {}
    ~FD() { if (value >= 0) close(value); }
};

// The public configuration is a root-custodied deployment input. Following a
// user-writable parent or symlink would turn the public key into caller data.
bool read_protected(const std::string& path, std::string& value)
{
    value.clear();
    if (path.empty() || path[0] != '/' || path.size() > 4096 || path.back() == '/') return false;
    FD directory(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (directory.value < 0) return false;
    std::size_t start = 1;
    while (start < path.size())
    {
        const auto end = path.find('/', start);
        const bool last = end == std::string::npos;
        const auto component = path.substr(start, last ? end : end - start);
        if (component.empty() || component == "." || component == "..") return false;
        FD next(openat(directory.value, component.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (last ? 0 : O_DIRECTORY)));
        struct stat st{};
        if (next.value < 0 || fstat(next.value, &st) != 0 || st.st_uid != 0 || (st.st_mode & 0022)) return false;
        if (last)
        {
            if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size <= 0 || st.st_size > static_cast<off_t>(wire::MAX_ENVELOPE)) return false;
            value.resize(static_cast<std::size_t>(st.st_size));
            std::size_t count = 0;
            while (count < value.size())
            {
                const auto n = read(next.value, &value[count], value.size() - count);
                if (n <= 0) return false;
                count += static_cast<std::size_t>(n);
            }
            char extra;
            struct stat after{};
            return read(next.value, &extra, 1) == 0 && fstat(next.value, &after) == 0 &&
                st.st_dev == after.st_dev && st.st_ino == after.st_ino && st.st_size == after.st_size &&
                st.st_mtim.tv_sec == after.st_mtim.tv_sec && st.st_mtim.tv_nsec == after.st_mtim.tv_nsec;
        }
        close(directory.value); directory.value = next.value; next.value = -1;
        start = end + 1;
    }
    return false;
}

std::string process_sha()
{
    FD fd(open("/proc/self/exe", O_RDONLY | O_CLOEXEC));
    struct stat st{};
    if (fd.value < 0 || fstat(fd.value, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > 512LL * 1024 * 1024) return "";
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx || EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) return "";
    char data[65536];
    std::int64_t count = 0;
    while (true)
    {
        const auto n = read(fd.value, data, sizeof(data));
        if (n < 0) return "";
        if (n == 0) break;
        count += n;
        if (count > st.st_size || EVP_DigestUpdate(ctx.get(), data, static_cast<std::size_t>(n)) != 1) return "";
    }
    unsigned char digest[32]; unsigned int size = 0;
    if (count != st.st_size || EVP_DigestFinal_ex(ctx.get(), digest, &size) != 1 || size != 32) return "";
    constexpr char h[] = "0123456789abcdef";
    std::string result;
    for (auto b : digest) { result += h[b >> 4]; result += h[b & 15]; }
    return result;
}

Result configured(std::string& error)
{
    std::call_once(configuration_once, [] {
        std::string path, pin, body;
        auto& nd = Nebula::instance();
        nd.get_configuration_attribute("ONE_DRS_FENCE_CONFIG", path);
        nd.get_configuration_attribute("ONE_DRS_FENCE_CONFIG_SHA256", pin);
        if (path.empty() && pin.empty()) return;
        configuration_enabled = true;
        if (!wire::hex64(pin) || !read_protected(path, body) || wire::sha256(body) != pin)
        { configuration_error = "Native fence configuration custody or exact SHA256 pin is invalid"; return; }
        if (!wire::parse_configuration(body, configuration, configuration_error)) return;
        if (process_sha() != configuration.candidate_sha256)
        { configuration_error = "Native fence candidate does not match the running executable"; return; }
        configuration_sha = pin;
    });
    if (!configuration_enabled) { error = "Native fenced recovery authority is not configured"; return ABSENT; }
    if (configuration_sha.empty()) { error = configuration_error; return INVALID; }
    error.clear(); return KNOWN;
}
std::string key(int hid)
{ return "ONE_DRS_FENCED_RECOVERY_V1_" + configuration_sha + '_' + std::to_string(hid); }

struct Current
{
    bool present = false;
    wire::Record record;
    wire::Proof claim, revocation;
};
bool load(int hid, Current& value, std::string& error)
{
    std::string body;
    if (Nebula::instance().select_sys_attribute(key(hid), body) != 0)
    { error = "Native fence authority could not be read"; return false; }
    if (body.empty()) return true;
    value.present = true;
    return wire::parse_record(body, configuration, configuration_sha, value.record, value.claim, value.revocation, error) &&
        (value.record.host_id == hid || (error = "Native fence record host identity mismatch", false));
}
std::string receipt(const Current& value, int hid, bool material_ready)
{
    const auto& p = value.revocation.envelope.empty() ? value.claim : value.revocation;
    const std::string state = !value.present ? "ABSENT" : value.revocation.envelope.empty() ? "ACTIVE" : "REVOKED";
    return "<ONE_DRS_FENCE_STATUS><VERSION>1</VERSION><HOST_ID>" + std::to_string(hid) + "</HOST_ID><STATE>" + state +
        "</STATE><CONFIGURATION_SHA256>" + configuration_sha + "</CONFIGURATION_SHA256><SEQUENCE>" +
        std::to_string(value.present ? p.sequence : 0) + "</SEQUENCE><EVENT_ID>" + p.event_id + "</EVENT_ID><CLAIM_SHA256>" +
        (value.present ? wire::sha256(value.claim.payload) : "") + "</CLAIM_SHA256><PROOF_SHA256>" +
        (value.present ? wire::sha256(p.payload) : "") + "</PROOF_SHA256><MATERIAL_READY>" +
        (material_ready ? "1" : "0") + "</MATERIAL_READY></ONE_DRS_FENCE_STATUS>";
}

bool host_matches(const wire::Proof& p, bool registering, std::string& error)
{
    auto& nd = Nebula::instance();
    auto h = nd.get_hpool()->get_ro(p.host.id);
    if (!h || h->get_name() != p.host.name || h->get_cluster_id() != p.host.cluster_id ||
        h->get_fence_incarnation() != p.host.incarnation ||
        (registering && (h->get_fence_error_epoch() != p.error_epoch || h->get_state() != Host::ERROR)))
    { error = "Native source host identity or acknowledged ERROR event no longer matches the fence claim"; return false; }
    if (registering)
    {
        auto cluster = nd.get_clpool()->get_ro(p.host.cluster_id);
        if (!cluster || cluster->template_sha256() != p.policy_sha256)
        { error = "Native recovery policy changed from the signed fence claim"; return false; }
        bool production = false;
        if (!one_drs_production::policy(*cluster, production, error)) return false;
        if (production && (!p.survivor_scope || p.survivors.empty() ||
                           !wire::hex64(p.physical_evidence_sha256)))
        { error = "Production recovery requires the V3 compute, storage and survivor-scope evidence producer"; return false; }
    }
    return true;
}

bool snapshot_vm(const VirtualMachine& vm, wire::VMHistory& h, std::string& error)
{
    if (!vm.hasHistory() || !vm.is_history_open() || vm.is_previous_history_open() ||
        vm.driver_request_pending() || vm.cleanup_pending() || vm.capacity_admission_pending() ||
        vm.get_state() != VirtualMachine::ACTIVE || vm.get_lcm_state() != VirtualMachine::UNKNOWN ||
        vm.get_history_stime() <= 0)
    { error = "Fenced source requires a settled native UNKNOWN VM with an acknowledged open history"; return false; }
    h.id = vm.get_oid(); h.vm_stime = vm.get_stime(); h.sequence = vm.history_sequence();
    h.host_id = vm.get_hid(); h.cluster_id = vm.get_cid(); h.datastore_id = vm.get_ds_id();
    h.history_stime = vm.get_history_stime(); h.deploy_id = vm.get_deploy_id();
    if (h.id < 0 || h.vm_stime <= 0 || h.sequence < 0 || h.host_id < 0 || h.cluster_id < 0 ||
        h.datastore_id < 0 || h.deploy_id.empty())
    { error = "Native fenced VM identity is incomplete"; return false; }
    return true;
}

bool exact_affected(const wire::Proof& p, std::string& error)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto pool = Nebula::instance().get_vmpool();
    std::vector<int> ids;
    if (pool->search(ids, "state <> 6") != 0 || ids.size() > 65536)
    { error = "Native fence registration cannot inventory the complete active VM set"; return false; }
    std::vector<wire::VMHistory> actual;
    std::sort(ids.begin(), ids.end());
    for (int id : ids)
    {
        if (std::chrono::steady_clock::now() >= deadline)
        { error = "Complete native fence inventory exceeded its proof deadline"; return false; }
        auto vm = pool->get_ro(id);
        if (!vm) { error = "Native VM disappeared during complete fence inventory"; return false; }
        std::vector<wire::VMHistory> writers;
        const auto custody = one_drs_shared_security::fence_histories(*vm, writers, error);
        if (custody == one_drs_shared_security::INVALID) return false;
        if (custody == one_drs_shared_security::PRESENT)
        {
            bool covered = false;
            for (const auto& writer : writers)
                if (writer.host_id == p.host.id)
                { actual.push_back(writer); covered = true; }
            if (!covered && vm->hasHistory() && vm->get_hid() == p.host.id)
            { error = "Current shared-state placement lacks its original writer reservation"; return false; }
            if (actual.size() > wire::MAX_VMS)
            { error = "Native affected VM set exceeds the signed protocol bound"; return false; }
            continue;
        }
        // An open predecessor on this source is a live migration/cancellation
        // ambiguity, even when the provisional current history targets elsewhere.
        if (vm->hasPreviousHistory() && vm->is_previous_history_open() && vm->get_previous_hid() == p.host.id)
        { error = "A VM has an unresolved previous placement on the fenced source"; return false; }
        if (!vm->hasHistory() || vm->get_hid() != p.host.id) continue;
        if (vm->get_state() == VirtualMachine::DONE) continue;
        // This first qualified protocol supports a source occupied only by
        // settled UNKNOWN workloads. Offline/resuming/driver-pending residents
        // require separate reconciliation, not an inferred fence exemption.
        wire::VMHistory item;
        if (!snapshot_vm(*vm, item, error)) return false;
        actual.push_back(std::move(item));
        if (actual.size() > wire::MAX_VMS) { error = "Native affected VM set exceeds the signed protocol bound"; return false; }
    }
    if (actual != p.affected)
    { error = "Signed fence claim omits, adds, or changes a native affected VM/history"; return false; }
    return true;
}

bool recovered_vm(const wire::VMHistory& source, std::string& error)
{
    auto vm = Nebula::instance().get_vmpool()->get_ro(source.id);
    if (!vm || vm->get_stime() != source.vm_stime || vm->cleanup_pending())
    { error = "Native recovery cannot reconcile an absent, replaced, or cleanup-pending affected VM"; return false; }
    if (vm->get_state() == VirtualMachine::DONE) return true;
    const auto released = one_drs_shared_security::writer_released(*vm, source, error);
    if (released == one_drs_shared_security::PRESENT) return true;
    if (released == one_drs_shared_security::INVALID) return false;
    if (!security_supported(*vm, source.host_id, error)) return false;
    if (!vm->hasHistory() || !vm->is_history_open() || vm->is_previous_history_open() ||
        vm->driver_request_pending() || vm->capacity_admission_pending() ||
        vm->get_state() != VirtualMachine::ACTIVE || vm->get_lcm_state() != VirtualMachine::RUNNING ||
        vm->get_hid() == source.host_id || vm->history_sequence() <= source.sequence || vm->get_history_stime() <= 0)
    { error = "Native recovery requires a settled later healthy-target history or DONE"; return false; }
    auto host = Nebula::instance().get_hpool()->get_ro(vm->get_hid());
    if (!host || host->get_state() != Host::MONITORED)
    { error = "Native recovery target is not currently MONITORED"; return false; }
    return true;
}

bool refresh_lineage(const wire::Proof& previous, const wire::Proof& incoming, std::string& error)
{
    // The wire restriction preserves immutable identities and permits exactly
    // one +2 cancellation pair. Only canonical server-owned History can prove
    // that the target attempt never sent a guest driver request.
    if (!wire::refresh_transition(previous, incoming, error)) return false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto pool = Nebula::instance().get_vmpool();
    for (const auto& old : previous.affected)
    {
        if (std::chrono::steady_clock::now() >= deadline)
        { error = "Native refresh lineage exceeded its proof deadline"; return false; }
        const auto next = std::lower_bound(incoming.affected.begin(), incoming.affected.end(), old.id,
            [](const wire::VMHistory& v, int id) { return v.id < id; });
        if (next == incoming.affected.end() || next->id != old.id)
        {
            if (!recovered_vm(old, error)) return false;
            continue;
        }
        if (*next == old) continue;
        auto vm = pool->get_ro(old.id);
        wire::VMHistory current;
        if (!vm || !snapshot_vm(*vm, current, error) || !(current == *next) ||
            !vm->fenced_canceled_source(old.sequence, static_cast<time_t>(old.history_stime)))
        { error = "Native refresh requires the exact acknowledged no-driver UNKNOWN cancellation lineage"; return false; }
        if (!one_drs_shared_security::rebase_canceled_writer(*vm, old.sequence, old.history_stime, error)) return false;
    }
    return true;
}

bool recovered(const wire::Proof& claim, std::string& error)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    auto pool = Nebula::instance().get_vmpool();
    for (const auto& source : claim.affected)
    {
        if (std::chrono::steady_clock::now() >= deadline)
        { error = "Native revocation reconciliation exceeded its proof deadline"; return false; }
        if (!recovered_vm(source, error)) return false;
    }
    // Also refuse any new or provisional source occupant not in the old claim.
    std::vector<int> ids;
    if (pool->search(ids, "state <> 6") != 0 || ids.size() > 65536)
    { error = "Native revocation cannot prove the complete source is unoccupied"; return false; }
    for (int id : ids)
    {
        if (std::chrono::steady_clock::now() >= deadline)
        { error = "Native revocation inventory exceeded its proof deadline"; return false; }
        auto vm = pool->get_ro(id);
        if (!vm || (vm->hasHistory() && vm->get_hid() == claim.host.id) ||
            (vm->hasPreviousHistory() && vm->is_previous_history_open() && vm->get_previous_hid() == claim.host.id))
        { error = "Native revocation refuses a remaining or uncertain source placement"; return false; }
    }
    return true;
}

Result history_source(const wire::VMHistory& history, wire::Proof& proof, std::string& error)
{
    if (!configuration.hosts.count(history.host_id)) { error = "Source is outside the configured fence authority"; return ABSENT; }
    Current value;
    if (!load(history.host_id, value, error)) return INVALID;
    if (!value.present || !value.revocation.envelope.empty())
    { error = "No active native fence context for this source"; return ABSENT; }
    const auto now = static_cast<std::int64_t>(std::time(nullptr));
    if (now <= 0 || value.claim.issued_at > now + 5 || now >= value.claim.expires_at)
    { error = "Source hold remains active, but fresh physical evidence is required for new recovery admission"; return INVALID; }
    if (!host_matches(value.claim, true, error)) return INVALID;
    const auto item = std::lower_bound(value.claim.affected.begin(), value.claim.affected.end(), history.id,
        [](const wire::VMHistory& v, int id) { return v.id < id; });
    if (item == value.claim.affected.end() || !(*item == history))
    { error = "Native UNKNOWN history does not match its registered fence claim"; return INVALID; }
    proof = value.claim; error.clear(); return KNOWN;
}

Result source(const VirtualMachine& vm, wire::Proof& proof, std::string& error)
{
    wire::VMHistory history;
    if (!snapshot_vm(vm, history, error)) return INVALID;
    return history_source(history, proof, error);
}

int publish_context(int host_id, const std::string& envelope, const std::string& purpose, std::string& out, std::string& error)
{
    out.clear();
    if (configured(error) != KNOWN) return -1;
    const bool revoke = purpose == "REVOKE", refresh = purpose == "REFRESH";
    wire::Proof incoming;
    if (!wire::verify(envelope, configuration, configuration_sha, static_cast<std::int64_t>(std::time(nullptr)), true, incoming, error) ||
        incoming.host.id != host_id || incoming.kind != purpose)
    { if (error.empty()) error = "Native fence RPC purpose/host does not match the signed envelope"; return -1; }
    // No mutable native object locks are acquired while this mutex is held.
    // Peer readers may be under VMGroup; all native writes below are the normal
    // SystemDB path, fenced by the material guard through LogDB.
    std::lock_guard<std::mutex> lock(authority_guard);
    // Validation and publication share the existing native material guard.
    // get_ro performs DB reads without object locks; no VM/host get() is used.
    one_drs_admission::MutationScope mutation;
    if (!mutation.ready())
    { error = "Native material authority is unresolved; fence context cannot be admitted"; return -1; }
    Current value;
    if (!load(host_id, value, error) || !host_matches(incoming, !revoke, error)) return -1;
    if (revoke)
    {
        if (!value.present || !recovered(value.claim, error))
        { if (error.empty()) error = "No registered claim to revoke"; return -1; }
    }
    else
    {
        if (incoming.survivor_scope)
        {
            // Registration is the native CAS boundary for the signed scope.
            // Read only, under the existing material guard. Later matching
            // may narrow the set, but must never grant an unlisted target.
            auto cluster = Nebula::instance().get_clpool()->get_ro(incoming.host.cluster_id);
            if (!cluster || cluster->get_host_ids().size() > 256)
            { error = "Native survivor inventory is unavailable or exceeds its bound"; return -1; }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            std::size_t ready = 0;
            for (int id : cluster->get_host_ids())
            {
                if (std::chrono::steady_clock::now() >= deadline)
                { error = "Native survivor inventory exceeded its proof deadline"; return -1; }
                auto h = Nebula::instance().get_hpool()->get_ro(id);
                if (!h || h->get_cluster_id() != incoming.host.cluster_id)
                { error = "Native survivor cluster membership changed"; return -1; }
                if (h->get_state() != Host::MONITORED ||
                    !one_drs_production::host_ready(*h, true)) continue;
                if (!target_permitted(incoming, *h))
                { error = "Native ready host is outside the signed survivor scope"; return -1; }
                ++ready;
            }
            if (ready != incoming.survivors.size())
            { error = "Signed survivor scope differs from the current native ready set"; return -1; }
        }
        if (!exact_affected(incoming, error)) return -1;
        if (refresh && (!value.present || !value.revocation.envelope.empty() ||
                        !refresh_lineage(value.claim, incoming, error)))
        { if (error.empty()) error = "Refresh requires an active native hold with proven cancellation lineage"; return -1; }
    }
    const auto previous = value.present ? value.record.to_xml() : std::string();
    if (!wire::append_record(value.record, incoming, value.present ? &value.claim : nullptr,
                             value.revocation.envelope.empty() ? nullptr : &value.revocation, error)) return -1;
    if (static_cast<std::int64_t>(std::time(nullptr)) >= incoming.expires_at)
    { error = "Fence proof expired during native inventory; retain the source power hold"; return -1; }
    // An uncertain acknowledgement is never retried. The caller reconciles the
    // exact event/sequence with the read-only native info method.
    const auto body = value.record.to_xml();
    if (!one_drs_admission::persist_fence_context(host_id, configuration_sha, previous, body,
                                                    incoming.expires_at, error))
    { error = "Native fence persistence is unacknowledged; use read-only info and retain the source power hold: " + error; return -1; }
    std::string opening, closing;
    const bool coherent = one_drs_admission::read_only_snapshot_token(opening);
    Current after;
    if (!load(host_id, after, error) || !after.present || after.record.to_xml() != body)
    { error = "Native fence readback is uncertain; retain the source power hold and do not replay"; return -1; }
    if (mutation.finish(0) != 0)
    { error = "Native fence material publication is uncertain; retain the source power hold and do not replay"; return -1; }
    // Do not label a fence receipt ready after its material epoch changed.
    // The already validated post-write record is durable; later placement
    // still revalidates all original signed evidence.
    const bool ready = coherent && one_drs_admission::read_only_snapshot_token(closing) &&
        opening == closing;
    out = receipt(after, host_id, ready); error.clear(); return 0;
}

enum class QueueResult { SKIPPED, ALREADY_QUEUED, QUEUED, HELD };

QueueResult queue_member(const wire::Proof& incoming, const wire::VMHistory& history,
                         bool repair, std::string& error)
{
    auto pool = Nebula::instance().get_vmpool();
    // Maintenance first takes a read-only snapshot. Avoid acquiring the VM
    // lock for already queued, moved, replaced or nonselected occupants.
    const auto matches = [&](const VirtualMachine& vm)
    {
        if (!vm.hasHistory() || vm.get_hid() != history.host_id) return false;
        std::vector<wire::VMHistory> writers;
        const auto custody = one_drs_shared_security::fence_histories(vm, writers, error);
        if (custody == one_drs_shared_security::INVALID) return false;
        if (custody == one_drs_shared_security::PRESENT)
            return std::find(writers.begin(), writers.end(), history) != writers.end() &&
                vm.history_sequence() == history.sequence && vm.get_history_stime() == history.history_stime;
        wire::VMHistory actual;
        return snapshot_vm(vm, actual, error) && actual == history;
    };
    const auto retained = [&](const VirtualMachine& vm)
    {
        std::vector<wire::VMHistory> writers;
        return vm.hasHistory() && vm.get_hid() != history.host_id &&
            one_drs_shared_security::fence_histories(vm, writers, error) == one_drs_shared_security::PRESENT &&
            std::find(writers.begin(), writers.end(), history) != writers.end();
    };
    const auto cancelable = [&](const VirtualMachine& vm)
    {
        auto target = Nebula::instance().get_hpool()->get_ro(vm.get_hid());
        return target && target->get_state() == Host::ERROR &&
            one_drs_shared_security::cancelable_handoff(vm, error) == one_drs_shared_security::PRESENT;
    };
    const auto eligible = [](const VirtualMachine& vm)
    {
        // Completing an existing explicit power-off does not select a guest
        // for restart. Nonproduction guests still cannot enter RESCHED here.
        return vm.get_state() == VirtualMachine::POWEROFF ||
            (vm.get_state() == VirtualMachine::ACTIVE &&
             (one_drs_production::selected(vm) || vm.get_lcm_state() == VirtualMachine::SHUTDOWN_POWEROFF));
    };
    if (repair)
    {
        auto observed = pool->get_ro(history.id);
        if (!observed || !eligible(*observed) ||
            observed->get_lock_state() != PoolObjectSQL::ST_NONE ||
            (!matches(*observed) && !(retained(*observed) &&
                (observed->get_state() == VirtualMachine::POWEROFF || cancelable(*observed)))))
            return QueueResult::SKIPPED;
        // Existing pending work can wake a new leader without rewriting it.
        if (observed->is_resched() && !observed->driver_request_pending() &&
            observed->get_lcm_state() == VirtualMachine::UNKNOWN &&
            security_supported(*observed, -1, error)) return QueueResult::ALREADY_QUEUED;
    }
    // Declared before all object/authority guards: notification runs only after
    // their destruction. A physically excluded attempt cannot become plan DONE.
    struct FailedPlan
    {
        bool active = false;
        int plan = -1, action = -1;
        std::string generation;
        ~FailedPlan()
        {
            if (active) Nebula::instance().get_planm()->action_failure(plan, action, generation);
        }
    } failed_plan;
    struct ClosedPoweroff
    {
        int vid = -1;
        std::string identity;
        ~ClosedPoweroff()
        {
            if (!identity.empty()) Nebula::instance().get_dm()->trigger_fenced_poweroff(vid, identity);
        }
    } closed_poweroff;
    // Lock order: VM, fence authority, native material guard. No mutable
    // peer object locks or driver calls are made under the last two guards.
    auto vm = pool->get(history.id);
    if (!vm)
    { error = "Affected VM is unavailable before recovery queueing"; return repair ? QueueResult::SKIPPED : QueueResult::HELD; }
    if (!eligible(*vm) || vm->get_lock_state() != PoolObjectSQL::ST_NONE)
        return QueueResult::SKIPPED;
    const bool closed = vm->get_state() == VirtualMachine::POWEROFF;
    if (!matches(*vm))
    {
        if (retained(*vm))
        {
            // Before taking the low guards, enter the existing VM -> VMGroup
            // -> host capacity cancellation order. This exact shared transfer
            // sent no guest/transfer ticket and can only restore UNKNOWN source
            // accounting. A fresh +2 claim is still required before placement.
            if (!closed)
            {
                if (cancelable(*vm) && !Nebula::instance().get_lcm()->cancel_enforced_admission(vm, error))
                    return QueueResult::HELD;
                return QueueResult::SKIPPED;
            }
        }
        else
        {
            error = "Original affected history changed before recovery queueing";
            return repair ? QueueResult::SKIPPED : QueueResult::HELD;
        }
    }
    std::lock_guard<std::mutex> lock(authority_guard);
    one_drs_admission::MutationScope mutation;
    const bool stopping = vm->get_state() == VirtualMachine::ACTIVE &&
        vm->get_lcm_state() == VirtualMachine::SHUTDOWN_POWEROFF;
    std::string epoch;
    if (!mutation.ready() ||
        (stopping ? one_drs_admission::capture_terminal_poweroff(*vm, error)
                  : one_drs_admission::capture_start(epoch, error)) != one_drs_admission::OK)
    { if (error.empty()) error = "Native material authority cannot queue recovery; retain the source hold"; return QueueResult::HELD; }
    Current registered;
    if (!load(history.host_id, registered, error) || !registered.present ||
        !registered.revocation.envelope.empty() || registered.claim.payload != incoming.payload ||
        !host_matches(registered.claim, true, error) ||
        static_cast<std::int64_t>(std::time(nullptr)) >= registered.claim.expires_at)
    { error = "Original fresh fence/history changed before recovery queueing; retain the source hold"; return QueueResult::HELD; }
    const auto& current = registered.claim;
    if (closed)
    {
        if (one_drs_shared_security::reconcile_closed_writers(*vm, current, history, error) == one_drs_shared_security::INVALID ||
            mutation.finish(0) != 0) return QueueResult::HELD;
        return QueueResult::SKIPPED;
    }
    const bool unsettled = vm->driver_request_pending() || vm->get_lcm_state() != VirtualMachine::UNKNOWN;
    const auto normalized = one_drs_shared_security::reconcile_fenced_attempt(*vm, current, history, error);
    if (normalized == one_drs_shared_security::INVALID) return QueueResult::HELD;
    if (stopping)
    {
        // A power-off request is never a recovery-placement request, including
        // when no qualified shared-state profile exists.
        if (normalized != one_drs_shared_security::PRESENT ||
            vm->get_lcm_state() != VirtualMachine::SHUTDOWN_POWEROFF)
        {
            error = "No qualified original physical power-off closure; retain the source hold";
            return QueueResult::HELD;
        }
        std::string identity;
        if (one_drs_shared_security::fenced_poweroff_identity(*vm, identity, error) != one_drs_shared_security::PRESENT ||
            mutation.finish(0) != 0) return QueueResult::HELD;
        closed_poweroff.vid = vm->get_oid(); closed_poweroff.identity = std::move(identity);
        return QueueResult::SKIPPED;
    }
    if (normalized == one_drs_shared_security::PRESENT && unsettled && vm->plan_id() >= -1)
    {
        failed_plan.active = true; failed_plan.plan = vm->plan_id(); failed_plan.action = vm->action_id();
        failed_plan.generation = vm->plan_action_generation();
    }
    wire::VMHistory settled;
    if (!snapshot_vm(*vm, settled, error) || !(settled == history)) return QueueResult::HELD;
    // Unsupported firmware/TPM custody remains stranded. Physical exclusion
    // never grants an unqualified target or changes a production selector.
    if (!security_supported(*vm, -1, error))
    {
        if (mutation.finish(0) != 0) return QueueResult::HELD;
        return QueueResult::SKIPPED;
    }
    // The current signed policy hash and V3 evidence must still be present.
    auto cluster = Nebula::instance().get_clpool()->get_ro(current.host.cluster_id);
    bool production = false;
    if (!cluster || !one_drs_production::policy(*cluster, production, error) ||
        !production || !current.survivor_scope || current.survivors.empty() ||
        !wire::hex64(current.physical_evidence_sha256))
    { error = "Native production recovery policy or V3 survivor evidence is unavailable"; return QueueResult::HELD; }
    if (vm->is_resched())
    {
        if (mutation.finish(0) != 0) return QueueResult::HELD;
        return QueueResult::ALREADY_QUEUED;
    }
    // Recheck time after the read-only native queries; do not queue on a
    // proof that expired while waiting for the original VM/material locks.
    if (static_cast<std::int64_t>(std::time(nullptr)) >= current.expires_at)
    { error = "Fence expired before native queue publication"; return QueueResult::HELD; }
    vm->set_resched(true);
    if (pool->update(vm.get()) != 0)
    { error = "Native recovery queue persistence is uncertain; do not replay the fence claim"; return QueueResult::HELD; }
    if (mutation.finish(0) != 0)
    { error = "Native recovery queue publication is uncertain; retain the source hold"; return QueueResult::HELD; }
    return QueueResult::QUEUED;
}

bool queue_production_recovery(const wire::Proof& incoming, std::string& error)
{
    bool pending = false;
    for (const auto& history : incoming.affected)
    {
        const auto result = queue_member(incoming, history, false, error);
        if (result == QueueResult::HELD)
        {
            // Already published requests are independently durable, even if
            // a later member is held. Do not strand this acknowledged prefix.
            if (pending) Nebula::instance().get_sm()->trigger_place();
            return false;
        }
        pending = pending || result == QueueResult::QUEUED || result == QueueResult::ALREADY_QUEUED;
    }
    if (pending) Nebula::instance().get_sm()->trigger_place();
    return true;
}

int mutate(int host_id, const std::string& envelope, const std::string& purpose, std::string& out, std::string& error)
{
    const int rc = publish_context(host_id, envelope, purpose, out, error);
    if (rc != 0 || purpose == "REVOKE") return rc;
    // Publish the durable fence first, then enter the normal VM lock order.
    // A partial queue acknowledgement never undoes the physical hold.
    wire::Proof incoming;
    if (!wire::verify(envelope, configuration, configuration_sha,
                      static_cast<std::int64_t>(std::time(nullptr)), true, incoming, error))
    { out.clear(); return -1; }
    auto cluster = Nebula::instance().get_clpool()->get_ro(incoming.host.cluster_id);
    bool production = false;
    if (!cluster || !one_drs_production::policy(*cluster, production, error))
    { out.clear(); return -1; }
    cluster.reset();
    if (production && !queue_production_recovery(incoming, error))
    { out.clear(); return -1; }
    error.clear(); return 0;
}
}

bool reconcile_pending()
{
    // Called by the existing five-second leader scheduler timer, after
    // capture_start. Preserve a rotating cursor so a large failed host or
    // temporarily held member cannot monopolize every maintenance tick.
    static std::mutex scan_guard;
    static int next_host = -1;
    static int after_vm = -1;
    static unsigned int observed_term = 0;
    static std::map<int, std::string> notified;
    std::unique_lock<std::mutex> scan(scan_guard, std::try_to_lock);
    if (!scan.owns_lock()) return false;
    std::string error;
    if (configured(error) != KNOWN) return false;
    auto& nd = Nebula::instance();
    auto raft = nd.get_raftm();
    if (!raft || (!raft->is_leader() && !raft->is_solo())) return false;
    one_drs_shared_security::reconcile_unstarted_handoffs();
    const auto term = raft->get_term();
    if (term != observed_term)
    {
        observed_term = term;
        notified.clear();
        next_host = after_vm = -1;
    }
    std::vector<int> failed;
    if (nd.get_hpool()->search(failed, "state = " + std::to_string(Host::ERROR)) != 0)
        return false;
    failed.erase(std::remove_if(failed.begin(), failed.end(), [](int hid) {
        return !configuration.hosts.count(hid);
    }), failed.end());
    std::sort(failed.begin(), failed.end());
    failed.erase(std::unique(failed.begin(), failed.end()), failed.end());
    for (auto it = notified.begin(); it != notified.end(); )
        if (!std::binary_search(failed.begin(), failed.end(), it->first)) it = notified.erase(it);
        else ++it;
    if (failed.empty()) { next_host = after_vm = -1; return false; }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    constexpr std::size_t host_budget = 16, vm_budget = 128;
    std::size_t hosts = 0, members = 0;
    bool queued = false;
    auto first = std::lower_bound(failed.begin(), failed.end(), next_host);
    if (first == failed.end()) first = failed.begin();
    if (*first != next_host) after_vm = -1;
    std::size_t index = static_cast<std::size_t>(first - failed.begin());
    while (hosts < failed.size() && hosts < host_budget &&
           members < vm_budget && std::chrono::steady_clock::now() < deadline)
    {
        const int hid = failed[index];
        next_host = hid;
        ++hosts;
        wire::Proof claim;
        {
            std::lock_guard<std::mutex> lock(authority_guard);
            Current value;
            if (load(hid, value, error) && value.present && value.revocation.envelope.empty() &&
                value.claim.survivor_scope && !value.claim.survivors.empty() &&
                wire::hex64(value.claim.physical_evidence_sha256) &&
                static_cast<std::int64_t>(std::time(nullptr)) < value.claim.expires_at &&
                host_matches(value.claim, true, error))
                claim = std::move(value.claim);
        }
        if (claim.payload.empty()) notified.erase(hid);
        else
        {
            // The cursor is only a scan hint, never recovery authority.
            // Every actual write re-reads the claim and exact history under
            // the same native guards as immediate post-publication queueing.
            auto it = std::upper_bound(claim.affected.begin(), claim.affected.end(), after_vm,
                [](int id, const wire::VMHistory& item) { return id < item.id; });
            for (; it != claim.affected.end(); ++it)
            {
                if (members >= vm_budget || std::chrono::steady_clock::now() >= deadline)
                    return queued;
                after_vm = it->id;
                ++members;
                const auto result = queue_member(claim, *it, true, error);
                if (result == QueueResult::QUEUED || result == QueueResult::ALREADY_QUEUED)
                {
                    // A crash can also occur after the last durable queue
                    // write but before the scheduler wake-up. Wake once per
                    // current proof/leader term even for already queued work.
                    const auto digest = wire::sha256(claim.payload);
                    auto& last = notified[hid];
                    if (result == QueueResult::QUEUED || last != digest)
                    {
                        queued = true;
                        last = digest;
                    }
                }
                if (result == QueueResult::HELD) return queued;
            }
        }
        index = (index + 1) % failed.size();
        next_host = failed[index];
        after_vm = -1;
    }
    return queued;
}

bool security_supported(const VirtualMachine& vm, int target_hid, std::string& error)
{
    if (!vm.hasHistory())
    { error = "Fenced recovery security-state source is unavailable"; return false; }
    auto& nd = Nebula::instance();
    int source_sequence = -1; time_t source_stime = 0;
    const int source_hid = vm.fenced_admission_source(source_sequence, source_stime) ?
        vm.get_previous_hid() : vm.get_hid();
    // The API calls this before UNKNOWN admission and LCM calls it again
    // for the pending native history. Neither may bypass the production
    // selector or use an unadmitted destination outside the signed scope.
    // Source-only verification during refresh/revocation remains unchanged.
    if (vm.get_state() == VirtualMachine::ACTIVE && vm.get_lcm_state() == VirtualMachine::UNKNOWN &&
        target_hid >= 0 && target_hid != source_hid)
    {
        auto source = nd.get_hpool()->get_ro(source_hid);
        auto target = nd.get_hpool()->get_ro(target_hid);
        if (!source || !target)
        { error = "Native fenced recovery host identity is unavailable"; return false; }
        auto cluster = nd.get_clpool()->get_ro(source->get_cluster_id());
        bool production = false;
        if (!cluster || !one_drs_production::policy(*cluster, production, error))
        { if (error.empty()) error = "Native fenced recovery policy is unavailable"; return false; }
        if (production && (!one_drs_production::selected(vm) ||
            target->get_cluster_id() != source->get_cluster_id() ||
            target->get_state() != Host::MONITORED ||
            !one_drs_production::host_ready(*target, true)))
        { error = "Production fenced recovery requires a production VM and an explicitly ready target in the fenced cluster"; return false; }
    }
    for (const int hid : std::set<int>{source_hid, target_hid})
    {
        if (hid < 0) continue;
        auto host = nd.get_hpool()->get_ro(hid);
        if (!host) { error = "Fenced recovery security-state host is unavailable"; return false; }
        auto cluster = nd.get_clpool()->get_ro(host->get_cluster_id());
        auto driver = nd.get_vmm()->get(host->get_vmm_mad());
        if (!cluster || !driver)
        { error = "Fenced recovery security-state driver context is unavailable"; return false; }
        if (!driver->fenced_recovery_security_supported(&vm, host.get(), cluster.get(), error)) return false;
    }
    error.clear(); return true;
}

bool configuration_identity(std::string& sha256, std::string& error)
{
    sha256.clear();
    if (configured(error) != KNOWN) return false;
    sha256 = configuration_sha;
    return true;
}

bool physical_hold(int hid, const std::string& boot_id, int target_hid,
                   std::int64_t& expires_at, std::string& error)
{
    expires_at = 0;
    if (configured(error) != KNOWN) return false;
    Current current;
    if (!load(hid, current, error)) return false;
    const auto& p = current.claim;
    const auto now = static_cast<std::int64_t>(std::time(nullptr));
    if (!current.present || !current.revocation.envelope.empty() || !p.survivor_scope ||
        !wire::hex64(p.physical_evidence_sha256) || p.source_boot_id != boot_id ||
        now <= 0 || p.issued_at > now + 5 || p.expires_at <= now || !host_matches(p, true, error))
    { error = "Prior shared-state writer lacks a fresh independent physical hold for its exact boot"; return false; }
    auto target = Nebula::instance().get_hpool()->get_ro(target_hid);
    if (!target || !target_permitted(p, *target))
    { error = "Shared-state target is outside a prior writer's current signed survivor scope"; return false; }
    expires_at = p.expires_at; error.clear(); return true;
}

bool physical_closure(const wire::VMHistory& history, const std::string& boot_id,
                      std::string& claim_sha256, std::int64_t& expires_at, std::string& error)
{
    claim_sha256.clear(); expires_at = 0;
    if (configured(error) != KNOWN) return false;
    wire::Proof proof;
    if (history_source(history, proof, error) != KNOWN) return false;
    if (!proof.survivor_scope || !wire::hex64(proof.physical_evidence_sha256) ||
        !wire::uuid(boot_id) || proof.source_boot_id != boot_id)
    { error = "Original writer lacks independent physical closure of its exact boot and History"; return false; }
    claim_sha256 = wire::sha256(proof.payload); expires_at = proof.expires_at;
    error.clear(); return true;
}

bool configured_host_identity(int hid, const std::string& uuid,
                              const std::string& incarnation, std::string& error)
{
    if (configured(error) != KNOWN) return false;
    const auto host = configuration.hosts.find(hid);
    if (host == configuration.hosts.end() || host->second.uuid != uuid || host->second.incarnation != incarnation)
    { error = "Shared-state host differs from its independent physical-fence binding"; return false; }
    error.clear(); return true;
}

bool target_permitted(const wire::Proof& proof, const Host& target)
{
    if (!proof.survivor_scope) return true; // Historical nonproduction authority.
    const auto now = static_cast<std::int64_t>(std::time(nullptr));
    if (proof.kind == "REVOKE" || now <= 0 || now >= proof.expires_at ||
        proof.issued_at > now + 5) return false;
    if (target.get_oid() == proof.host.id || target.get_cluster_id() != proof.host.cluster_id ||
        target.get_state() != Host::MONITORED || !one_drs_production::host_ready(target, true))
        return false;
    const auto it = std::lower_bound(proof.survivors.begin(), proof.survivors.end(),
        target.get_oid(), [](const wire::HostBinding& h, int id) { return h.id < id; });
    return it != proof.survivors.end() && it->id == target.get_oid() &&
           it->name == target.get_name() && it->cluster_id == target.get_cluster_id() &&
           it->incarnation == target.get_fence_incarnation();
}

Result known_source(const VirtualMachine& vm, int& source_hid, std::string& error,
                    int target_hid, wire::Proof* verified)
{
    source_hid = -1;
    if (verified) *verified = wire::Proof{};
    const auto config = configured(error);
    if (config != KNOWN) return config;
    std::lock_guard<std::mutex> lock(authority_guard);
    wire::Proof proof;
    const auto rc = source(vm, proof, error);
    if (rc != KNOWN) return rc;
    if (target_hid >= 0 && proof.survivor_scope)
    {
        auto target = Nebula::instance().get_hpool()->get_ro(target_hid);
        if (!target || !target_permitted(proof, *target))
        { error = "Native recovery target is outside the current signed survivor scope"; return INVALID; }
    }
    source_hid = proof.host.id;
    if (verified) *verified = std::move(proof);
    return KNOWN;
}
Result known_admitted_source(const VirtualMachine& vm, int& source_hid, std::string& error)
{
    source_hid = -1;
    const auto config = configured(error);
    if (config != KNOWN) return config;
    int sequence = -1; time_t stime = 0;
    if (!security_supported(vm, vm.get_hid(), error)) return INVALID;
    if (vm.cleanup_pending() || !vm.fenced_admission_source(sequence, stime))
    { error = "Final fenced recovery is not the exact pending native UNKNOWN-origin admission"; return INVALID; }
    wire::VMHistory history;
    history.id = vm.get_oid(); history.vm_stime = vm.get_stime(); history.sequence = sequence;
    history.host_id = vm.get_previous_hid(); history.cluster_id = vm.get_previous_cid();
    history.datastore_id = vm.get_previous_ds_id(); history.history_stime = stime;
    history.deploy_id = vm.get_deploy_id();
    std::lock_guard<std::mutex> lock(authority_guard);
    wire::Proof proof;
    const auto rc = history_source(history, proof, error);
    if (rc != KNOWN) return rc;
    if (proof.survivor_scope)
    {
        auto target = Nebula::instance().get_hpool()->get_ro(vm.get_hid());
        if (!target || !target_permitted(proof, *target))
        { error = "Final native recovery target is outside the current signed survivor scope"; return INVALID; }
    }
    source_hid = proof.host.id;
    return KNOWN;
}
Result snapshot(const std::vector<const VirtualMachine*>& vms, std::string& xml, std::string& error,
                const std::set<int>& stranded)
{
    xml = "<ONE_DRS_FENCED_RECOVERY></ONE_DRS_FENCED_RECOVERY>";
    const auto config = configured(error);
    std::map<int, wire::Proof> sources;
    std::map<int, std::vector<int>> members;
    std::set<int> seen_stranded;
    std::lock_guard<std::mutex> lock(authority_guard);
    for (const auto* vm : vms)
    {
        if (!vm) { error = "Native fence snapshot has a missing VM"; return INVALID; }
        if (vm->get_state() != VirtualMachine::ACTIVE || vm->get_lcm_state() != VirtualMachine::UNKNOWN) continue;
        const bool held = stranded.count(vm->get_oid()) != 0;
        if (!held && !security_supported(*vm, -1, error)) return INVALID;
        if (config != KNOWN) return config;
        wire::Proof p;
        const auto rc = source(*vm, p, error);
        if (rc != KNOWN) return rc;
        if (held)
        {
            auto cluster = Nebula::instance().get_clpool()->get_ro(p.host.cluster_id);
            bool production = false;
            if (!p.survivor_scope || !cluster ||
                !one_drs_production::policy(*cluster, production, error) || !production ||
                !seen_stranded.insert(vm->get_oid()).second)
            { error = "Invalid stranded production recovery inventory"; return INVALID; }
        }
        if (sources.count(p.host.id) && sources.at(p.host.id).envelope != p.envelope)
        { error = "Native fence authority changed during scheduler snapshot"; return INVALID; }
        sources[p.host.id] = p; members[p.host.id].push_back(vm->get_oid());
    }
    if (seen_stranded != stranded)
    { error = "Stranded inventory is not fully covered by current exact fence histories"; return INVALID; }
    if (sources.empty()) { error.clear(); return KNOWN; }
    xml = "<ONE_DRS_FENCED_RECOVERY>";
    for (const auto& item : sources)
    {
        const auto& p = item.second;
        xml += "<SOURCE><HOST_ID>" + std::to_string(item.first) + "</HOST_ID><CLAIM_SHA256>" + wire::sha256(p.payload) +
            "</CLAIM_SHA256><ENVELOPE>" + wire::base64(p.envelope) + "</ENVELOPE><VM_IDS>";
        auto& ids = members[item.first]; std::sort(ids.begin(), ids.end());
        for (int id : ids) xml += "<ID>" + std::to_string(id) + "</ID>";
        xml += "</VM_IDS></SOURCE>";
    }
    xml += "</ONE_DRS_FENCED_RECOVERY>";
    error.clear(); return KNOWN;
}
int register_context(int hid, const std::string& value, std::string& out, std::string& error)
{ return mutate(hid, value, "CLAIM", out, error); }
int refresh_context(int hid, const std::string& value, std::string& out, std::string& error)
{ return mutate(hid, value, "REFRESH", out, error); }
int revoke_context(int hid, const std::string& value, std::string& out, std::string& error)
{ return mutate(hid, value, "REVOKE", out, error); }
int info(int hid, std::string& out, std::string& error)
{
    out.clear();
    if (configured(error) != KNOWN || !configuration.hosts.count(hid))
    { if (error.empty()) error = "Host is outside the configured fence authority"; return -1; }
    std::lock_guard<std::mutex> lock(authority_guard);
    std::string opening, closing;
    const bool coherent = one_drs_admission::read_only_snapshot_token(opening);
    Current value;
    if (!load(hid, value, error)) return -1;
    const bool ready = coherent && one_drs_admission::read_only_snapshot_token(closing) && opening == closing;
    out = receipt(value, hid, ready); error.clear(); return 0;
}
}

