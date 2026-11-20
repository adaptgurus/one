#include "OneDRSAdmission.h"
#include "OneDRSMaterial.h"
#include "Callbackable.h"
#include "LogDB.h"
#include "Nebula.h"
#include "NebulaUtil.h"
#include "Plan.h"
#include "RaftManager.h"
#include "SqlDB.h"
#include <openssl/rand.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <climits>
#include <cctype>
#include <functional>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <utility>
#include <vector>

namespace one_drs_admission
{
namespace
{
constexpr const char* RECORD = "ONE_DRS_MATERIAL_ADMISSION_V1";
constexpr int MAX_ACTIONS = 4096;
std::recursive_mutex guard;
SqlDB* database = nullptr;
std::atomic<bool> enabled{false};
bool poisoned = false;
thread_local const Context* active_context = nullptr;
thread_local unsigned int bypass = 0;

struct Bypass
{
    Bypass() { ++bypass; }
    ~Bypass() { --bypass; }
};

bool sha(const std::string& value)
{
    return value.size() == 64 && std::all_of(value.begin(), value.end(), [](unsigned char c)
    { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}
std::string nonce()
{
    unsigned char bytes[32];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) return "";
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    for (auto b : bytes) { result += hex[b >> 4]; result += hex[b & 15]; }
    return result;
}
const std::string instance = nonce();
void field(std::ostringstream& out, const std::string& value)
{ out << value.size() << ':' << value << ';'; }
template<typename T> void field(std::ostringstream& out, T value)
{ field(out, std::to_string(value)); }
std::string tag(const std::string& key, const std::string& value)
{ return '<' + key + '>' + one_util::escape_xml(value) + "</" + key + '>'; }
template<typename T> std::string tag(const std::string& key, T value)
{ return tag(key, std::to_string(value)); }

struct State
{
    std::string process, epoch, phase = "UNKNOWN", cause, uncertainty = "NONE";
    unsigned long long term = 0;
    std::string lease_state = "NONE", generation, input_sha, outcome_sha, protection;
    int plan_id = -2, next_action = 0, steps = 0;
    std::string action_state = "NONE", operation;
    int action_id = -1, vm_id = -1, source_host_id = -1, target_host_id = -1, datastore_id = -1;
    long long cpu = 0, memory = 0;
    std::string to_xml() const
    {
        return "<ONE_DRS_ADMISSION_STATE><VERSION>1</VERSION>" + tag("INSTANCE", process) +
            tag("TERM", term) + tag("EPOCH", epoch) + tag("PHASE", phase) + tag("CAUSE", cause) + tag("UNCERTAINTY", uncertainty) +
            "<LEASE>" + tag("STATE", lease_state) + tag("PLAN_ID", plan_id) +
            tag("GENERATION", generation) + tag("INPUT_SHA256", input_sha) +
            tag("OUTCOME_SHA256", outcome_sha) + tag("PROTECTION", protection) +
            tag("NEXT_ACTION", next_action) + tag("STEPS", steps) +
            "<ACTION>" + tag("STATE", action_state) + tag("ID", action_id) + tag("VM_ID", vm_id) +
            tag("SOURCE_HOST_ID", source_host_id) + tag("TARGET_HOST_ID", target_host_id) +
            tag("DATASTORE_ID", datastore_id) + tag("OPERATION", operation) +
            tag("CPU", cpu) + tag("MEMORY", memory) +
            "</ACTION></LEASE></ONE_DRS_ADMISSION_STATE>";
    }
    bool from_xml(const std::string& body)
    {
        ObjectXML xml;
        if (xml.update_from_str(body) != 0) return false;
        int version = 0, rc = 0;
        rc += xml.xpath(version, "/ONE_DRS_ADMISSION_STATE/VERSION", 0);
        rc += xml.xpath(process, "/ONE_DRS_ADMISSION_STATE/INSTANCE", "");
        rc += xml.xpath(term, "/ONE_DRS_ADMISSION_STATE/TERM", 0ULL);
        rc += xml.xpath(epoch, "/ONE_DRS_ADMISSION_STATE/EPOCH", "");
        rc += xml.xpath(phase, "/ONE_DRS_ADMISSION_STATE/PHASE", "");
        xml.xpath(cause, "/ONE_DRS_ADMISSION_STATE/CAUSE", "");
        rc += xml.xpath(uncertainty, "/ONE_DRS_ADMISSION_STATE/UNCERTAINTY", "");
        rc += xml.xpath(lease_state, "/ONE_DRS_ADMISSION_STATE/LEASE/STATE", "");
        rc += xml.xpath(plan_id, "/ONE_DRS_ADMISSION_STATE/LEASE/PLAN_ID", -2);
        xml.xpath(generation, "/ONE_DRS_ADMISSION_STATE/LEASE/GENERATION", "");
        xml.xpath(input_sha, "/ONE_DRS_ADMISSION_STATE/LEASE/INPUT_SHA256", "");
        xml.xpath(outcome_sha, "/ONE_DRS_ADMISSION_STATE/LEASE/OUTCOME_SHA256", "");
        xml.xpath(protection, "/ONE_DRS_ADMISSION_STATE/LEASE/PROTECTION", "");
        rc += xml.xpath(next_action, "/ONE_DRS_ADMISSION_STATE/LEASE/NEXT_ACTION", -1);
        rc += xml.xpath(steps, "/ONE_DRS_ADMISSION_STATE/LEASE/STEPS", -1);
        rc += xml.xpath(action_state, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/STATE", "");
        rc += xml.xpath(action_id, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/ID", -1);
        rc += xml.xpath(vm_id, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/VM_ID", -1);
        rc += xml.xpath(source_host_id, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/SOURCE_HOST_ID", -1);
        rc += xml.xpath(target_host_id, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/TARGET_HOST_ID", -1);
        rc += xml.xpath(datastore_id, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/DATASTORE_ID", -1);
        xml.xpath(operation, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/OPERATION", "");
        rc += xml.xpath(cpu, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/CPU", -1LL);
        rc += xml.xpath(memory, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/MEMORY", -1LL);
        const std::set<std::string> phases = {"STABLE", "UPDATING", "UNKNOWN"};
        const std::set<std::string> leases = {"NONE", "ACTIVE", "INVALID", "COMPLETE"};
        const std::set<std::string> uncertainty_states = {"NONE", "OWNED", "UNRELATED"};
        const std::set<std::string> actions = {"NONE", "ADMITTING", "DISPATCH_AUTHORIZED", "RECOVERY_REQUIRED"};
        if (rc || version != 1 || !sha(process) || !sha(epoch) || !phases.count(phase) ||
            !leases.count(lease_state) || !actions.count(action_state) || !uncertainty_states.count(uncertainty) ||
            (phase == "STABLE" && uncertainty != "NONE") ||
            next_action < 0 || steps < 0 || next_action > steps || steps > MAX_ACTIONS || cpu < 0 || memory < 0) return false;
        if (lease_state != "NONE" && (plan_id < -1 || !sha(generation) || !sha(input_sha) ||
            !sha(outcome_sha) || (protection != "PROTECTED" && protection != "DEGRADED_RECOVERY"))) return false;
        if (action_state != "NONE" && (action_id < 0 || action_id >= steps || vm_id < 0 ||
            target_host_id < 0 || (operation != "deploy" && operation != "migrate"))) return false;
        return to_xml() == body;
    }
};

bool select_one(SqlDB* db, const std::string& query, std::string& body, bool& present)
{
    body.clear();
    std::ostringstream sql(query);
    single_cb<std::string> cb;
    cb.set_callback(&body);
    const int rc = db->exec_rd(sql, &cb);
    present = cb.get_affected_rows() == 1;
    const bool valid = rc == 0 && cb.get_affected_rows() <= 1;
    cb.unset_callback();
    return valid;
}

bool load_state(State& state, bool& present)
{
    std::string body;
    if (!select_one(database, std::string("SELECT body FROM system_attributes WHERE name='") + RECORD + "'", body, present))
        return false;
    return !present || state.from_xml(body);
}

bool save_state(const State& state, bool insert = false)
{
    const auto body = state.to_xml();
    char* escaped = database->escape_str(body);
    if (!escaped) { poisoned = true; return false; }
    std::ostringstream sql;
    if (insert) sql << "INSERT INTO system_attributes(name,body) VALUES ('" << RECORD << "','" << escaped << "')";
    else sql << "UPDATE system_attributes SET body='" << escaped << "' WHERE name='" << RECORD << "'";
    database->free_str(escaped);
    Bypass trusted_metadata;
    const int rc = database->exec_wr(sql);
    bool present = false;
    std::string actual;
    const bool read = select_one(database, std::string("SELECT body FROM system_attributes WHERE name='") + RECORD + "'", actual, present);
    if (rc || !read || !present || actual != body) { poisoned = true; return false; }
    return true;
}

int current(State& state, std::string& error, bool terminal_cleanup = false)
{
    auto raft = Nebula::instance().get_raftm();
    if (!enabled.load() || !database || !sha(instance) || !raft ||
        (!raft->is_leader() && !raft->is_solo()))
    { error = "Native reserve admission is unavailable on this process or follower"; return STORAGE_ERROR; }
    bool present = false;
    if (!load_state(state, present))
    { poisoned = true; error = "Native admission metadata is unavailable or corrupt"; return STORAGE_ERROR; }
    const auto term = static_cast<unsigned long long>(raft->get_term());
    if (!present)
    {
        state = {};
        state.process = instance;
        state.term = term;
        state.epoch = nonce();
        state.phase = "STABLE";
        state.cause = "INITIALIZED";
        if (!sha(state.epoch) || !save_state(state, true))
        { error = "Unable to initialize native admission epoch"; return STORAGE_ERROR; }
    }
    else if (state.process != instance || state.term != term)
    {
        state.process = instance;
        state.term = term;
        state.epoch = nonce();
        state.cause = "LEADER_OR_PROCESS_CHANGED";
        if (state.phase != "STABLE") state.phase = "UNKNOWN";
        if (state.lease_state != "NONE") state.lease_state = "INVALID";
        if (state.action_state != "NONE") state.action_state = "RECOVERY_REQUIRED";
        if (!sha(state.epoch) || !save_state(state))
        { error = "Unable to invalidate prior native admission authority"; return STORAGE_ERROR; }
        poisoned = false;
    }
    if (poisoned && !terminal_cleanup)
    { error = "Native admission persistence is ambiguous; reconciliation is required"; return STORAGE_ERROR; }
    return OK;
}

bool same_action(const State& state, const Context& ctx)
{
    return state.plan_id == ctx.plan_id && state.generation == ctx.generation &&
        state.action_id == ctx.action_id && state.vm_id == ctx.vm_id &&
        state.source_host_id == ctx.source_host_id && state.target_host_id == ctx.target_host_id &&
        state.datastore_id == ctx.datastore_id && state.operation == ctx.operation;
}

bool owned_resource(const State& state, const std::string& table, int oid)
{
    if (!active_context || active_context->transition == Transition::CLEANUP || state.lease_state != "ACTIVE" ||
        state.action_state == "NONE" || !same_action(state, *active_context)) return false;
    if ((table == "vm_pool" || table == "history") && oid == state.vm_id) return true;
    if (table == "host_pool")
    {
        if (active_context->transition == Transition::RESERVE && oid == state.target_host_id) return true;
        if (active_context->transition == Transition::COMPLETE && oid == state.source_host_id) return true;
    }
    return false;
}

bool cleanup_resource(const State& state, const std::string& table, int oid)
{
    // This classifies only which failed native rollback can be reconciled.
    // It never preserves or renews protection; material_begin still invalidates
    // the lease for cleanup before canonical writes. Context is server-only
    // and must match every persisted original action identity, not just VM ID.
    if (!active_context || active_context->transition != Transition::CLEANUP ||
        state.action_state == "NONE" || state.lease_state == "NONE" ||
        !same_action(state, *active_context)) return false;
    return ((table == "vm_pool" || table == "history") && oid == state.vm_id) ||
           (table == "host_pool" && (oid == state.source_host_id || oid == state.target_host_id));
}

bool row(SqlDB* db, const std::string& table, int oid, int seq, std::string& body)
{
    bool present = false;
    std::ostringstream sql;
    if (table == "history")
        sql << "SELECT body FROM history WHERE vid=" << oid << " AND seq=" << seq;
    else sql << "SELECT body FROM " << table << " WHERE oid=" << oid;
    return select_one(db, sql.str(), body, present);
}


bool owner_change(const State& state, const std::string& table,
                  const std::string& before, const std::string& after)
{
    if (after.empty()) return false;
    ObjectXML old_xml, new_xml;
    if (new_xml.update_from_str(after) != 0 || (!before.empty() && old_xml.update_from_str(before) != 0)) return false;
    const auto normalized = [&](ObjectXML& xml, const std::vector<const char*>& remove, std::string& result)
    {
        for (const auto path : remove) xml.remove_nodes(path);
        std::ostringstream out; out << xml;
        std::string error;
        return one_drs_material::project(table, out.str(), result, error);
    };
    std::vector<const char*> remove;
    if (table == "vm_pool")
    {
        if (before.empty()) return false;
        // Demand, ownership, locks, group, hard requirements, disks, NICs and
        // protection remain exact. Only reviewed native lifecycle facts vary.
        remove = {"/VM/STATE", "/VM/LCM_STATE", "/VM/RESCHED", "/VM/HISTORY_RECORDS",
                  "/VM/TEMPLATE/GRAPHICS/PORT"};
    }
    else if (table == "history")
    {
        int oid = -1, hid = -1, ds = -1;
        new_xml.xpath(oid, "/HISTORY/OID", -1);
        new_xml.xpath(hid, "/HISTORY/HID", -1);
        new_xml.xpath(ds, "/HISTORY/DS_ID", -1);
        if (oid != state.vm_id || (hid != state.source_host_id && hid != state.target_host_id)) return false;
        if (before.empty())
        {
            int pid = -2, aid = -1;
            std::string generation;
            new_xml.xpath(pid, "/HISTORY/PLAN_ID", -2);
            new_xml.xpath(aid, "/HISTORY/ACTION_ID", -1);
            new_xml.xpath(generation, "/HISTORY/PLAN_ACTION_GENERATION", "");
            if (generation.empty()) new_xml.xpath(generation, "/HISTORY/CHECKED_PLAN_GENERATION", "");
            return active_context->transition == Transition::PREPARE && hid == state.target_host_id &&
                ds == state.datastore_id && pid == state.plan_id && aid == state.action_id && generation == state.generation;
        }
        remove = {"/HISTORY/STIME", "/HISTORY/ETIME", "/HISTORY/ACTION", "/HISTORY/UID", "/HISTORY/GID",
                  "/HISTORY/REQUEST_ID", "/HISTORY/PLAN_ID", "/HISTORY/ACTION_ID",
                  "/HISTORY/PLAN_ACTION_GENERATION", "/HISTORY/CHECKED_PLAN_GENERATION",
                  "/HISTORY/CHECKED_ELIGIBILITY_SHA256", "/HISTORY/CHECKED_PLAN_TERM",
                  "/HISTORY/CHECKED_CAPACITY_PENDING", "/HISTORY/ENFORCE_CAPACITY",
                  "/HISTORY/DRIVER_REQUEST_TOKEN", "/HISTORY/DRIVER_REQUEST_OWNER",
                  "/HISTORY/DRIVER_REQUEST_OPERATION", "/HISTORY/DRIVER_REQUEST_STATE",
                  "/HISTORY/DRIVER_REQUEST_LCM_STATE", "/HISTORY/DRIVER_REQUEST_PENDING"};
    }
    else if (table == "host_pool")
    {
        if (before.empty()) return false;
        std::vector<int> old_ids, new_ids;
        old_xml.xpaths(old_ids, "/HOST/VMS/ID"); new_xml.xpaths(new_ids, "/HOST/VMS/ID");
        std::set<int> old_set(old_ids.begin(), old_ids.end()), new_set(new_ids.begin(), new_ids.end());
        if (old_set.size() != old_ids.size() || new_set.size() != new_ids.size()) return false;
        const int direction = active_context->transition == Transition::RESERVE ? 1 : -1;
        const bool already = direction > 0 ? old_set.count(state.vm_id) : !old_set.count(state.vm_id);
        auto expected = old_set;
        if (direction > 0) expected.insert(state.vm_id); else expected.erase(state.vm_id);
        if (expected != new_set) return false;
        long long old_cpu = -1, new_cpu = -1, old_mem = -1, new_mem = -1, old_count = -1, new_count = -1;
        if (old_xml.xpath(old_cpu, "/HOST/HOST_SHARE/CPU_USAGE", -1LL) ||
            new_xml.xpath(new_cpu, "/HOST/HOST_SHARE/CPU_USAGE", -1LL) ||
            old_xml.xpath(old_mem, "/HOST/HOST_SHARE/MEM_USAGE", -1LL) ||
            new_xml.xpath(new_mem, "/HOST/HOST_SHARE/MEM_USAGE", -1LL) ||
            old_xml.xpath(old_count, "/HOST/HOST_SHARE/RUNNING_VMS", -1LL) ||
            new_xml.xpath(new_count, "/HOST/HOST_SHARE/RUNNING_VMS", -1LL)) return false;
        const int delta = already ? 0 : direction;
        if (new_cpu - old_cpu != delta * state.cpu || new_mem - old_mem != delta * state.memory ||
            new_count - old_count != delta) return false;
        remove = {"/HOST/VMS", "/HOST/HOST_SHARE/CPU_USAGE", "/HOST/HOST_SHARE/MEM_USAGE", "/HOST/HOST_SHARE/RUNNING_VMS"};
    }
    else return false;
    std::string old_projection, new_projection;
    return normalized(old_xml, remove, old_projection) && normalized(new_xml, remove, new_projection) &&
           old_projection == new_projection;
}

struct PendingInput { InputBinding binding; std::chrono::steady_clock::time_point created; };
std::map<std::string, PendingInput> inputs;
}

ContextScope::ContextScope(const Context& value): previous(active_context), context(value)
{ one_drs_admission::active_context = &context; }
ContextScope::~ContextScope() { one_drs_admission::active_context = previous; }

void enable(SqlDB* db)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    database = db;
    enabled.store(true);
}

struct MutationScope::Impl
{
    SqlDB* db;
    Impl* parent = nullptr;
    std::unique_lock<std::recursive_mutex> lock;
    bool active = false, usable = true, material = false, failed = false, finished = false;
    State state;
    std::string error;
    explicit Impl(SqlDB* value): db(value), lock(guard)
    {
        active = enabled.load() && db == database;
        if (active) usable = current(state, error) == OK && state.phase == "STABLE";
    }
};
namespace { thread_local MutationScope::Impl* transaction = nullptr; }

MutationScope::MutationScope(): impl(new Impl(nullptr))
{
    // Impl already holds the low guard, so the enabled database is read under
    // its startup/publication lock and never exposed as a public accessor.
    impl->parent = transaction;
    if (impl->parent)
    {
        impl->db = impl->parent->db;
        impl->usable = impl->parent->usable;
        impl->active = impl->parent->active;
    }
    else
    {
        impl->db = database;
        impl->active = enabled.load() && database != nullptr;
        impl->usable = impl->active && current(impl->state, impl->error) == OK && impl->state.phase == "STABLE";
    }
    transaction = impl.get();
}

MutationScope::MutationScope(SqlDB* db): impl(new Impl(db))
{
    impl->parent = transaction;
    if (impl->parent)
    {
        impl->usable = impl->parent->usable;
        impl->active = impl->parent->active;
    }
    transaction = impl.get();
}
MutationScope::~MutationScope() { if (!impl->finished) finish(-1); }
bool MutationScope::ready() const { return impl->usable; }

int MutationScope::finish(int rc)
{
    if (impl->finished) return rc == 0 && !impl->failed ? 0 : -1;
    impl->failed = impl->failed || rc != 0;
    transaction = impl->parent;
    if (impl->parent)
    {
        impl->parent->failed = impl->parent->failed || impl->failed;
    }
    else if (impl->active && impl->material)
    {
        impl->state.phase = impl->failed ? "UNKNOWN" : "STABLE";
        if (!impl->failed) impl->state.uncertainty = "NONE";
        if (impl->failed)
        {
            if (impl->state.lease_state != "NONE") impl->state.lease_state = "INVALID";
            impl->state.cause = "CANONICAL_WRITE_FAILED_OR_AMBIGUOUS";
        }
        if (!save_state(impl->state)) impl->failed = true;
    }
    impl->finished = true;
    impl->lock.unlock();
    return impl->failed ? -1 : rc;
}

namespace
{
MutationScope::Impl* outer()
{
    auto value = transaction;
    while (value && value->parent) value = value->parent;
    return value;
}
bool material_begin(const std::string& table, int oid, bool owned, bool cleanup_owned = false)
{
    auto tx = outer();
    if (!tx || !tx->active) return true;
    if (!tx->usable) return false;
    if (!owned && tx->state.lease_state != "NONE") tx->state.lease_state = "INVALID";
    if ((!owned && !cleanup_owned) || !tx->material)
        tx->state.uncertainty = (owned || cleanup_owned) ? "OWNED" : "UNRELATED";
    if (!tx->material)
    {
        tx->state.epoch = nonce();
        tx->state.phase = "UPDATING";
        tx->state.cause = (owned ? "OWNED_TRANSITION:" : "MATERIAL_DRIFT:") + table + ':' + std::to_string(oid);
        if (!sha(tx->state.epoch) || !save_state(tx->state))
        { tx->usable = false; tx->failed = true; return false; }
        tx->material = true;
    }
    else if (!owned && tx->state.lease_state == "INVALID")
    {
        // Persist invalidation before a nested unrelated resource write too.
        if (!save_state(tx->state)) { tx->failed = true; return false; }
    }
    return true;
}
}

int write(SqlDB* db, std::ostringstream& sql, const std::string& table, int oid,
          const std::string& native_xml, int seq)
{
    if (!enabled.load() || db != database || bypass || !one_drs_material::supported_table(table))
        return db->exec_wr(sql);
    MutationScope scope(db);
    auto tx = outer();
    std::string before, old_projection, new_projection, error;
    bool valid = row(db, table, oid, seq, before) &&
        one_drs_material::project(table, before, old_projection, error) &&
        one_drs_material::project(table, native_xml, new_projection, error);
    if (!valid) { tx->failed = true; poisoned = true; }
    const bool changed = !valid || old_projection != new_projection;
    const bool owned = valid && owned_resource(tx->state, table, oid) &&
                       owner_change(tx->state, table, before, native_xml);
    if (changed && !material_begin(table, oid, owned, cleanup_resource(tx->state, table, oid)))
    {
        // Accounting cleanup/health edits must remain possible; an admission
        // context must stop before canonical writes when its guard is unusable.
        if (active_context && active_context->transition != Transition::CLEANUP) return scope.finish(-1);
        poisoned = true;
    }
    int rc;
    {
        Bypass canonical_write;
        rc = db->exec_wr(sql);
    }
    std::string actual, observed;
    if (rc == 0 && (!row(db, table, oid, seq, actual) ||
        !one_drs_material::project(table, actual, observed, error) || observed != new_projection)) rc = -1;
    if (rc) tx->failed = true;
    const bool cleanup = active_context && active_context->transition == Transition::CLEANUP;
    const int result = scope.finish(rc);
    return cleanup ? rc : result;
}

std::string InputBinding::to_xml(const std::string& name) const
{
    if (!present()) return "";
    return '<' + name + '>' + tag("NONCE", nonce) + tag("EPOCH", epoch) +
        tag("INPUT_SHA256", input_sha256) + tag("INSTANCE", instance) +
        tag("MODE", mode) + tag("RESOURCE_ID", resource_id) + "</" + name + '>';
}
std::string Proof::to_xml() const
{
    if (!present()) return "";
    return "<ADMISSION_PROOF>" + input.to_xml("INPUT") + tag("PROTECTION", protection) +
        tag("OUTCOME_SHA256", outcome_sha256) + tag("STEPS", steps) + "</ADMISSION_PROOF>";
}
bool Proof::from_xml(const std::string& body, std::string& error)
{
    *this = {};
    if (body.empty()) return true;
    ObjectXML xml;
    if (xml.update_from_str(body) != 0) { error = "Invalid native admission proof XML"; return false; }
    if (xml.count_nodes("/ADMISSION_PROOF/*") != 4 || xml.count_nodes("/ADMISSION_PROOF/INPUT/*") != 6)
    { error = "Unexpected native admission proof fields"; return false; }
    for (const auto key : {"NONCE", "EPOCH", "INPUT_SHA256", "INSTANCE", "MODE", "RESOURCE_ID"})
        if (xml.count_nodes(std::string("/ADMISSION_PROOF/INPUT/") + key) != 1)
        { error = "Duplicate or missing native admission proof input"; return false; }
    for (const auto key : {"INPUT", "PROTECTION", "OUTCOME_SHA256", "STEPS"})
        if (xml.count_nodes(std::string("/ADMISSION_PROOF/") + key) != 1)
        { error = "Duplicate or missing native admission proof field"; return false; }
    int rc = 0;
    rc += xml.xpath(input.nonce, "/ADMISSION_PROOF/INPUT/NONCE", "");
    rc += xml.xpath(input.epoch, "/ADMISSION_PROOF/INPUT/EPOCH", "");
    rc += xml.xpath(input.input_sha256, "/ADMISSION_PROOF/INPUT/INPUT_SHA256", "");
    rc += xml.xpath(input.instance, "/ADMISSION_PROOF/INPUT/INSTANCE", "");
    rc += xml.xpath(input.mode, "/ADMISSION_PROOF/INPUT/MODE", "");
    rc += xml.xpath(input.resource_id, "/ADMISSION_PROOF/INPUT/RESOURCE_ID", -2);
    rc += xml.xpath(protection, "/ADMISSION_PROOF/PROTECTION", "");
    rc += xml.xpath(outcome_sha256, "/ADMISSION_PROOF/OUTCOME_SHA256", "");
    rc += xml.xpath(steps, "/ADMISSION_PROOF/STEPS", -1);
    if (rc || !sha(input.nonce) || !sha(input.epoch) || !sha(input.input_sha256) ||
        !sha(input.instance) || !sha(outcome_sha256) || input.resource_id < -1 ||
        (input.mode != "PLACE" && input.mode != "OPTIMIZE") ||
        (input.mode == "PLACE" && input.resource_id != -1) ||
        (input.mode == "OPTIMIZE" && input.resource_id < 0) ||
        (protection != "PROTECTED" && protection != "DEGRADED_RECOVERY" && protection != "UNPROTECTED") ||
        steps < 0 || steps > MAX_ACTIONS)
    { error = "Malformed native admission proof identity"; return false; }
    error.clear();
    return true;
}

int capture_start(std::string& epoch, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    if (state.phase != "STABLE")
    { error = "Native material mutation is unresolved"; return STALE; }
    if (state.action_state != "NONE" || state.lease_state == "ACTIVE")
    { error = "A protected native plan owns the current admission lease"; return BUSY; }
    epoch = state.epoch;
    return OK;
}

int bind_input(const std::string& mode, int resource_id, const std::string& epoch,
               const std::string& native_input, InputBinding& binding, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    std::string actual;
    int rc = capture_start(actual, error);
    if (rc) return rc;
    if (actual != epoch)
    { error = "Native material facts changed while constructing scheduler input"; return STALE; }
    if ((mode != "PLACE" && mode != "OPTIMIZE") || (mode == "PLACE" ? resource_id != -1 : resource_id < 0))
    { error = "Invalid native scheduler transport identity"; return STALE; }
    const auto now = std::chrono::steady_clock::now();
    for (auto it = inputs.begin(); it != inputs.end();)
    {
        if (now - it->second.created > std::chrono::minutes(15)) it = inputs.erase(it);
        else ++it;
    }
    if (inputs.size() >= 128) { error = "Native scheduler input correlation limit reached"; return BUSY; }
    binding = {nonce(), epoch, one_util::sha256_digest(native_input), instance, mode, resource_id};
    if (!sha(binding.nonce)) { error = "Unable to create native input nonce"; return STORAGE_ERROR; }
    inputs.emplace(binding.nonce, PendingInput{binding, now});
    return OK;
}

int accept_response(const std::string& mode, int resource_id, const Proof& proof,
                    const std::string& outcome, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    const auto found = inputs.find(proof.input.nonce);
    if (found == inputs.end()) { error = "Native optimizer response has no current input binding"; return STALE; }
    const auto binding = found->second.binding;
    const bool expired = std::chrono::steady_clock::now() - found->second.created > std::chrono::minutes(15);
    inputs.erase(found); // a response correlation is consumed once, including a stale response
    if (expired || state.phase != "STABLE" || state.action_state != "NONE" || state.lease_state == "ACTIVE" ||
        proof.input.to_xml() != binding.to_xml() || binding.mode != mode || binding.resource_id != resource_id ||
        binding.epoch != state.epoch || binding.instance != instance ||
        !sha(outcome) || outcome != proof.outcome_sha256)
    { error = "Native optimizer response is stale or does not bind the emitted action outcome"; return STALE; }
    return OK;
}

std::string outcome_sha256(const Plan& plan)
{
    std::ostringstream out;
    field(out, std::string("one-drs-native-outcome-v1"));
    field(out, plan.cid());
    field(out, plan.actions().size());
    for (const auto& action : plan.actions())
    {
        field(out, action.vm_id()); field(out, action.operation());
        field(out, action.host_id()); field(out, action.ds_id());
        field(out, action.eligibility_sha256()); field(out, action.nics().size());
        for (const auto& nic : action.nics()) { field(out, nic.first); field(out, nic.second); }
    }
    return one_util::sha256_digest(out.str());
}

int protection_policy(ObjectXML& cluster, std::string& error)
{
    std::string value;
    if (cluster.count_nodes("/CLUSTER/TEMPLATE/ONE_DRS") != 1 ||
        cluster.count_nodes("/CLUSTER/TEMPLATE/ONE_DRS/ENABLED") != 1 ||
        cluster.xpath(value, "/CLUSTER/TEMPLATE/ONE_DRS/ENABLED", "") != 0)
    {
        error = "Explicit native cluster ONE_DRS/ENABLED=YES or NO is required; migrate effective resilience policy without lowering configured protection";
        return PROOF_REQUIRED;
    }
    one_util::toupper(value);
    if (value == "YES") return OK;
    if (value == "NO") return UNPROTECTED;
    error = "Native cluster ONE_DRS/ENABLED must explicitly be YES or NO";
    return PROOF_REQUIRED;
}

namespace
{
int protected_cluster(int cid)
{
    if (cid < 0) return -1;
    std::string body;
    if (!row(database, "cluster_pool", cid, -1, body) || body.empty()) return -1;
    ObjectXML cluster(body);
    std::string error;
    const int result = protection_policy(cluster, error);
    return result == OK ? 1 : result == UNPROTECTED ? 0 : -1;
}
int plan_protected(const Plan& plan)
{
    if (plan.cid() >= 0) return protected_cluster(plan.cid());
    bool protection = false;
    for (const auto& action : plan.actions())
    {
        std::string body;
        if (!row(database, "host_pool", action.host_id(), -1, body) || body.empty()) return -1;
        ObjectXML host(body);
        int cid = -1;
        if (host.xpath(cid, "/HOST/CLUSTER_ID", -1) != 0) return -1;
        int result = protected_cluster(cid);
        if (result < 0) return result;
        protection = protection || result > 0;
    }
    return protection ? 1 : 0;
}
bool read_plan(int id, Plan& plan)
{
    bool present = false;
    std::string body;
    return select_one(database, "SELECT body FROM plan_pool WHERE cid=" + std::to_string(id), body, present) &&
           present && plan.from_xml(body) == 0;
}
}

int check_plan(const Plan& plan, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    const int protection = plan_protected(plan);
    if (protection < 0) { error = "Explicit native cluster ONE_DRS/ENABLED=YES or NO is required before admission"; return PROOF_REQUIRED; }
    const auto& proof = plan.admission_proof();
    if (protection == 0 && (!proof.present() || proof.protection == "UNPROTECTED")) return UNPROTECTED;
    if (!proof.present() || proof.protection == "UNPROTECTED" ||
        proof.input.epoch != state.epoch || proof.input.instance != instance ||
        proof.input.resource_id != plan.cid() ||
        (proof.protection == "DEGRADED_RECOVERY" && (plan.cid() != -1 || proof.input.mode != "PLACE")) ||
        proof.steps != static_cast<int>(plan.actions().size()) ||
        proof.outcome_sha256 != outcome_sha256(plan) || !sha(plan.generation()))
    { error = "Protected placement requires a current native outcome-bound reserve proof"; return PROOF_REQUIRED; }
    if (state.phase != "STABLE") { error = "Native material admission is unresolved"; return STALE; }
    if (state.action_state != "NONE" || state.lease_state == "ACTIVE")
    { error = "Another protected native plan has an active admission lease"; return BUSY; }
    return OK;
}

int acquire_plan(const Plan& plan, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    const auto& proof = plan.admission_proof();
    // Execution may revisit its existing lease after an asynchronous owned
    // transition. Its original epoch is deliberately old, but no new lease is
    // acquired and INVALID/restarted/mismatched authority cannot continue.
    if (state.lease_state == "ACTIVE" && state.phase == "STABLE" &&
        state.plan_id == plan.cid() && state.generation == plan.generation() &&
        proof.present() && proof.input.instance == instance && proof.input.resource_id == plan.cid() &&
        state.input_sha == proof.input.input_sha256 && state.outcome_sha == proof.outcome_sha256 &&
        state.outcome_sha == outcome_sha256(plan) && state.protection == proof.protection &&
        state.steps == proof.steps && state.steps == static_cast<int>(plan.actions().size()))
        return OK;
    rc = check_plan(plan, error);
    if (rc != OK) return rc;
    for (size_t index = 0; index < plan.actions().size(); ++index)
    {
        const auto& action = plan.actions()[index];
        if (action.id() != static_cast<int>(index) || action.ds_id() < 0 ||
            action.vm_id() < 0 || action.host_id() < 0 ||
            (action.operation() != "deploy" && action.operation() != "migrate"))
        { error = "Native protected actions require canonical ordinals and exact resolved VM, host and datastore identities"; return STALE; }
    }
    state.lease_state = "ACTIVE";
    state.plan_id = plan.cid(); state.generation = plan.generation();
    state.input_sha = proof.input.input_sha256; state.outcome_sha = proof.outcome_sha256;
    state.protection = proof.protection; state.steps = proof.steps; state.next_action = 0;
    state.action_state = "NONE"; state.action_id = -1; state.vm_id = -1;
    state.source_host_id = -1; state.target_host_id = -1; state.datastore_id = -1; state.operation.clear();
    state.cpu = 0; state.memory = 0;
    state.cause = "NATIVE_PLAN_LEASE_ACQUIRED";
    if (!save_state(state)) { error = "Unable to persist native plan lease"; return STORAGE_ERROR; }
    return OK;
}

int begin_action(const Context& ctx, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    Plan plan;
    if (!read_plan(ctx.plan_id, plan) || plan.generation() != ctx.generation || plan.state() != PlanState::APPLYING)
    { error = "Native plan identity is no longer applying"; return STALE; }
    const int protection = plan_protected(plan);
    if (protection == 0 && (!plan.admission_proof().present() ||
        plan.admission_proof().protection == "UNPROTECTED")) return UNPROTECTED;
    if (protection < 0 || state.phase != "STABLE" || state.lease_state != "ACTIVE" ||
        state.plan_id != ctx.plan_id || state.generation != ctx.generation)
    { error = "Native protected action has no valid current plan lease"; return STALE; }
    if (state.action_state != "NONE")
    { error = "A native protected action is already admitted or needs recovery"; return BUSY; }
    if (state.next_action >= static_cast<int>(plan.actions().size()))
    { error = "Native protected plan has no remaining admission step"; return STALE; }
    const auto& action = plan.actions()[state.next_action];
    if (action.id() != ctx.action_id || action.vm_id() != ctx.vm_id || action.host_id() != ctx.target_host_id ||
        action.ds_id() != ctx.datastore_id || action.operation() != ctx.operation ||
        action.state() != PlanState::APPLYING || ctx.transition != Transition::PREPARE)
    { error = "Native action context does not match the exact next approved transition"; return STALE; }
    std::string body;
    if (!row(database, "vm_pool", ctx.vm_id, -1, body) || body.empty())
    { error = "Native action source VM is unavailable"; return STALE; }
    ObjectXML vm(body);
    float requested_cpu = 0;
    long long requested_memory = 0;
    if (vm.xpath(requested_cpu, "/VM/TEMPLATE/CPU", 0.0F) ||
        vm.xpath(requested_memory, "/VM/TEMPLATE/MEMORY", 0LL) ||
        !std::isfinite(requested_cpu) || requested_cpu <= 0 || requested_cpu * 100 > INT_MAX ||
        requested_memory <= 0 || requested_memory > LLONG_MAX / 1024)
    { error = "Native action demand is unavailable or outside the supported range"; return STALE; }
    state.cpu = static_cast<int>(requested_cpu * 100);
    state.memory = requested_memory * 1024;
    int seq = -1, current_host = -1;
    std::vector<int> sequences;
    vm.xpaths(sequences, "/VM/HISTORY_RECORDS/HISTORY/SEQ");
    for (int candidate : sequences) seq = std::max(seq, candidate);
    if (seq >= 0)
    {
        if (!row(database, "history", ctx.vm_id, seq, body) || body.empty())
        { error = "Native action source history is unavailable"; return STALE; }
        ObjectXML history(body);
        history.xpath(current_host, "/HISTORY/HID", -1);
    }
    if (ctx.operation == "deploy") current_host = -1;
    if (ctx.source_host_id != current_host)
    { error = "Native action source placement changed"; return STALE; }
    if (state.protection == "DEGRADED_RECOVERY")
    {
        int vstate = -1, lcm = -1, resched = 0;
        vm.xpath(vstate, "/VM/STATE", -1); vm.xpath(lcm, "/VM/LCM_STATE", -1);
        vm.xpath(resched, "/VM/RESCHED", 0);
        if (vstate != 3 || lcm != 16 || resched != 1 || ctx.operation != "migrate")
        { error = "Degraded admission is restricted to the existing native UNKNOWN recovery request"; return STALE; }
    }
    state.action_state = "ADMITTING"; state.action_id = ctx.action_id; state.vm_id = ctx.vm_id;
    state.source_host_id = ctx.source_host_id; state.target_host_id = ctx.target_host_id;
    state.datastore_id = ctx.datastore_id; state.operation = ctx.operation;
    state.cause = "NATIVE_ACTION_ADMISSION_STARTED";
    if (!save_state(state)) { error = "Unable to persist native action admission"; return STORAGE_ERROR; }
    return OK;
}

static int continue_existing_action(const Context& ctx, bool dispatch_only, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    if (same_action(state, ctx))
    {
        if (state.lease_state == "ACTIVE" && state.phase == "STABLE" &&
            (state.action_state == "DISPATCH_AUTHORIZED" ||
             (!dispatch_only && state.action_state == "ADMITTING")))
            return OK;
        error = dispatch_only ?
            "Native driver dispatch requires an existing durably authorized exact action lease" :
            "Native action lease is invalid or unresolved; only verified native cleanup may continue";
        return STALE;
    }
    Plan plan;
    if (read_plan(ctx.plan_id, plan) && plan.generation() == ctx.generation &&
        (!plan.admission_proof().present() || plan.admission_proof().protection == "UNPROTECTED") &&
        plan_protected(plan) == 0) return UNPROTECTED;
    error = "Native action has no existing matching reserve lease; persisted history cannot reacquire authority";
    return STALE;
}

int continue_action(const Context& ctx, std::string& error)
{
    return continue_existing_action(ctx, false, error);
}

int continue_dispatch(const Context& ctx, std::string& error)
{
    return continue_existing_action(ctx, true, error);
}

int authorize_dispatch(const Context& ctx, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    if (state.lease_state != "ACTIVE" || state.phase != "STABLE" ||
        state.action_state != "ADMITTING" || !same_action(state, ctx))
    { error = "Native material drift or prior dispatch invalidated this action admission"; return STALE; }
    state.action_state = "DISPATCH_AUTHORIZED";
    state.cause = "NATIVE_DISPATCH_AUTHORIZED_NOT_OBSERVED";
    if (!save_state(state)) { error = "Unable to persist native dispatch authorization"; return STORAGE_ERROR; }
    return OK;
}

int finish_action(const Context& ctx, bool success, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error, true);
    if (rc) return rc;
    if (!same_action(state, ctx)) { error = "Native action completion does not own this lease"; return STALE; }
    // A verified terminal native transition can reconcile its own interrupted
    // writes. It is not evidence that an unrelated failed writer is coherent.
    const bool unrelated_unknown = (state.phase != "STABLE" || poisoned) && state.uncertainty != "OWNED";
    if (success)
    {
        if (ctx.transition != Transition::COMPLETE)
        { error = "Native success requires the exact terminal completion context"; return STALE; }
        if (state.lease_state != "ACTIVE" || state.phase != "STABLE" || poisoned)
        {
            // Terminal native accounting is verified by the caller. Release
            // only the busy marker; never turn unrelated drift into success.
            state.lease_state = "INVALID";
            state.action_state = "NONE";
            state.epoch = nonce();
            state.phase = unrelated_unknown ? "UNKNOWN" : "STABLE";
            state.uncertainty = unrelated_unknown ? "UNRELATED" : "NONE";
            state.cause = unrelated_unknown ? "UNRELATED_MUTATION_REQUIRES_RECONCILIATION" :
                "NATIVE_ACTION_FINISHED_WITH_INVALID_PROTECTION";
            if (!sha(state.epoch) || !save_state(state))
            { error = "Unable to record native terminal state after invalidation"; return STORAGE_ERROR; }
            poisoned = unrelated_unknown;
            error = unrelated_unknown ? "Native action completed, but an unrelated ambiguous mutation still requires reconciliation" :
                "Native action completed after its reserve lease became invalid";
            return STALE;
        }
        if (state.action_state == "NONE" && state.next_action == ctx.action_id + 1) return OK;
        if (state.action_state != "DISPATCH_AUTHORIZED")
        { error = "Native action was not durably authorized for dispatch"; return STALE; }
        ++state.next_action;
        state.action_state = "NONE";
        state.cause = "NATIVE_ACTION_COMPLETED";
    }
    else
    {
        state.lease_state = "INVALID";
        state.action_state = "NONE";
        state.cause = "NATIVE_ACTION_FAILED_OR_CLEANED_UP";
        // This trusted callback is after native checked accounting/history
        // cleanup. It creates a new epoch, never renews the failed plan proof.
        state.epoch = nonce();
        state.phase = unrelated_unknown ? "UNKNOWN" : "STABLE";
        state.uncertainty = unrelated_unknown ? "UNRELATED" : "NONE";
        if (unrelated_unknown) state.cause = "UNRELATED_MUTATION_REQUIRES_RECONCILIATION";
    }
    if (!sha(state.epoch) || !save_state(state))
    { error = "Unable to persist native action completion"; return STORAGE_ERROR; }
    poisoned = unrelated_unknown;
    if (unrelated_unknown)
    { error = "Native cleanup finished, but an unrelated ambiguous mutation still requires reconciliation"; return STALE; }
    return OK;
}

int finish_plan(int plan_id, const std::string& generation, bool success, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    if (state.plan_id != plan_id || state.generation != generation)
    { error = "Native plan completion does not own this lease"; return STALE; }
    if (success && (state.phase != "STABLE" || state.lease_state != "ACTIVE" ||
        state.action_state != "NONE" || state.next_action != state.steps))
    { error = "Native plan cannot claim protected success with an invalid or incomplete lease"; return STALE; }
    state.lease_state = success ? "COMPLETE" : "INVALID";
    state.cause = success ? "NATIVE_PROTECTED_PLAN_COMPLETED" : "NATIVE_PLAN_INVALIDATED";
    if (!save_state(state)) { error = "Unable to persist native plan outcome"; return STORAGE_ERROR; }
    return OK;
}

void invalidate(const std::string& reason)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    std::string error;
    if (current(state, error) != OK) { poisoned = true; return; }
    state.epoch = nonce();
    if (state.lease_state != "NONE") state.lease_state = "INVALID";
    state.cause = reason.substr(0, 256);
    if (!sha(state.epoch) || !save_state(state)) poisoned = true;
}

int require_source_restore(int vm_id, int target_host_id, bool enforced, std::string& error)
{
    if (active_context && active_context->transition == Transition::CLEANUP &&
        enforced && active_context->vm_id == vm_id && active_context->operation == "migrate" &&
        target_host_id >= 0 && target_host_id == active_context->source_host_id &&
        active_context->target_host_id >= 0 && target_host_id != active_context->target_host_id)
        return OK;
    error = "Native cleanup capacity may restore only the exact original source under enforced capacity";
    return PROOF_REQUIRED;
}

int require_demand_proof(int cluster_id, int vm_id, int target_host_id,
                         bool enforced, bool increase, std::string& error)
{
    if (!increase) return OK;
    if (active_context && active_context->transition == Transition::CLEANUP)
    {
        // This is an original-source accounting restoration in a validated
        // native rollback path, not a new placement or protection grant.
        return require_source_restore(vm_id, target_host_id, enforced, error);
    }
    if (!enabled.load() || !database)
    { error = "Native reserve admission has not initialized"; return STORAGE_ERROR; }
    std::lock_guard<std::recursive_mutex> lock(guard);
    const int protection = protected_cluster(cluster_id);
    if (protection == 0) return OK;
    if (!enforced)
    {
        invalidate("EXPLICIT_NATIVE_FORCE_INVALIDATED_RESERVE");
        return OK;
    }
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    if (protection < 0 || !active_context || state.lease_state != "ACTIVE" ||
        state.action_state != "ADMITTING" || !same_action(state, *active_context) || state.vm_id != vm_id ||
        state.target_host_id != target_host_id)
    {
        error = "Protected capacity increase requires a current native OneDRS proposed-outcome proof; target fit alone is insufficient";
        return PROOF_REQUIRED;
    }
    return OK;
}

std::string status_xml()
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    std::string error;
    if (current(state, error) != OK)
        return "<ONE_DRS_ADMISSION><STATE>UNAVAILABLE</STATE>" + tag("REASON", error) + "</ONE_DRS_ADMISSION>";
    const std::string status = state.phase != "STABLE" ? "UNKNOWN" :
        (state.lease_state == "INVALID" ? "STALE" :
         (state.protection == "DEGRADED_RECOVERY" ? "DEGRADED" : "NATIVE_ONLY"));
    return "<ONE_DRS_ADMISSION>" + tag("STATE", status) + tag("EPOCH", state.epoch) +
        tag("PHASE", state.phase) + tag("UNCERTAINTY", state.uncertainty) + tag("LEASE_STATE", state.lease_state) +
        tag("ACTION_STATE", state.action_state) + tag("REASON", state.cause) +
        "<PHYSICAL_QUALIFICATION>NOT_MEASURED</PHYSICAL_QUALIFICATION></ONE_DRS_ADMISSION>";
}
}

namespace one_drs_admission
{
int raw_write(SqlDB* db, std::ostringstream& sql, const std::function<int()>& writer)
{
    if (!enabled.load() || db != database || bypass) return writer();
    // This is a conservative fallback for relation tables, federation replay
    // entry points and future unwrapped writers. It does not parse XML or infer
    // identity from SQL values. Normal canonical writers use write() above.
    static const std::regex table_pattern(
        R"(^\s*(?:INSERT(?:\s+OR\s+REPLACE)?\s+INTO|REPLACE\s+INTO|UPDATE|DELETE\s+FROM)\s+([A-Za-z_][A-Za-z0-9_]*))",
        std::regex::icase);
    std::smatch match;
    const std::string command = sql.str();
    std::string table = "UNCLASSIFIED_NATIVE_WRITE";
    if (std::regex_search(command, match, table_pattern)) table = match[1].str();
    static const std::set<std::string> nonmaterial = {
        "plan_pool", "pool_control", "host_monitoring", "vm_monitoring", "vm_showback", "logdb"
    };
    if (nonmaterial.count(table)) return writer();
    MutationScope scope(db);
    if (!material_begin(table, -1, false))
    {
        if (active_context && active_context->transition != Transition::CLEANUP) return scope.finish(-1);
        poisoned = true;
    }
    int rc;
    {
        Bypass raw_boundary;
        rc = writer();
    }
    const int result = scope.finish(rc);
    return active_context && active_context->transition == Transition::CLEANUP ? rc : result;
}
}
