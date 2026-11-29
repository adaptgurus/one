#include "OneDRSFencedRecovery.h"
#include "OneDRSFenceProof.h"
#include "OneDRSProduction.h"
#include "OneDRSAdmission.h"
#include "ClusterPool.h"
#include "HostPool.h"
#include "Nebula.h"
#include "VirtualMachinePool.h"
#include "VirtualMachineManager.h"
#include "VirtualMachineManagerDriver.h"
#include "SchedulerManager.h"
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
std::string receipt(const Current& value, int hid)
{
    const bool material_ready = one_drs_admission::read_only_ready();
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
        if (production && !wire::hex64(p.physical_evidence_sha256))
        { error = "Production recovery requires the V2 compute and storage evidence producer"; return false; }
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
        if (!exact_affected(incoming, error)) return -1;
        if (refresh && (!value.present || !value.revocation.envelope.empty() ||
                        !refresh_lineage(value.claim, incoming, error)))
        { if (error.empty()) error = "Refresh requires an active native hold with proven cancellation lineage"; return -1; }
    }
    if (!wire::append_record(value.record, incoming, value.present ? &value.claim : nullptr,
                             value.revocation.envelope.empty() ? nullptr : &value.revocation, error)) return -1;
    if (static_cast<std::int64_t>(std::time(nullptr)) >= incoming.expires_at)
    { error = "Fence proof expired during native inventory; retain the source power hold"; return -1; }
    // An uncertain acknowledgement is never retried. The caller reconciles the
    // exact event/sequence with the read-only native info method.
    auto& nd = Nebula::instance();
    const auto body = value.record.to_xml();
    const int rc = value.present ? nd.update_sys_attribute(key(host_id), body, error) : nd.insert_sys_attribute(key(host_id), body, error);
    if (rc != 0) { error = "Native fence persistence is unacknowledged; use read-only info and retain the source power hold"; return -1; }
    Current after;
    if (!load(host_id, after, error) || !after.present || after.record.to_xml() != body)
    { error = "Native fence readback is uncertain; retain the source power hold and do not replay"; return -1; }
    if (mutation.finish(0) != 0)
    { error = "Native fence material publication is uncertain; retain the source power hold and do not replay"; return -1; }
    out = receipt(after, host_id); error.clear(); return 0;
}

bool queue_production_recovery(const wire::Proof& incoming, std::string& error)
{
    auto& nd = Nebula::instance();
    auto pool = nd.get_vmpool();
    bool queued = false;
    for (const auto& history : incoming.affected)
    {
        // Acquire each VM before the fence/material guards, exactly as native
        // admission does. Publication holds neither guard when calling here.
        auto vm = pool->get(history.id);
        if (!vm)
        { error = "Affected VM disappeared before recovery queueing; reconcile the original hold"; return false; }
        if (!one_drs_production::selected(*vm)) continue;
        std::lock_guard<std::mutex> lock(authority_guard);
        one_drs_admission::MutationScope mutation;
        if (!mutation.ready())
        { error = "Native material authority cannot queue recovery; retain the source hold"; return false; }
        wire::Proof current;
        if (source(*vm, current, error) != KNOWN || current.payload != incoming.payload)
        { error = "Original fresh fence/history changed before recovery queueing; reconcile without replay"; return false; }
        // RESCHED is only a request to the existing scheduler. The native
        // recovery path still checks freshness, eligibility, reserves and epoch
        // before selecting or dispatching any destination.
        if (!vm->is_resched())
        {
            vm->set_resched(true);
            if (pool->update(vm.get()) != 0)
            { error = "Native recovery queue persistence is uncertain; do not replay the fence claim"; return false; }
        }
        if (mutation.finish(0) != 0)
        { error = "Native recovery queue publication is uncertain; retain the source hold"; return false; }
        queued = true;
    }
    if (queued) nd.get_sm()->trigger_place();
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

Result known_source(const VirtualMachine& vm, int& source_hid, std::string& error)
{
    source_hid = -1;
    const auto config = configured(error);
    if (config != KNOWN) return config;
    std::lock_guard<std::mutex> lock(authority_guard);
    wire::Proof proof;
    const auto rc = source(vm, proof, error);
    if (rc == KNOWN) source_hid = proof.host.id;
    return rc;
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
    if (rc == KNOWN) source_hid = proof.host.id;
    return rc;
}
Result snapshot(const std::vector<const VirtualMachine*>& vms, std::string& xml, std::string& error)
{
    xml = "<ONE_DRS_FENCED_RECOVERY></ONE_DRS_FENCED_RECOVERY>";
    const auto config = configured(error);
    std::map<int, wire::Proof> sources;
    std::map<int, std::vector<int>> members;
    std::lock_guard<std::mutex> lock(authority_guard);
    for (const auto* vm : vms)
    {
        if (!vm) { error = "Native fence snapshot has a missing VM"; return INVALID; }
        if (vm->get_state() != VirtualMachine::ACTIVE || vm->get_lcm_state() != VirtualMachine::UNKNOWN) continue;
        if (!security_supported(*vm, -1, error)) return INVALID;
        if (config != KNOWN) return config;
        wire::Proof p;
        const auto rc = source(*vm, p, error);
        if (rc != KNOWN) return rc;
        if (sources.count(p.host.id) && sources.at(p.host.id).envelope != p.envelope)
        { error = "Native fence authority changed during scheduler snapshot"; return INVALID; }
        sources[p.host.id] = p; members[p.host.id].push_back(vm->get_oid());
    }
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
    Current value;
    if (!load(hid, value, error)) return -1;
    out = receipt(value, hid); error.clear(); return 0;
}
}

