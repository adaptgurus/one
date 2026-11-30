#include "OneDRSAdmission.h"
#include "OneDRSMaterial.h"
#include "OneDRSMoveCompletion.h"
#include "OneDRSOperatorJournal.h"
#include "Callbackable.h"
#include "LogDB.h"
#include "Nebula.h"
#include "NebulaUtil.h"
#include "Plan.h"
#include "RaftManager.h"
#include "NativeDriverRequest.h"
#include "OneDRSNativeContext.h"
#include "OneDRSSharedSecurity.h"
#include "VirtualMachine.h"
#include "Host.h"
#include "SqlDB.h"
#include <openssl/rand.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <climits>
#include <ctime>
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
// Set before attempting the replicated exact-intent write, so even an
// unacknowledged marker that is not yet visible bars untracked material.
bool exact_pending_local = false;
// Local exact acknowledgement custody. A control-only write is recoverable
// between two STABLE states. The only additional recoverable boundaries are
// the first intent before any material dispatch, and a successful compound
// finish after every material write has been acknowledged. This is not a
// generic historical UNKNOWN recovery record and is intentionally not
// reconstructed from persisted cause text after a process restart.
std::string control_before, control_after;
bool control_compound_boundary = false;
thread_local const PoweroffWriteScope* physical_poweroff = nullptr;
thread_local const OperatorWriteScope* operator_publication = nullptr;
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

struct ExactWrite
{
    std::string kind, closure, before_sha, after_sha;
    int oid = -1;
    long long stamp = -1;
    bool present() const { return !kind.empty(); }
    bool metadata() const { return kind == "MOVE" || kind == "MOVE_ARCHIVE" || kind == "PLAN" || kind == "OPERATOR_JOURNAL"; }
    bool may_be_absent() const { return kind == "FENCE" || kind == "CUSTODY" || metadata(); }
    bool valid() const
    {
        return (oid >= 0 || (kind == "PLAN" && oid == -1)) &&
            sha(closure) && sha(before_sha) && sha(after_sha) &&
            (((kind == "CUSTODY" || kind == "VM") && stamp > 0) ||
             (kind == "HISTORY" && stamp >= 0 && stamp <= INT_MAX) ||
             ((kind == "USER_QUOTA" || kind == "GROUP_QUOTA" ||
               kind == "FENCE" || kind == "VMGROUP" || metadata()) && stamp == 0));
    }
    std::string to_xml() const
    {
        if (!present()) return "";
        return "<EXACT_WRITE>" + tag("KIND", kind) + tag("OID", oid) +
            tag("STAMP", stamp) + tag("CLOSURE", closure) +
            tag("BEFORE_SHA256", before_sha) + tag("AFTER_SHA256", after_sha) + "</EXACT_WRITE>";
    }
};

struct State
{
    ExactWrite exact;
    std::string process, epoch, phase = "UNKNOWN", cause, uncertainty = "NONE";
    unsigned long long term = 0;
    std::string lease_state = "NONE", generation, input_sha, outcome_sha, protection;
    int plan_id = -2, next_action = 0, steps = 0;
    std::string action_state = "NONE", operation;
    int action_id = -1, vm_id = -1, source_host_id = -1, target_host_id = -1, datastore_id = -1;
    long long cpu = 0, memory = 0;
    int source_sequence = -1, target_sequence = -1;
    bool cleanup_forbidden = false;
    std::string cleanup_state = "NONE", cleanup_nonce, cleanup_owner, cleanup_operation;
    int cleanup_sequence = -1;
    std::string to_xml() const
    {
        return "<ONE_DRS_ADMISSION_STATE><VERSION>2</VERSION>" + tag("INSTANCE", process) +
            tag("TERM", term) + tag("EPOCH", epoch) + tag("PHASE", phase) + tag("CAUSE", cause) + tag("UNCERTAINTY", uncertainty) +
            "<LEASE>" + tag("STATE", lease_state) + tag("PLAN_ID", plan_id) +
            tag("GENERATION", generation) + tag("INPUT_SHA256", input_sha) +
            tag("OUTCOME_SHA256", outcome_sha) + tag("PROTECTION", protection) +
            tag("NEXT_ACTION", next_action) + tag("STEPS", steps) +
            "<ACTION>" + tag("STATE", action_state) + tag("ID", action_id) + tag("VM_ID", vm_id) +
            tag("SOURCE_HOST_ID", source_host_id) + tag("TARGET_HOST_ID", target_host_id) +
            tag("DATASTORE_ID", datastore_id) + tag("OPERATION", operation) +
            tag("CPU", cpu) + tag("MEMORY", memory) +
            tag("SOURCE_SEQUENCE", source_sequence) + tag("TARGET_SEQUENCE", target_sequence) +
            tag("CLEANUP_FORBIDDEN", cleanup_forbidden ? 1 : 0) +
            "<CLEANUP>" + tag("STATE", cleanup_state) + tag("NONCE", cleanup_nonce) +
            tag("OWNER", cleanup_owner) + tag("SEQUENCE", cleanup_sequence) +
            tag("OPERATION", cleanup_operation) + "</CLEANUP>" +
            "</ACTION></LEASE>" + exact.to_xml() + "</ONE_DRS_ADMISSION_STATE>";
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
        rc += xml.xpath(source_sequence, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/SOURCE_SEQUENCE", -1);
        rc += xml.xpath(target_sequence, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/TARGET_SEQUENCE", -1);
        int forbidden = -1;
        rc += xml.xpath(forbidden, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/CLEANUP_FORBIDDEN", -1);
        cleanup_forbidden = forbidden == 1;
        rc += xml.xpath(cleanup_state, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/CLEANUP/STATE", "");
        rc += xml.xpath(cleanup_nonce, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/CLEANUP/NONCE", "");
        rc += xml.xpath(cleanup_owner, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/CLEANUP/OWNER", "");
        rc += xml.xpath(cleanup_sequence, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/CLEANUP/SEQUENCE", -1);
        rc += xml.xpath(cleanup_operation, "/ONE_DRS_ADMISSION_STATE/LEASE/ACTION/CLEANUP/OPERATION", "");
        exact = {};
        const int exact_count = xml.count_nodes("/ONE_DRS_ADMISSION_STATE/EXACT_WRITE");
        if (exact_count != 0)
        {
            if (exact_count != 1) return false;
            rc += xml.xpath(exact.kind, "/ONE_DRS_ADMISSION_STATE/EXACT_WRITE/KIND", "");
            rc += xml.xpath(exact.oid, "/ONE_DRS_ADMISSION_STATE/EXACT_WRITE/OID", -1);
            rc += xml.xpath(exact.stamp, "/ONE_DRS_ADMISSION_STATE/EXACT_WRITE/STAMP", -1LL);
            rc += xml.xpath(exact.closure, "/ONE_DRS_ADMISSION_STATE/EXACT_WRITE/CLOSURE", "");
            rc += xml.xpath(exact.before_sha, "/ONE_DRS_ADMISSION_STATE/EXACT_WRITE/BEFORE_SHA256", "");
            rc += xml.xpath(exact.after_sha, "/ONE_DRS_ADMISSION_STATE/EXACT_WRITE/AFTER_SHA256", "");
            if (!exact.valid() || exact.before_sha == exact.after_sha ||
                phase == "STABLE" || uncertainty != "UNRELATED" ||
                lease_state == "ACTIVE") return false;
        }
        const std::set<std::string> phases = {"STABLE", "UPDATING", "UNKNOWN"};
        const std::set<std::string> leases = {"NONE", "ACTIVE", "INVALID", "COMPLETE"};
        const std::set<std::string> uncertainty_states = {"NONE", "OWNED", "UNRELATED"};
        const std::set<std::string> actions = {"NONE", "ADMITTING", "DISPATCH_AUTHORIZED", "RECOVERY_REQUIRED"};
        const std::set<std::string> cleanup_states = {"NONE", "AUTHORIZED", "DISPATCHED", "FAILED", "INVALID", "COMPLETE"};
        if (rc || version != 2 || !cleanup_states.count(cleanup_state) || forbidden < 0 || forbidden > 1 ||
            source_sequence < -1 || target_sequence < -1 ||
            (cleanup_state != "NONE" && (!sha(cleanup_nonce) || !sha(cleanup_owner) ||
             cleanup_sequence < 0 || (cleanup_operation != "DEPLOY" && cleanup_operation != "RESTORE"))) ||
            !sha(process) || !sha(epoch) || !phases.count(phase) ||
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
    // SQLite can report sqlite3_changes() from a previous write when a
    // SELECT returned no rows. Count actual callbacks, not affected rows.
    struct RowReader : single_cb<std::string>
    {
        unsigned int rows = 0;
        int callback(void* arg, int num, char** values, char** names) override
        {
            if (++rows != 1 || num != 1 || !values || !values[0]) return -1;
            return single_cb<std::string>::callback(arg, num, values, names);
        }
    } cb;
    cb.set_callback(&body);
    const int rc = db->exec_rd(sql, &cb);
    present = cb.rows == 1;
    const bool valid = rc == 0 && cb.rows <= 1;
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

bool same_term(unsigned long long term);

bool save_state(const State& state, bool insert = false,
                const std::string& expected = "")
{
    if (!same_term(state.term)) { poisoned = true; return false; }
    const auto body = state.to_xml();
    std::string prior = expected;
    bool control_only = false;
    if (!insert && prior.empty())
    {
        State previous;
        bool present = false;
        if (!control_before.empty() || !load_state(previous, present) || !present ||
            previous.exact.present() || previous.process != instance || previous.term != state.term)
        { poisoned = true; return false; }
        prior = previous.to_xml();
        control_only = !poisoned && !exact_pending_local &&
            previous.phase == "STABLE" && state.phase == "STABLE" &&
            !state.exact.present() && state.process == instance;
    }
    char* escaped = database->escape_str(body);
    if (!escaped) { poisoned = true; return false; }
    std::ostringstream sql;
    if (insert) sql << "INSERT INTO system_attributes(name,body) VALUES ('" << RECORD << "','" << escaped << "')";
    else sql << "UPDATE system_attributes SET body='" << escaped << "' WHERE name='" << RECORD << "'";
    database->free_str(escaped);
    if (!prior.empty())
    {
        if (insert) { poisoned = true; return false; }
        char* previous = database->escape_str(prior);
        if (!previous) { poisoned = true; return false; }
        sql << " AND HEX(body)=HEX('" << previous << "')";
        database->free_str(previous);
    }
    if (control_only)
    {
        control_before = prior;
        control_after = body;
        control_compound_boundary = false;
    }
    Bypass trusted_metadata;
    const int rc = database->exec_wr(sql);
    bool present = false;
    std::string actual;
    const bool read = select_one(database, std::string("SELECT body FROM system_attributes WHERE name='") + RECORD + "'", actual, present);
    if (rc || !read || !present || actual != body || !same_term(state.term))
    { poisoned = true; return false; }
    if (control_only)
    {
        control_before.clear(); control_after.clear();
        control_compound_boundary = false;
    }
    return true;
}

// Callers must hold the low guard. For opening, no material writer has
// been invoked. For closing, all material writes and their readbacks were
// acknowledged. A refused or lost acknowledgement is retained in memory
// BEFORE the CAS is submitted; no other material dispatch may bypass it.
bool save_compound_boundary(const State& proposed, const std::string& prior,
                            bool opening)
{
    State original;
    if (poisoned || exact_pending_local || !control_before.empty() ||
        !original.from_xml(prior) || original.exact.present() ||
        proposed.exact.present() || original.process != instance ||
        proposed.process != instance || original.term != proposed.term ||
        !same_term(original.term) ||
        (opening ? (original.phase != "STABLE" || proposed.phase != "UPDATING") :
                   (original.phase != "UPDATING" || proposed.phase != "STABLE")))
    {
        poisoned = true;
        return false;
    }
    control_before = prior;
    control_after = proposed.to_xml();
    control_compound_boundary = true;
    if (!save_state(proposed, false, prior)) return false;
    control_before.clear(); control_after.clear();
    control_compound_boundary = false;
    return true;
}

std::string exact_attribute(const ExactWrite& e)
{
    if (e.kind == "OPERATOR_JOURNAL") return "ONE_DRS_OPERATOR_PUBLICATIONS_V1";
    if (e.kind == "CUSTODY")
        return "ONE_DRS_SHARED_SECURITY_V1_" + std::to_string(e.oid) + '_' + std::to_string(e.stamp);
    if (e.kind == "FENCE")
        return "ONE_DRS_FENCED_RECOVERY_V1_" + e.closure + '_' + std::to_string(e.oid);
    if (e.kind == "MOVE" || e.kind == "MOVE_ARCHIVE")
        return "ONE_DRS_MOVE_V1_" + std::to_string(e.oid) +
            (e.kind == "MOVE_ARCHIVE" ? "_NONCE_" + e.closure : "");
    return "";
}

bool exact_row(const ExactWrite& e, std::string& body)
{
    if (!e.valid()) return false;
    std::ostringstream sql;
    const auto attribute = exact_attribute(e);
    if (!attribute.empty())
        sql << "SELECT body FROM system_attributes WHERE name='" << attribute << "'";
    else if (e.kind == "PLAN")
        sql << "SELECT body FROM plan_pool WHERE cid=" << e.oid;
    else if (e.kind == "VM")
        sql << "SELECT body FROM vm_pool WHERE oid=" << e.oid;
    else if (e.kind == "VMGROUP")
        sql << "SELECT body FROM vmgroup_pool WHERE oid=" << e.oid;
    else if (e.kind == "HISTORY")
        sql << "SELECT body FROM history WHERE vid=" << e.oid << " AND seq=" << e.stamp;
    else if (e.kind == "USER_QUOTA")
        sql << "SELECT body FROM user_quotas WHERE user_oid=" << e.oid;
    else if (e.kind == "GROUP_QUOTA")
        sql << "SELECT body FROM group_quotas WHERE group_oid=" << e.oid;
    else return false;
    bool present = false;
    if (!select_one(database, sql.str(), body, present) ||
        (present ? body.empty() : !e.may_be_absent())) return false;
    if (present && e.kind == "PLAN")
    {
        ObjectXML plan;
        int state = -2, cid = -2;
        if (plan.update_from_str(body) != 0 ||
            plan.xpath(state, "/PLAN/STATE", -2) != 0 ||
            plan.xpath(cid, "/PLAN/ID", -2) != 0 || cid != e.oid) return false;
        std::string indexed;
        bool found = false;
        if (!select_one(database, "SELECT state FROM plan_pool WHERE cid=" + std::to_string(e.oid),
                        indexed, found) || !found || indexed != std::to_string(state)) return false;
    }
    return true;
}

bool same_term(unsigned long long term)
{
    const auto raft = Nebula::instance().get_raftm();
    return raft && (raft->is_leader() || raft->is_solo()) &&
        static_cast<unsigned long long>(raft->get_term()) == term;
}

// A successful replicated no-op orders all preceding Raft entries before
// inspecting an uncertain original write. A read of an old local row alone
// cannot distinguish a lost acknowledgement from an unapplied log entry.
bool material_barrier(unsigned long long term)
{
    if (!same_term(term)) return false;
    std::ostringstream sql;
    sql << "UPDATE system_attributes SET body=body WHERE name='" << RECORD << "'";
    Bypass barrier;
    return database->exec_wr(sql) == 0 && same_term(term);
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
    bool reload_required = present && (state.process != instance || state.term != term ||
                                      state.exact.present() || exact_pending_local || !control_before.empty());
    const bool needs_barrier = !present || state.process != instance ||
        state.term != term || state.exact.present() || exact_pending_local || !control_before.empty();
    if (needs_barrier)
    {
        if (!material_barrier(term) || !load_state(state, present) || !same_term(term) ||
            ((exact_pending_local || !control_before.empty()) && !present))
        {
            poisoned = true;
            error = "Native material reconciliation barrier is unresolved";
            return STORAGE_ERROR;
        }
    }
    if (!control_before.empty() && present &&
        (state.process != instance || state.term != term) &&
        state.to_xml() != control_before && state.to_xml() != control_after)
    {
        // A different leader has already published a later canonical state.
        // The successful ordering barrier and old exact-byte SQL predicates
        // rule out a late control write. Reconcile that leader's actual state
        // below, including any material intent or unrelated UNKNOWN.
        control_before.clear(); control_after.clear();
        control_compound_boundary = false;
        reload_required = true;
    }
    if (!control_before.empty())
    {
        // Only the original local before/after bytes after the ordered
        // barrier can prove a control-only or recoverable compound boundary.
        // Never infer such a boundary from an arbitrary UPDATING/UNKNOWN row.
        const auto previous = state.to_xml();
        if (!present || state.exact.present() ||
            (state.phase != "STABLE" &&
             !(control_compound_boundary && state.phase == "UPDATING")) ||
            (previous != control_before && previous != control_after))
        {
            poisoned = true;
            error = "Unacknowledged control state differs from its original versions";
            return STORAGE_ERROR;
        }
        state.process = instance; state.term = term; state.epoch = nonce();
        state.phase = "STABLE"; state.uncertainty = "NONE";
        state.cause = control_compound_boundary ?
            "COMPOUND_BOUNDARY_ACK_RECONCILED_RELOAD_REQUIRED" :
            "CONTROL_ACK_RECONCILED_RELOAD_REQUIRED";
        if (state.lease_state != "NONE") state.lease_state = "INVALID";
        if (state.action_state != "NONE") state.action_state = "RECOVERY_REQUIRED";
        state.cleanup_forbidden = true;
        if (state.cleanup_state != "NONE") state.cleanup_state = "INVALID";
        if (!sha(state.epoch)) return STORAGE_ERROR;
        control_before = previous;
        control_after = state.to_xml();
        if (!save_state(state, false, previous))
        { error = "Native control acknowledgement remains unresolved"; return STORAGE_ERROR; }
        control_before.clear(); control_after.clear();
        control_compound_boundary = false;
        poisoned = false;
        reload_required = true;
    }
    else if (!present)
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
    else if (state.exact.present())
    {
        reload_required = true;
        // Only a marker installed while the entire material state was STABLE
        // can enter this path. No unrelated UNKNOWN is cleared by a receipt.
        std::string actual;
        if (!exact_row(state.exact, actual) || !same_term(term))
        {
            poisoned = true; error = "Exact original material row is unavailable"; return STORAGE_ERROR;
        }
        const auto digest = one_util::sha256_digest(actual);
        if (digest != state.exact.before_sha && digest != state.exact.after_sha)
        {
            poisoned = true; error = "Exact material row differs from both recorded versions";
            return STORAGE_ERROR;
        }
        const auto previous = state.to_xml();
        state.process = instance; state.term = term; state.epoch = nonce();
        state.phase = "STABLE"; state.uncertainty = "NONE";
        state.cause = digest == state.exact.after_sha ?
            "EXACT_NATIVE_WRITE_COMMITTED" : "EXACT_NATIVE_WRITE_NOT_APPLIED";
        state.exact = {};
        if (state.action_state != "NONE") state.action_state = "RECOVERY_REQUIRED";
        if (state.lease_state != "NONE") state.lease_state = "INVALID";
        state.cleanup_forbidden = true;
        if (state.cleanup_state != "NONE") state.cleanup_state = "INVALID";
        exact_pending_local = true;
        if (!sha(state.epoch) || !same_term(term) || !save_state(state, false, previous) || !same_term(term))
        {
            poisoned = true; error = "Exact original material reconciliation is unacknowledged";
            return STORAGE_ERROR;
        }
        exact_pending_local = false; poisoned = false;
    }
    else if (state.process != instance || state.term != term)
    {
        reload_required = true;
        const auto previous = state.to_xml();
        state.process = instance;
        state.term = term;
        state.epoch = nonce();
        state.cause = "LEADER_OR_PROCESS_CHANGED";
        if (state.phase != "STABLE") state.phase = "UNKNOWN";
        if (state.lease_state != "NONE") state.lease_state = "INVALID";
        if (state.action_state != "NONE") state.action_state = "RECOVERY_REQUIRED";
        state.cleanup_forbidden = true;
        if (state.cleanup_state != "NONE") state.cleanup_state = "INVALID";
        if (!sha(state.epoch) || !same_term(term) || !save_state(state, false, previous) || !same_term(term))
        { error = "Unable to invalidate prior native admission authority"; return STORAGE_ERROR; }
        poisoned = false;
    }
    if (exact_pending_local && !state.exact.present() && state.phase == "STABLE" &&
        state.process == instance && state.term == term && same_term(term))
    {
        // A metadata write may have restored its original ACTIVE lease in
        // the final acknowledgement. Never reuse that lease after uncertainty.
        const auto previous = state.to_xml();
        state.epoch = nonce();
        state.cause = "EXACT_ACK_RECONCILED_RELOAD_REQUIRED";
        if (state.lease_state != "NONE") state.lease_state = "INVALID";
        if (state.action_state != "NONE") state.action_state = "RECOVERY_REQUIRED";
        state.cleanup_forbidden = true;
        if (state.cleanup_state != "NONE") state.cleanup_state = "INVALID";
        if (!sha(state.epoch) || !save_state(state, false, previous))
        { poisoned = true; error = "Exact acknowledgement reconciliation remains unresolved"; return STORAGE_ERROR; }
        exact_pending_local = false;
        poisoned = false;
        reload_required = true;
    }
    if (exact_pending_local)
    {
        poisoned = true;
        error = "Original exact material write still requires reconciliation";
        return STORAGE_ERROR;
    }
    if (poisoned && !terminal_cleanup)
    { error = "Native admission persistence is ambiguous; reconciliation is required"; return STORAGE_ERROR; }
    // The caller may have loaded its native object before this commit barrier.
    // Do not let the same attempt use a pre-reconciliation snapshot.
    if (reload_required)
    { error = "Native material recovery completed; reload the original object and retry"; return STALE; }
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
                  "/HISTORY/DRIVER_REQUEST_OPERATION", "/HISTORY/DRIVER_REQUEST_RESULT", "/HISTORY/DRIVER_REQUEST_STATE",
                  "/HISTORY/DRIVER_REQUEST_LCM_STATE", "/HISTORY/DRIVER_REQUEST_PENDING"};
        if (!one_drs_material::history_default_upgrade(old_xml, new_xml, remove)) return false;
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

struct PendingInput
{
    InputBinding binding;
    std::chrono::steady_clock::time_point created;
    std::string automation_qualification_sha256;
    bool unpublishable_response = false;
};
std::map<std::string, PendingInput> inputs;
}

ContextScope::ContextScope(const Context& value): previous(active_context), context(value)
{ one_drs_admission::active_context = &context; }
ContextScope::~ContextScope() { one_drs_admission::active_context = previous; }

PoweroffWriteScope::PoweroffWriteScope(const VirtualMachine& vm, const std::string& value,
                                       const std::string& record, Mode mode, long long closed_at):
    previous(physical_poweroff), id(previous ? -1 : vm.get_oid()),
    sequence(vm.history_sequence()), stamp(vm.get_stime()), identity(value), custody(record),
    operation(mode), closure_time(closed_at)
{
    physical_poweroff = this;
}
PoweroffWriteScope::~PoweroffWriteScope() { physical_poweroff = previous; }

OperatorWriteScope::OperatorWriteScope(const VirtualMachine& vm, int group_id,
                                       const std::string& publication, const std::string& body):
    previous(operator_publication), id(previous ? -1 : vm.get_oid()), group(group_id),
    stamp(vm.get_stime()), record(publication), journal(body)
{ operator_publication = this; }
OperatorWriteScope::~OperatorWriteScope() { operator_publication = previous; }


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
    bool chain_failed() const
    {
        for (auto scope = this; scope; scope = scope->parent)
            if (scope->failed || scope->finished) return true;
        return false;
    }
    explicit Impl(SqlDB* value, bool nested): db(value), lock(guard)
    {
        active = enabled.load() && db == database;
        if (active && !nested)
        {
            const int rc = current(state, error);
            usable = rc == OK && state.phase == "STABLE";
            failed = rc == STALE;
        }
    }
};
namespace { thread_local MutationScope::Impl* transaction = nullptr; }

MutationScope::MutationScope(): impl(new Impl(nullptr, transaction != nullptr))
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
        const int rc = impl->active ? current(impl->state, impl->error) : STORAGE_ERROR;
        impl->usable = rc == OK && impl->state.phase == "STABLE";
        impl->failed = rc == STALE;
    }
    transaction = impl.get();
}

MutationScope::MutationScope(SqlDB* db): impl(new Impl(db, transaction != nullptr))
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
bool MutationScope::ready() const
{
    return impl->usable && !impl->chain_failed();
}

int MutationScope::finish(int rc)
{
    if (impl->finished) return rc == 0 && !impl->failed ? 0 : -1;
    impl->failed = impl->chain_failed() || rc != 0;
    transaction = impl->parent;
    if (impl->parent)
    {
        impl->parent->failed = impl->parent->failed || impl->failed;
    }
    else if (impl->active && impl->material)
    {
        // A failed acknowledgement detected anywhere inside the compound
        // scope cannot become a successful terminal epoch.
        if (poisoned || exact_pending_local || !control_before.empty())
            impl->failed = true;
        const auto intent = impl->state.to_xml();
        impl->state.phase = impl->failed ? "UNKNOWN" : "STABLE";
        if (!impl->failed) impl->state.uncertainty = "NONE";
        if (impl->failed)
        {
            if (impl->state.lease_state != "NONE") impl->state.lease_state = "INVALID";
            impl->state.cause = "CANONICAL_WRITE_FAILED_OR_AMBIGUOUS";
        }
        // Never replace an intervening intent or publish a successful outcome
        // after an unacknowledged nested control/material change.
        if (!impl->usable || exact_pending_local || !control_before.empty() ||
            !(impl->failed ? save_state(impl->state, false, intent) :
              save_compound_boundary(impl->state, intent, false)))
        {
            poisoned = true;
            impl->failed = true;
        }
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
// Refuse the old health/accounting fallback while an exact marker may
// exist, or if its absence cannot be established on the current leader.
bool untracked_material_allowed()
{
    State state;
    bool present = false;
    return !exact_pending_local && control_before.empty() &&
        load_state(state, present) && present &&
        !state.exact.present() && state.process == instance && same_term(state.term);
}

// The legacy health/accounting fallback cannot erase the distinction between
// an original owned failure and unrelated material drift. Record a durable
// UNKNOWN before allowing a fallback mutation, without granting any lease.
// Only an exact canonical cleanup resource can retain prior OWNED uncertainty.
bool retain_untracked_uncertainty(const std::string& table, int oid, bool typed)
{
    auto tx = outer();
    State state;
    bool present = false;
    if (!tx || tx->failed || tx->usable || !untracked_material_allowed() ||
        !load_state(state, present) || !present || state.exact.present() ||
        state.process != instance || !same_term(state.term)) return false;
    const auto previous = state.to_xml();
    const bool original_cleanup = typed && state.phase != "STABLE" &&
        state.uncertainty == "OWNED" && cleanup_resource(state, table, oid);
    state.phase = "UNKNOWN";
    if (state.lease_state != "NONE") state.lease_state = "INVALID";
    if (!original_cleanup)
    {
        state.uncertainty = "UNRELATED";
        state.cleanup_forbidden = true;
        if (state.cleanup_state != "NONE") state.cleanup_state = "INVALID";
    }
    state.epoch = nonce();
    state.cause = original_cleanup ? "ORIGINAL_CLEANUP_WITH_UNRESOLVED_MATERIAL" :
        "UNTRACKED_MUTATION_REQUIRES_RECONCILIATION";
    if (!sha(state.epoch) || !save_state(state, false, previous))
    {
        tx->failed = true;
        poisoned = true;
        return false;
    }
    tx->state = state;
    poisoned = true;
    return true;
}

bool poweroff_custody_current()
{
    if (!physical_poweroff) return true;
    const auto& p = *physical_poweroff;
    if (p.vm_id() < 0 || p.vm_stime() <= 0 || !sha(p.closure()) ||
        p.expected_custody().empty()) return false;
    std::string actual;
    bool present = false;
    std::ostringstream sql;
    sql << "SELECT body FROM system_attributes WHERE name='ONE_DRS_SHARED_SECURITY_V1_"
        << p.vm_id() << '_' << p.vm_stime() << "'";
    return select_one(database, sql.str(), actual, present) && present &&
        actual == p.expected_custody();
}

bool operator_custody_current()
{
    if (!operator_publication) return true;
    const auto& p = *operator_publication;
    if (p.vm_id() < 0 || p.group_id() < 0 || p.vm_stime() <= 0 ||
        p.publication().empty() || p.expected_journal().empty()) return false;
    std::string actual;
    bool present = false;
    return select_one(database, "SELECT body FROM system_attributes WHERE "
        "name='ONE_DRS_OPERATOR_PUBLICATIONS_V1'", actual, present) && present &&
        actual == p.expected_journal();
}

// The original material intent must still exist at SQL application time,
// not merely when the old leader enqueues the log entry. The aggregate
// derived table is deliberately non-mergeable, including when updating
// system_attributes itself (MySQL target-table restriction).
int apply_exact_sql(std::ostringstream& sql, const std::string& before,
                    const std::string& intent)
{
    char* prior = database->escape_str(before);
    char* marker = database->escape_str(intent);
    if (!prior || !marker)
    {
        if (prior) database->free_str(prior);
        if (marker) database->free_str(marker);
        return -1;
    }
    sql << " AND HEX(body)=HEX('" << prior << "')"
        << " AND (SELECT onedrs_intent_count FROM (SELECT COUNT(*) AS onedrs_intent_count"
        << " FROM system_attributes WHERE name='" << RECORD
        << "' AND HEX(body)=HEX('" << marker << "')) AS onedrs_original_intent)=1";
    database->free_str(prior); database->free_str(marker);
    return database->exec_wr(sql);
}

bool exact_write(ExactWrite marker, const std::string& expected, const std::string& body,
                 const std::function<int(const std::string&)>& writer, std::string& error,
                 bool preserve_owned_lease = false)
{
    auto tx = outer();
    if (!tx || !tx->active || !tx->usable || tx->failed || transaction->chain_failed() ||
        tx->material || poisoned || exact_pending_local || tx->state.phase != "STABLE" || tx->state.exact.present() ||
        !same_term(tx->state.term) || (expected.empty() && !marker.may_be_absent()) ||
        (body.empty() && (marker.kind != "PLAN" || expected.empty())))
    {
        error = "Exact physical write requires an isolated stable native material scope";
        return false;
    }
    marker.before_sha = one_util::sha256_digest(expected);
    marker.after_sha = one_util::sha256_digest(body);
    std::string actual;
    State observed;
    bool present = false;
    if (!marker.valid() || !load_state(observed, present) || !present ||
        observed.to_xml() != tx->state.to_xml() || !poweroff_custody_current() ||
        !operator_custody_current() ||
        !exact_row(marker, actual) || actual != expected)
    {
        error = "Exact physical write's original row or material snapshot changed";
        return false;
    }
    // No-change retry is acknowledged only after exact canonical readback.
    if (expected == body) { error.clear(); return true; }
    const auto original_state = observed.to_xml();
    const State original = tx->state;
    State pending = original;
    pending.epoch = nonce(); pending.phase = "UPDATING";
    pending.uncertainty = "UNRELATED"; pending.cause = "EXACT_NATIVE_WRITE";
    pending.exact = marker;
    if (pending.lease_state != "NONE") pending.lease_state = "INVALID";
    pending.cleanup_forbidden = true;
    if (pending.cleanup_state != "NONE") pending.cleanup_state = "INVALID";
    if (!sha(pending.epoch))
    { error = "Cannot generate exact physical material epoch"; return false; }
    const auto uncertain = [&]() {
        poisoned = true; tx->failed = true; tx->usable = false;
        error = "Exact physical material write is unacknowledged; reload and reconcile the original row";
        return false;
    };
    exact_pending_local = true;
    if (!save_state(pending, false, original_state) || !same_term(pending.term) ||
        !poweroff_custody_current() || !operator_custody_current() ||
        !exact_row(marker, actual) || actual != expected)
        return uncertain();
    int rc;
    {
        Bypass canonical_write;
        rc = writer(pending.to_xml());
    }
    if (rc != 0 || !same_term(pending.term) || !exact_row(marker, actual) || actual != body)
        return uncertain();
    const auto intent_state = pending.to_xml();
    if (marker.metadata())
    {
        // Journals and plan rows are not scheduler material. Successful
        // same-term publication must preserve the pre-existing reviewed
        // epoch/lease. An interrupted publication instead follows current(),
        // which invalidates the old lease and requires a fresh snapshot.
        pending = original;
    }
    else
    {
        if (preserve_owned_lease)
        {
            // A validated boot custody transition advances material but keeps
            // only its already-dispatched original action. The uncertain path
            // never uses this restoration: current() always invalidates it.
            const auto epoch = pending.epoch;
            pending = original;
            pending.epoch = epoch;
        }
        pending.exact = {};
        pending.phase = "STABLE"; pending.uncertainty = "NONE";
        pending.cause = "EXACT_NATIVE_WRITE_COMMITTED";
    }
    if (!save_state(pending, false, intent_state) || !same_term(pending.term)) return uncertain();
    tx->state = pending;
    exact_pending_local = false;
    error.clear(); return true;
}

int apply_exact_attribute(const ExactWrite& marker, const std::string& expected,
                          const std::string& body, const std::string& intent)
{
    const auto name = exact_attribute(marker);
    if (name.empty()) return -1;
    char* value = database->escape_str(body);
    if (!value) return -1;
    std::ostringstream sql;
    if (!expected.empty())
    {
        sql << "UPDATE system_attributes SET body='" << value << "' WHERE name='" << name << "'";
        database->free_str(value);
        return apply_exact_sql(sql, expected, intent);
    }
    char* saved = database->escape_str(intent);
    if (!saved) { database->free_str(value); return -1; }
    // INSERT SELECT is conditional on the original persisted marker and the
    // absence of this exact primary key; no REPLACE or delete is allowed.
    sql << "INSERT INTO system_attributes(name,body) SELECT '" << name << "','" << value
        << "' WHERE (SELECT onedrs_intent_count FROM (SELECT COUNT(*) AS onedrs_intent_count"
        << " FROM system_attributes WHERE name='" << RECORD << "' AND HEX(body)=HEX('"
        << saved << "')) AS onedrs_original_intent)=1"
        << " AND NOT EXISTS(SELECT name FROM system_attributes WHERE name='" << name << "')";
    database->free_str(value); database->free_str(saved);
    return database->exec_wr(sql);
}

bool material_begin(const std::string& table, int oid, bool owned, bool cleanup_owned = false)
{
    auto tx = outer();
    if (!tx || !tx->active) return true;
    if (!tx->usable || tx->failed || transaction->chain_failed()) return false;
    const auto prior = tx->state.to_xml();
    State observed;
    bool present = false;
    if (poisoned || exact_pending_local || !control_before.empty() ||
        !load_state(observed, present) || !present || observed.to_xml() != prior ||
        !same_term(tx->state.term))
    {
        tx->usable = false;
        tx->failed = true;
        return false;
    }
    if (!owned && tx->state.lease_state != "NONE") tx->state.lease_state = "INVALID";
    if (!owned && !cleanup_owned && tx->state.lease_state != "NONE")
    {
        tx->state.cleanup_forbidden = true;
        if (tx->state.cleanup_state != "NONE") tx->state.cleanup_state = "INVALID";
    }
    if ((!owned && !cleanup_owned) || !tx->material)
        tx->state.uncertainty = (owned || cleanup_owned) ? "OWNED" : "UNRELATED";
    if (!tx->material)
    {
        tx->state.epoch = nonce();
        tx->state.phase = "UPDATING";
        tx->state.cause = (owned ? "OWNED_TRANSITION:" : "MATERIAL_DRIFT:") + table + ':' + std::to_string(oid);
        if (!sha(tx->state.epoch) || !save_compound_boundary(tx->state, prior, true))
        { tx->usable = false; tx->failed = true; return false; }
        tx->material = true;
    }
    else if (tx->state.to_xml() != prior)
    {
        // Persist every change to the original compound intent before the
        // next row, including an escalation to unrelated uncertainty.
        if (!save_state(tx->state, false, prior))
        { tx->usable = false; tx->failed = true; return false; }
    }
    return true;
}
}

int write(SqlDB* db, std::ostringstream& sql, const std::string& table, int oid,
          const std::string& native_xml, int seq)
{
    if (!enabled.load() || db != database || bypass || !one_drs_material::supported_table(table))
        return physical_poweroff || operator_publication ? -1 : db->exec_wr(sql);
    MutationScope scope(db);
    auto tx = outer();
    std::string before, old_projection, new_projection, error;
    if (operator_publication)
    {
        const auto& original = *operator_publication;
        one_drs_operator::Publication record;
        const bool vm = table == "vm_pool";
        if (physical_poweroff || active_context ||
            (table != "vm_pool" && table != "vmgroup_pool") ||
            sql.str().compare(0, 7, "UPDATE ") != 0 ||
            !record.from_xml(original.publication()) ||
            record.to_xml() != original.publication() || record.state != "PREPARED" ||
            record.vm_id != original.vm_id() || record.group_id != original.group_id() ||
            oid != (vm ? record.vm_id : record.group_id) || !operator_custody_current() ||
            !row(db, table, oid, seq, before) || before.empty() || native_xml.empty())
            return scope.finish(-1);
        // Require this exact original record in the canonical bounded journal,
        // not merely a caller-provided pair of material hashes.
        ObjectXML journal(original.expected_journal());
        std::vector<xmlNodePtr> entries;
        journal.get_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/OPERATOR_PUBLICATION", entries);
        int matches = 0;
        for (const auto node : entries)
        {
            ObjectXML child(node);
            std::ostringstream xml;
            xml << child;
            one_drs_operator::Publication stored;
            if (stored.from_xml(xml.str()) && stored.to_xml() == original.publication()) ++matches;
        }
        ObjectXML::free_nodes(entries);
        if (matches != 1) return scope.finish(-1);
        const auto identity = [&](const std::string& body) {
            ObjectXML xml;
            int id = -1;
            long long stamp = -1;
            return xml.update_from_str(body) == 0 &&
                xml.xpath(id, vm ? "/VM/ID" : "/VM_GROUP/ID", -1) == 0 && id == oid &&
                (!vm || (xml.xpath(stamp, "/VM/STIME", -1LL) == 0 &&
                          stamp == original.vm_stime() && stamp > 0));
        };
        if (!identity(before) || !identity(native_xml)) return scope.finish(-1);
        if (vm)
        {
            if (!one_drs_material::project(table, before, old_projection, error) ||
                !one_drs_material::project(table, native_xml, new_projection, error))
                return scope.finish(-1);
        }
        else { old_projection = before; new_projection = native_xml; }
        const auto old_sha = one_util::sha256_digest(old_projection);
        const auto new_sha = one_util::sha256_digest(new_projection);
        const auto expected_sha = vm ? record.vm_before : record.group_before;
        const auto after_sha = vm ? record.vm_after : record.group_after;
        if ((old_sha != expected_sha && old_sha != after_sha) || new_sha != after_sha)
            return scope.finish(-1);
        // A previously acknowledged row is not replayed. The caller separately
        // verifies both canonical rows before retiring the original journal.
        if (old_sha == after_sha) return scope.finish(0);
        ExactWrite marker;
        marker.kind = vm ? "VM" : "VMGROUP";
        marker.oid = oid; marker.stamp = vm ? original.vm_stime() : 0;
        marker.closure = record.nonce;
        const bool written = exact_write(marker, before, native_xml,
            [&](const std::string& intent) { return apply_exact_sql(sql, before, intent); }, error);
        return scope.finish(written ? 0 : -1);
    }
    if (physical_poweroff)
    {
        const auto& original = *physical_poweroff;
        if (sql.str().compare(0, 7, "UPDATE ") != 0 ||
            oid != original.vm_id() || !sha(original.closure()) ||
            (table != "vm_pool" && table != "history") ||
            (table == "history" && seq != original.history_sequence()) ||
            !row(db, table, oid, seq, before) || before.empty() || native_xml.empty())
            return scope.finish(-1);
        const auto matches = [&](const std::string& body) {
            ObjectXML xml;
            if (xml.update_from_str(body) != 0) return false;
            int actual_id = -1;
            long long stamp = -1;
            const bool vm = table == "vm_pool";
            return xml.xpath(actual_id, vm ? "/VM/ID" : "/HISTORY/OID", -1) == 0 &&
                xml.xpath(stamp, vm ? "/VM/STIME" : "/HISTORY/SEQ", -1LL) == 0 &&
                actual_id == oid && stamp == (vm ? original.vm_stime() : seq);
        };
        if (!matches(before) || !matches(native_xml)) return scope.finish(-1);
        const bool retirement = original.mode() == PoweroffWriteScope::Mode::REQUEST_RETIREMENT;
        const bool publication = original.mode() == PoweroffWriteScope::Mode::VM_PUBLICATION;
        if (!retirement && !publication) return scope.finish(-1);
        // The owner object can have been loaded before another thread completed
        // a Raft reconciliation barrier. Never overwrite a newer lifecycle,
        // History, driver tombstone or unrelated native VM material.
        std::string vm_body;
        if (!row(db, "vm_pool", oid, -1, vm_body) || vm_body.empty())
            return scope.finish(-1);
        ObjectXML canonical_vm;
        if (canonical_vm.update_from_str(vm_body) != 0) return scope.finish(-1);
        int state = -1, lcm = -1, history = -1;
        long long stamp = -1;
        if (canonical_vm.xpath(state, "/VM/STATE", -1) != 0 ||
            canonical_vm.xpath(lcm, "/VM/LCM_STATE", -1) != 0 ||
            canonical_vm.xpath(history, "/VM/HISTORY_RECORDS/HISTORY/SEQ", -1) != 0 ||
            canonical_vm.xpath(stamp, "/VM/STIME", -1LL) != 0 ||
            history != original.history_sequence() || stamp != original.vm_stime())
            return scope.finish(-1);
        const bool active = state == VirtualMachine::ACTIVE && lcm == VirtualMachine::SHUTDOWN_POWEROFF;
        const bool closed = state == VirtualMachine::POWEROFF && lcm == VirtualMachine::LCM_INIT;
        if (!active && !(publication && closed)) return scope.finish(-1);
        ObjectXML old_xml, new_xml;
        if (old_xml.update_from_str(before) != 0 || new_xml.update_from_str(native_xml) != 0)
            return scope.finish(-1);
        const std::string base = table == "vm_pool" ? "/VM/HISTORY_RECORDS/HISTORY/" : "/HISTORY/";
        int old_pending = -1, new_pending = -1;
        long long old_end = -1, new_end = -1;
        if (old_xml.xpath(old_pending, (base + "DRIVER_REQUEST_PENDING").c_str(), -1) != 0 ||
            new_xml.xpath(new_pending, (base + "DRIVER_REQUEST_PENDING").c_str(), -1) != 0 ||
            old_xml.xpath(old_end, (base + "RETIME").c_str(), -1LL) != 0 ||
            new_xml.xpath(new_end, (base + "RETIME").c_str(), -1LL) != 0 ||
            (old_pending != 0 && old_pending != 1) || new_pending != 0 ||
            old_end < 0 || new_end < 0 ||
            (retirement && old_end != new_end) ||
            (publication && (original.closed_at() <= 0 ||
                new_end != original.closed_at() || old_end > new_end)))
            return scope.finish(-1);
        if (table == "vm_pool")
        {
            int next_state = -1, next_lcm = -1;
            if (new_xml.xpath(next_state, "/VM/STATE", -1) != 0 ||
                new_xml.xpath(next_lcm, "/VM/LCM_STATE", -1) != 0 ||
                (retirement && (next_state != VirtualMachine::ACTIVE ||
                    next_lcm != VirtualMachine::SHUTDOWN_POWEROFF)) ||
                (publication && (next_state != VirtualMachine::POWEROFF ||
                    next_lcm != VirtualMachine::LCM_INIT))) return scope.finish(-1);
            // Previous-state notification metadata and monitor samples are not
            // placement or custody facts. Everything else must remain exact.
            for (const auto path : {"/VM/STATE", "/VM/LCM_STATE", "/VM/PREV_STATE",
                                    "/VM/PREV_LCM_STATE", "/VM/LAST_POLL", "/VM/MONITORING"})
            {
                old_xml.remove_nodes(path); new_xml.remove_nodes(path);
            }
        }
        for (const auto& path : {base + "DRIVER_REQUEST_PENDING", base + "RETIME"})
        {
            old_xml.remove_nodes(path.c_str()); new_xml.remove_nodes(path.c_str());
        }
        std::ostringstream old_rest, new_rest;
        old_rest << old_xml; new_rest << new_xml;
        if (old_rest.str() != new_rest.str()) return scope.finish(-1);
        ExactWrite marker;
        marker.kind = table == "vm_pool" ? "VM" : "HISTORY";
        marker.oid = oid;
        marker.stamp = table == "vm_pool" ? original.vm_stime() : seq;
        marker.closure = original.closure();
        const bool written = exact_write(marker, before, native_xml,
            [&](const std::string& intent) { return apply_exact_sql(sql, before, intent); }, error);
        return scope.finish(written ? 0 : -1);
    }
    if (transaction->chain_failed() ||
        (!tx->usable && !untracked_material_allowed())) return scope.finish(-1);
    bool valid = row(db, table, oid, seq, before) &&
        one_drs_material::project(table, before, old_projection, error) &&
        one_drs_material::project(table, native_xml, new_projection, error);
    if (!valid)
    {
        // An unavailable before-image is not a nonmaterial write. Do not
        // publish it or manufacture an acknowledgement from bad projection.
        tx->failed = true;
        return scope.finish(-1);
    }
    const bool changed = old_projection != new_projection;
    const bool owned = owned_resource(tx->state, table, oid) &&
                       owner_change(tx->state, table, before, native_xml);
    if (changed && !material_begin(table, oid, owned, cleanup_resource(tx->state, table, oid)))
    {
        // Accounting cleanup/health edits must remain possible; an admission
        // context must stop before canonical writes when its guard is unusable.
        if (transaction->chain_failed() ||
            (active_context && active_context->transition != Transition::CLEANUP) ||
            !retain_untracked_uncertainty(table, oid, true)) return scope.finish(-1);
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
        tag("OUTCOME_SHA256", outcome_sha256) + tag("STEPS", steps) +
        (automation_qualification_sha256.empty() ? std::string() :
         tag("AUTOMATION_QUALIFICATION_SHA256", automation_qualification_sha256)) + "</ADMISSION_PROOF>";
}
bool Proof::from_xml(const std::string& body, std::string& error)
{
    *this = {};
    if (body.empty()) return true;
    ObjectXML xml;
    if (xml.update_from_str(body) != 0) { error = "Invalid native admission proof XML"; return false; }
    const int qualified = xml.count_nodes("/ADMISSION_PROOF/AUTOMATION_QUALIFICATION_SHA256");
    if (qualified > 1 || xml.count_nodes("/ADMISSION_PROOF/*") != 4 + qualified ||
        xml.count_nodes("/ADMISSION_PROOF/INPUT/*") != 6 ||
        xml.count_nodes("/ADMISSION_PROOF/AUTOMATION_QUALIFICATION_SHA256/*") != 0 ||
        xml.count_nodes("/ADMISSION_PROOF/AUTOMATION_QUALIFICATION_SHA256/@*") != 0)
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
    if (qualified)
        rc += xml.xpath(automation_qualification_sha256,
                       "/ADMISSION_PROOF/AUTOMATION_QUALIFICATION_SHA256", "");
    if (rc || !sha(input.nonce) || !sha(input.epoch) || !sha(input.input_sha256) ||
        !sha(input.instance) || !sha(outcome_sha256) || input.resource_id < -1 ||
        (input.mode != "PLACE" && input.mode != "OPTIMIZE") ||
        (input.mode == "PLACE" && input.resource_id != -1) ||
        (input.mode == "OPTIMIZE" && input.resource_id < 0) ||
        (protection != "PROTECTED" && protection != "DEGRADED_RECOVERY" && protection != "UNPROTECTED") ||
        steps < 0 || steps > MAX_ACTIONS ||
        (qualified && (input.mode != "OPTIMIZE" || !sha(automation_qualification_sha256))))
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

int capture_terminal_poweroff(const VirtualMachine& vm, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    const int rc = current(state, error);
    if (rc != OK) return rc;
    if (state.phase != "STABLE" || !vm.hasHistory() || !vm.is_history_open() ||
        vm.get_state() != VirtualMachine::ACTIVE ||
        vm.get_lcm_state() != VirtualMachine::SHUTDOWN_POWEROFF ||
        (vm.get_action() != VMActions::POWEROFF_ACTION &&
         vm.get_action() != VMActions::POWEROFF_HARD_ACTION &&
         vm.get_action() != VMActions::MONITOR_ACTION) ||
        vm.is_previous_history_open() || vm.cleanup_pending() ||
        vm.capacity_admission_pending() || vm.is_resched())
    {
        error = "Native terminal physical power-off intent is not settled";
        return STALE;
    }
    if (state.action_state == "NONE")
    {
        if (state.lease_state != "ACTIVE") return OK;
    }
    else if (state.lease_state != "NONE" && state.plan_id == vm.plan_id() &&
        state.generation == vm.plan_action_generation() &&
        state.action_id == vm.action_id() && state.vm_id == vm.get_oid() &&
        state.target_host_id == vm.get_hid() && state.target_sequence == vm.history_sequence() &&
        state.datastore_id == vm.get_ds_id() && state.cleanup_state == "NONE" &&
        (state.operation == "deploy" || state.operation == "migrate"))
    {
        // The ensuing custody publication invalidates the old plan. This
        // check never dispatches, restores capacity or retires its busy marker.
        return OK;
    }
    error = "Another native action owns the material admission lease";
    return BUSY;
}

int bind_input(const std::string& mode, int resource_id, const std::string& epoch,
               const std::string& native_input, InputBinding& binding, std::string& error,
               const std::string& automation_qualification_sha256)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    std::string actual;
    int rc = capture_start(actual, error);
    if (rc) return rc;
    if (actual != epoch)
    { error = "Native material facts changed while constructing scheduler input"; return STALE; }
    if ((mode != "PLACE" && mode != "OPTIMIZE") || (mode == "PLACE" ? resource_id != -1 : resource_id < 0))
    { error = "Invalid native scheduler transport identity"; return STALE; }
    if (!automation_qualification_sha256.empty() &&
        (mode != "OPTIMIZE" || !sha(automation_qualification_sha256)))
    { error = "Invalid native optimizer qualification identity"; return STALE; }
    const auto now = std::chrono::steady_clock::now();
    for (auto it = inputs.begin(); it != inputs.end();)
    {
        if (now - it->second.created > std::chrono::minutes(15)) it = inputs.erase(it);
        else ++it;
    }
    if (inputs.size() >= 128) { error = "Native scheduler input correlation limit reached"; return BUSY; }
    binding = {nonce(), epoch, one_util::sha256_digest(native_input), instance, mode, resource_id};
    if (!sha(binding.nonce)) { error = "Unable to create native input nonce"; return STORAGE_ERROR; }
    inputs.emplace(binding.nonce, PendingInput{binding, now, automation_qualification_sha256});
    return OK;
}

void abandon_input(const InputBinding& binding)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    const auto found = inputs.find(binding.nonce);
    if (found != inputs.end() && found->second.binding.to_xml() == binding.to_xml())
    {
        inputs.erase(found);
    }
}

void reject_unbound_qualified_optimizer_response(int resource_id)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    for (auto& entry : inputs)
    {
        auto& pending = entry.second;
        if (pending.binding.mode == "OPTIMIZE" && pending.binding.resource_id == resource_id &&
            !pending.automation_qualification_sha256.empty())
            pending.unpublishable_response = true;
    }
}

int accept_response(const std::string& mode, int resource_id, const Proof& proof,
                    const std::string& outcome, std::string& error,
                    const std::function<bool(const std::string&, std::string&)>& verify_qualification)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc;
    const auto found = inputs.find(proof.input.nonce);
    if (found == inputs.end())
    {
        if (mode == "OPTIMIZE" && verify_qualification)
            reject_unbound_qualified_optimizer_response(resource_id);
        error = "Native optimizer response has no current input binding";
        return STALE;
    }
    const auto binding = found->second.binding;
    if (verify_qualification && (binding.mode != mode || binding.resource_id != resource_id))
    {
        // A malformed ordinary transport cannot consume another resource's
        // original. Its own qualified inputs are ambiguous, so retain them
        // without allowing a later result to publish silently.
        if (mode == "OPTIMIZE") reject_unbound_qualified_optimizer_response(resource_id);
        error = "Native optimizer response belongs to another transport resource";
        return STALE;
    }
    const auto expected_qualification = found->second.automation_qualification_sha256;
    const bool unpublishable = found->second.unpublishable_response;
    const bool expired = std::chrono::steady_clock::now() - found->second.created > std::chrono::minutes(15);
    inputs.erase(found); // a response correlation is consumed once, including a stale response
    if (unpublishable || expired || state.phase != "STABLE" || state.action_state != "NONE" || state.lease_state == "ACTIVE" ||
        proof.input.to_xml() != binding.to_xml() || binding.mode != mode || binding.resource_id != resource_id ||
        binding.epoch != state.epoch || binding.instance != instance ||
        !sha(outcome) || outcome != proof.outcome_sha256 ||
        proof.automation_qualification_sha256 != expected_qualification)
    { error = "Native optimizer response is stale or does not bind the emitted action outcome"; return STALE; }
    if (!expected_qualification.empty() && !verify_qualification)
    {
        error = "Native qualified optimizer response requires current runtime and policy verification";
        return PROOF_REQUIRED;
    }
    if (verify_qualification && !verify_qualification(expected_qualification, error))
    {
        if (error.empty()) error = "Native optimizer qualification is no longer current";
        return STALE;
    }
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
    state.source_sequence = -1; state.target_sequence = -1;
    state.cleanup_forbidden = false; state.cleanup_state = "NONE";
    state.cleanup_nonce.clear(); state.cleanup_owner.clear(); state.cleanup_operation.clear();
    state.cleanup_sequence = -1;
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
    if (seq == INT_MAX)
    { error = "Native history sequence is exhausted"; return STALE; }
    state.source_sequence = seq;
    state.target_sequence = seq + 1;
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

namespace
{
bool cleanup_identity_matches(const State& state, const Context& ctx,
                              const CleanupIdentity& identity)
{
    return same_action(state, ctx) && sha(identity.nonce) && sha(identity.owner) &&
        state.cleanup_nonce == identity.nonce && state.cleanup_owner == identity.owner &&
        identity.owner == instance && state.cleanup_sequence == identity.sequence;
}

// The low guard is held. Read canonical rows only; never acquire a native
// object here. The caller retains its VM and group locks throughout recovery.
bool cleanup_rows(const State& state, bool restored, std::string& vm_body,
                  std::string& history_body, std::string& error)
{
    const auto refuse = [&](const std::string& why)
    { error = "Native source cleanup refused: " + why; return false; };
    using one_drs_move_completion::exact_number;
    using one_drs_move_completion::exact_text;
    if (state.operation != "migrate" || state.source_host_id < 0 || state.target_host_id < 0 ||
        state.source_host_id == state.target_host_id || state.source_sequence < 0 ||
        state.source_sequence == INT_MAX ||
        state.target_sequence != state.source_sequence + 1 || state.target_sequence == INT_MAX ||
        (restored && state.cleanup_sequence != state.target_sequence + 1) ||
        state.datastore_id < 0)
        return refuse("original placement identity is incomplete");
    if (!row(database, "vm_pool", state.vm_id, -1, vm_body) || vm_body.empty())
        return refuse("VM row is unavailable");
    ObjectXML vm(vm_body);
    int sequence = -1, vid = -1;
    const int expected_sequence = restored ? state.cleanup_sequence : state.target_sequence;
    if (!exact_number(vm, "/VM/ID", vid) || vid != state.vm_id ||
        vm.count_nodes("/VM/HISTORY_RECORDS/HISTORY") != 1 ||
        !exact_number(vm, "/VM/HISTORY_RECORDS/HISTORY/SEQ", sequence) ||
        sequence != expected_sequence ||
        !row(database, "history", state.vm_id, sequence, history_body) || history_body.empty())
        return refuse("current canonical history sequence changed");
    ObjectXML history(history_body);
    int current_hid = -1, current_ds = -1, pending = -1, current_vid = -1;
    int current_seq = -1, current_cid = -1, embedded_hid = -1, embedded_ds = -1;
    int embedded_cid = -1, embedded_vid = -1;
    if (!exact_number(history, "/HISTORY/OID", current_vid) || current_vid != state.vm_id ||
        !exact_number(history, "/HISTORY/SEQ", current_seq) || current_seq != sequence ||
        !exact_number(history, "/HISTORY/HID", current_hid) ||
        !exact_number(history, "/HISTORY/DS_ID", current_ds) ||
        !exact_number(history, "/HISTORY/CID", current_cid) || current_cid < 0 ||
        !exact_number(history, "/HISTORY/DRIVER_REQUEST_PENDING", pending) ||
        !exact_number(vm, "/VM/HISTORY_RECORDS/HISTORY/OID", embedded_vid) ||
        !exact_number(vm, "/VM/HISTORY_RECORDS/HISTORY/HID", embedded_hid) ||
        !exact_number(vm, "/VM/HISTORY_RECORDS/HISTORY/DS_ID", embedded_ds) ||
        !exact_number(vm, "/VM/HISTORY_RECORDS/HISTORY/CID", embedded_cid) ||
        embedded_vid != current_vid || embedded_hid != current_hid ||
        embedded_ds != current_ds || embedded_cid != current_cid ||
        current_hid != (restored ? state.source_host_id : state.target_host_id) ||
        current_ds != state.datastore_id || pending != 0)
        return refuse("source/destination, datastore or outstanding driver request changed");
    std::string count;
    bool count_present = false;
    if (!select_one(database, "SELECT COUNT(*) FROM history WHERE vid=" +
                    std::to_string(state.vm_id) + " AND seq>" +
                    std::to_string(sequence), count, count_present) ||
        !count_present || count != "0")
        return refuse("a later or partially published History cannot be ruled out");

    std::string failed_body, source_body;
    if (!row(database, "history", state.vm_id, state.target_sequence, failed_body) || failed_body.empty() ||
        !row(database, "history", state.vm_id, state.source_sequence, source_body) || source_body.empty())
        return refuse("original source or failed target history is unavailable");
    ObjectXML failed(failed_body), source(source_body);
    int pid = -2, aid = -1, target_hid = -1, target_ds = -1, source_hid = -1, source_ds = -1;
    int failed_pending = -1, origin = -1, origin_lcm = -1;
    int failed_vid = -1, failed_seq = -1, failed_cid = -1;
    int source_vid = -1, source_seq = -1, source_cid = -1;
    long long closed = 0;
    std::string token;
    if (!exact_number(failed, "/HISTORY/OID", failed_vid) || failed_vid != state.vm_id ||
        !exact_number(failed, "/HISTORY/SEQ", failed_seq) || failed_seq != state.target_sequence ||
        !exact_number(failed, "/HISTORY/CID", failed_cid) || failed_cid != current_cid ||
        !exact_number(source, "/HISTORY/OID", source_vid) || source_vid != state.vm_id ||
        !exact_number(source, "/HISTORY/SEQ", source_seq) || source_seq != state.source_sequence ||
        !exact_number(source, "/HISTORY/CID", source_cid) || source_cid != current_cid ||
        !exact_number(failed, "/HISTORY/PLAN_ID", pid) ||
        !exact_number(failed, "/HISTORY/ACTION_ID", aid) ||
        !exact_text(failed, "/HISTORY/PLAN_ACTION_GENERATION", state.generation) ||
        !exact_number(failed, "/HISTORY/HID", target_hid) ||
        !exact_number(failed, "/HISTORY/DS_ID", target_ds) ||
        failed.xpath(token, "/HISTORY/DRIVER_REQUEST_TOKEN", "") != 0 ||
        !exact_text(failed, "/HISTORY/DRIVER_REQUEST_TOKEN", token) ||
        !exact_text(failed, "/HISTORY/DRIVER_REQUEST_OWNER", one_drs_driver::instance()) ||
        !exact_text(failed, "/HISTORY/DRIVER_REQUEST_OPERATION", "TRANSFER") ||
        !exact_text(failed, "/HISTORY/DRIVER_REQUEST_RESULT", "FAILURE") ||
        !exact_number(failed, "/HISTORY/DRIVER_REQUEST_PENDING", failed_pending) ||
        !exact_number(failed, "/HISTORY/ETIME", closed) ||
        !exact_number(failed, "/HISTORY/ENFORCED_ADMISSION_STATE", origin) ||
        !exact_number(failed, "/HISTORY/ENFORCED_ADMISSION_LCM_STATE", origin_lcm) ||
        !exact_number(source, "/HISTORY/HID", source_hid) ||
        !exact_number(source, "/HISTORY/DS_ID", source_ds) ||
        pid != state.plan_id || aid != state.action_id ||
        target_hid != state.target_host_id || target_ds != state.datastore_id ||
        source_hid != state.source_host_id || source_ds != state.datastore_id ||
        !sha(token) || failed_pending != 0 || closed <= 0 ||
        origin != VirtualMachine::ACTIVE || origin_lcm != VirtualMachine::RUNNING)
        return refuse("the exact original transfer failure was not acknowledged in this process");

    float requested_cpu = 0;
    long long requested_memory = 0;
    if (vm.xpath(requested_cpu, "/VM/TEMPLATE/CPU", 0.0F) != 0 ||
        vm.xpath(requested_memory, "/VM/TEMPLATE/MEMORY", 0LL) != 0 ||
        !std::isfinite(requested_cpu) || requested_cpu <= 0 ||
        static_cast<double>(requested_cpu * 100.0F) > INT_MAX ||
        requested_memory <= 0 || requested_memory > LLONG_MAX / 1024 ||
        static_cast<int>(requested_cpu * 100) != state.cpu ||
        requested_memory * 1024 != state.memory)
        return refuse("native VM demand changed");
    for (const auto host_id : {state.source_host_id, state.target_host_id})
    {
        std::string body;
        if (!row(database, "host_pool", host_id, -1, body) || body.empty())
            return refuse("source or target host is unavailable");
        const bool source_host = host_id == state.source_host_id;
        std::string canonical;
        if (!one_drs_move_completion::host_row(body, host_id, current_cid, state.vm_id,
                source_host, state.cpu, state.memory, canonical))
            return refuse("original source accounting is not owned or target accounting remains");
        if (source_host)
        {
            ObjectXML host(body);
            int health = -1;
            if (!exact_number(host, "/HOST/STATE", health) || health != Host::MONITORED)
                return refuse("original source health is uncertain");
        }
    }
    if (restored)
    {
        int restored_pid = -2, restored_aid = -1;
        if (!exact_number(history, "/HISTORY/PLAN_ID", restored_pid) ||
            !exact_number(history, "/HISTORY/ACTION_ID", restored_aid) ||
            restored_pid != state.plan_id || restored_aid != state.action_id ||
            !exact_text(history, "/HISTORY/PLAN_ACTION_GENERATION", state.generation) ||
            !exact_text(history, "/HISTORY/ONE_DRS_CLEANUP_NONCE", state.cleanup_nonce) ||
            !exact_text(history, "/HISTORY/ONE_DRS_CLEANUP_OWNER", state.cleanup_owner))
            return refuse("restored source history has a different cleanup identity");
        std::string vm_material, history_material;
        if (!one_drs_move_completion::cleanup_marker_pair(vm_body, history_body,
                state.vm_id, state.cleanup_sequence, state.cleanup_nonce,
                state.cleanup_owner, false, vm_material, history_material))
            return refuse("restored source VM and History copies disagree");
    }
    error.clear();
    return true;
}

bool cleanup_plan_current(const State& state)
{
    Plan plan;
    std::string index;
    bool present = false;
    return read_plan(state.plan_id, plan) && plan.cid() == state.plan_id &&
        plan.generation() == state.generation &&
        select_one(database, "SELECT state FROM plan_pool WHERE cid=" +
                   std::to_string(state.plan_id), index, present) && present &&
        index == std::to_string(static_cast<int>(plan.state())) &&
        state.action_id >= 0 && state.action_id < static_cast<int>(plan.actions().size()) &&
        plan.actions()[state.action_id].id() == state.action_id &&
        plan.actions()[state.action_id].vm_id() == state.vm_id &&
        plan.actions()[state.action_id].host_id() == state.target_host_id &&
        plan.actions()[state.action_id].ds_id() == state.datastore_id &&
        plan.actions()[state.action_id].operation() == "migrate";
}
}

int begin_cleanup(const Context& ctx, int restored_sequence,
                  CleanupIdentity& identity, std::string& error)
{
    identity = {};
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error, true);
    if (rc != OK) return rc;
    if (!same_action(state, ctx) || ctx.transition != Transition::CLEANUP ||
        ((state.phase != "STABLE" || poisoned) && state.uncertainty != "OWNED") ||
        state.lease_state != "INVALID" || state.action_state != "DISPATCH_AUTHORIZED" ||
        state.cleanup_forbidden || !cleanup_plan_current(state) ||
        state.target_sequence < 0 || state.target_sequence == INT_MAX ||
        restored_sequence != state.target_sequence + 1 ||
        (state.cleanup_state != "NONE" && state.cleanup_state != "AUTHORIZED" && state.cleanup_state != "FAILED"))
    { error = "Original failed native action cannot mint source cleanup authority"; return STALE; }
    bool restored = state.cleanup_state == "FAILED";
    if (state.cleanup_state == "AUTHORIZED")
    {
        std::string body;
        if (!row(database, "vm_pool", state.vm_id, -1, body) || body.empty())
        { error = "Source cleanup VM publication is unavailable"; return STORAGE_ERROR; }
        ObjectXML current_vm(body);
        std::vector<int> sequences;
        current_vm.xpaths(sequences, "/VM/HISTORY_RECORDS/HISTORY/SEQ");
        int sequence = -1;
        for (int item : sequences) sequence = std::max(sequence, item);
        restored = sequence == state.cleanup_sequence;
    }
    std::string vm_body, history_body;
    if (!cleanup_rows(state, restored, vm_body, history_body, error)) return STALE;
    ObjectXML vm(vm_body), history(history_body);
    int state_vm = -1, lcm = -1, action = -1;
    vm.xpath(state_vm, "/VM/STATE", -1); vm.xpath(lcm, "/VM/LCM_STATE", -1);
    if (state_vm != VirtualMachine::ACTIVE)
    { error = "Source cleanup requires an active native recovery state"; return STALE; }
    if (state.cleanup_state == "FAILED")
    {
        std::string result, owner;
        history.xpath(result, "/HISTORY/DRIVER_REQUEST_RESULT", "");
        history.xpath(owner, "/HISTORY/DRIVER_REQUEST_OWNER", "");
        if (result != "FAILURE" || owner != one_drs_driver::instance() ||
            (lcm != VirtualMachine::BOOT_FAILURE && lcm != VirtualMachine::BOOT_MIGRATE_FAILURE))
        { error = "A source cleanup retry needs its own acknowledged prior failure"; return STALE; }
    }
    else if (restored)
    {
        if (lcm != VirtualMachine::PROLOG_MIGRATE && lcm != VirtualMachine::BOOT &&
            lcm != VirtualMachine::BOOT_MIGRATE && lcm != VirtualMachine::BOOT_FAILURE &&
            lcm != VirtualMachine::BOOT_MIGRATE_FAILURE)
        { error = "Unused source cleanup publication is outside its exact native state"; return STALE; }
    }
    else if (lcm != VirtualMachine::PROLOG_MIGRATE_FAILURE)
    { error = "Source cleanup is restricted to the failed native cold-transfer state"; return STALE; }
    history.xpath(action, "/HISTORY/ACTION", -1);
    if (state.cleanup_state == "NONE")
    {
        state.cleanup_nonce = nonce();
        state.cleanup_owner = instance;
        state.cleanup_sequence = restored_sequence;
        state.cleanup_operation = (action == VMActions::POFF_MIGRATE_ACTION ||
                                   action == VMActions::POFF_HARD_MIGRATE_ACTION) ? "DEPLOY" : "RESTORE";
    }
    // The cleanup lifecycle keeps its identity across an explicitly requested
    // retry. Each actual driver attempt receives a new independently correlated
    // ticket, and a missing reply can never enter FAILED or be retried here.
    state.cleanup_state = "AUTHORIZED";
    state.phase = "STABLE"; state.uncertainty = "NONE"; state.epoch = nonce();
    state.cause = "NATIVE_ORIGINAL_SOURCE_CLEANUP_AUTHORIZED";
    if (!sha(state.cleanup_nonce) || !sha(state.epoch) || !save_state(state))
    { error = "Unable to persist source-only cleanup authority"; return STORAGE_ERROR; }
    poisoned = false;
    identity = {state.cleanup_nonce, state.cleanup_owner, state.cleanup_sequence};
    return OK;
}

int continue_cleanup(const Context& ctx, const CleanupIdentity& identity, std::string& error,
                     bool unused_only)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc != OK) return rc;
    if (!cleanup_identity_matches(state, ctx, identity) || state.cleanup_forbidden ||
        state.phase != "STABLE" || state.lease_state != "INVALID" ||
        state.action_state != "DISPATCH_AUTHORIZED" || !cleanup_plan_current(state) ||
        (state.cleanup_state != "AUTHORIZED" &&
         (unused_only || state.cleanup_state != "DISPATCHED")))
    { error = "Original-source cleanup authority is no longer current"; return STALE; }
    std::string vm_body, history_body;
    return cleanup_rows(state, true, vm_body, history_body, error) ? OK : STALE;
}

int authorize_cleanup_dispatch(const Context& ctx, const CleanupIdentity& identity,
                               const std::string& operation, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc != OK) return rc;
    if (!cleanup_identity_matches(state, ctx, identity) || state.cleanup_forbidden ||
        state.phase != "STABLE" || state.lease_state != "INVALID" ||
        state.action_state != "DISPATCH_AUTHORIZED" || !cleanup_plan_current(state) ||
        state.cleanup_state != "AUTHORIZED" || operation != state.cleanup_operation)
    { error = "Source cleanup dispatch does not match its unused native authority"; return STALE; }
    std::string vm_body, history_body;
    if (!cleanup_rows(state, true, vm_body, history_body, error)) return STALE;
    ObjectXML vm(vm_body);
    int state_vm = -1, lcm = -1;
    vm.xpath(state_vm, "/VM/STATE", -1); vm.xpath(lcm, "/VM/LCM_STATE", -1);
    if (state_vm != VirtualMachine::ACTIVE ||
        (operation == "RESTORE" ? lcm != VirtualMachine::BOOT_MIGRATE :
         operation == "DEPLOY" ? lcm != VirtualMachine::BOOT : true))
    { error = "Source cleanup dispatch is outside its exact native boot state"; return STALE; }
    state.cleanup_state = "DISPATCHED";
    state.cause = "SOURCE_CLEANUP_DISPATCH_AUTHORIZED_NOT_OBSERVED";
    if (!save_state(state))
    { error = "Source cleanup dispatch authority could not be persisted"; return STORAGE_ERROR; }
    return OK;
}

int finish_cleanup(const VirtualMachine& locked_vm, const Context& ctx,
                   const CleanupIdentity& identity, bool success,
                   const std::function<int()>& persist_terminal, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error, true);
    if (rc != OK) return rc;
    if (!cleanup_identity_matches(state, ctx, identity) || state.cleanup_forbidden ||
        state.lease_state != "INVALID" || !cleanup_plan_current(state) ||
        !((state.action_state == "DISPATCH_AUTHORIZED" && state.cleanup_state == "DISPATCHED") ||
          (success && state.action_state == "NONE" && state.cleanup_state == "COMPLETE")) ||
        ((state.phase != "STABLE" || poisoned) && state.uncertainty != "OWNED"))
    { error = "Source cleanup terminal authority is stale or has unrelated uncertainty"; return STALE; }
    std::string vm_body, history_body;
    if (!cleanup_rows(state, true, vm_body, history_body, error)) return STALE;
    ObjectXML vm(vm_body), history(history_body);
    int state_vm = -1, lcm = -1;
    std::string token;
    long long stime = -1, etime = -1;
    using one_drs_move_completion::exact_number;
    using one_drs_move_completion::exact_text;
    if (!exact_number(vm, "/VM/STATE", state_vm) ||
        !exact_number(vm, "/VM/LCM_STATE", lcm) ||
        !exact_text(history, "/HISTORY/DRIVER_REQUEST_RESULT", success ? "SUCCESS" : "FAILURE") ||
        !exact_text(history, "/HISTORY/DRIVER_REQUEST_OWNER", one_drs_driver::instance()) ||
        !exact_text(history, "/HISTORY/DRIVER_REQUEST_OPERATION", state.cleanup_operation) ||
        history.xpath(token, "/HISTORY/DRIVER_REQUEST_TOKEN", "") != 0 ||
        !exact_text(history, "/HISTORY/DRIVER_REQUEST_TOKEN", token) ||
        !sha(token) || state_vm != VirtualMachine::ACTIVE ||
        (success ? (lcm != VirtualMachine::RUNNING ||
            !exact_number(history, "/HISTORY/STIME", stime) || stime <= 0 ||
            !exact_number(history, "/HISTORY/ETIME", etime) || etime != 0) :
         (lcm != VirtualMachine::BOOT_FAILURE && lcm != VirtualMachine::BOOT_MIGRATE_FAILURE)))
    { error = "Source cleanup lacks its exact acknowledged terminal driver outcome"; return STALE; }
    // The callback may only write the original locked VM incarnation. Compare
    // its material before allowing writes, not just after the callback.
    std::string before_vm, before_history, locked_body, locked_history;
    std::string locked_vm_material, locked_history_material;
    locked_vm.to_xml(locked_body);
    locked_vm.native_history_xml(locked_history);
    if (!one_drs_move_completion::cleanup_marker_pair(vm_body, history_body,
            state.vm_id, state.cleanup_sequence, state.cleanup_nonce,
            state.cleanup_owner, false, before_vm, before_history) ||
        !one_drs_move_completion::cleanup_marker_pair(locked_body, locked_history,
            state.vm_id, state.cleanup_sequence, state.cleanup_nonce,
            state.cleanup_owner, false, locked_vm_material, locked_history_material) ||
        before_vm != locked_vm_material || before_history != locked_history_material)
    { error = "Original restored source VM and locked native material disagree"; return STALE; }
    if (success)
    {
        const auto term = state.term;
        if (!persist_terminal)
        { error = "Source cleanup requires durable marker retirement"; return STORAGE_ERROR; }
        auto cleanup = ctx;
        cleanup.transition = Transition::CLEANUP;
        ContextScope owner_scope(cleanup);
        MutationScope mutation;
        const int canonical_rc = persist_terminal(); // Already locked VM/history only.
        const int scope_rc = mutation.finish(canonical_rc);
        if (canonical_rc != 0)
        { error = "Source cleanup marker retirement remains unresolved"; return STORAGE_ERROR; }
        // An ambiguous compound acknowledgement must be ordered before
        // readback; neither a stale local view nor a callback return alone
        // is sufficient to clear original uncertainty.
        if (scope_rc != 0 && !material_barrier(term))
        { error = "Source cleanup acknowledgement barrier is unresolved"; return STORAGE_ERROR; }
        bool present = false;
        std::string after_vm, after_history, verified_vm, verified_history;
        if (!same_term(term) || exact_pending_local || !control_before.empty() ||
            !load_state(state, present) || !present || state.exact.present() ||
            state.process != instance || state.term != term ||
            !cleanup_identity_matches(state, ctx, identity) || state.cleanup_forbidden ||
            state.lease_state != "INVALID" || !cleanup_plan_current(state) ||
            !((state.action_state == "DISPATCH_AUTHORIZED" && state.cleanup_state == "DISPATCHED") ||
              (state.action_state == "NONE" && state.cleanup_state == "COMPLETE")) ||
            ((state.phase != "STABLE" || poisoned || scope_rc != 0) &&
             state.uncertainty != "OWNED") ||
            !cleanup_rows(state, true, verified_vm, verified_history, error) ||
            !one_drs_move_completion::cleanup_marker_pair(verified_vm, verified_history,
                state.vm_id, state.cleanup_sequence, state.cleanup_nonce,
                state.cleanup_owner, true, after_vm, after_history) ||
            before_vm != after_vm || before_history != after_history)
        { error = "Source cleanup metadata retirement remains unresolved"; return STORAGE_ERROR; }
    }
    const auto previous = state.to_xml();
    const bool stable_before = state.phase == "STABLE" && !poisoned;
    state.cleanup_state = success ? "COMPLETE" : "FAILED";
    if (success) state.action_state = "NONE";
    state.lease_state = "INVALID";
    state.phase = "STABLE";
    state.uncertainty = "NONE";
    state.epoch = nonce();
    state.cause = success ? "ORIGINAL_SOURCE_RESTORED_RESERVE_INVALID" :
                            "ORIGINAL_SOURCE_CLEANUP_FAILED_RETRY_REQUIRED";
    State observed;
    bool present = false;
    if (!sha(state.epoch) || !load_state(observed, present) || !present ||
        observed.to_xml() != previous ||
        !(stable_before ? save_state(state) : save_state(state, false, previous)))
    { error = "Source cleanup terminal acknowledgement could not be persisted"; return STORAGE_ERROR; }
    poisoned = false;
    return OK;
}


int retire_canceled_action(const VirtualMachine& locked_vm, std::string& error)
{
    // Metadata retirement only. No driver is dispatched, no canonical resource
    // is repaired here, and an old generation can never regain reserve proof.
    if (!locked_vm.hasHistory() || locked_vm.driver_request_pending() ||
        locked_vm.cleanup_pending() || locked_vm.capacity_admission_pending() ||
        locked_vm.is_previous_history_open()) return UNPROTECTED;
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error, true);
    if (rc != OK) return rc;
    if (state.vm_id != locked_vm.get_oid() || state.action_state == "NONE" ||
        state.lease_state == "NONE") return UNPROTECTED;
    const auto refuse = [&](const std::string& reason)
    { error = "Native canceled-action retirement refused: " + reason; return STALE; };
    if (state.lease_state != "INVALID" || state.cleanup_state != "NONE" ||
        state.target_sequence < 0 || state.target_sequence == INT_MAX)
        return refuse("the exact action has not reached verified pre-driver cancellation");
    std::string body, failed_body, current_body;
    if (!row(database, "vm_pool", state.vm_id, -1, body) || body.empty() ||
        !row(database, "history", state.vm_id, state.target_sequence, failed_body) || failed_body.empty())
        return refuse("canonical VM or canceled target history is unavailable");
    ObjectXML vm(body), failed(failed_body);
    std::vector<int> sequences;
    vm.xpaths(sequences, "/VM/HISTORY_RECORDS/HISTORY/SEQ");
    int sequence = -1;
    for (int item : sequences) sequence = std::max(sequence, item);
    const bool deploy = state.operation == "deploy";
    if (sequence != (deploy ? state.target_sequence : state.target_sequence + 1) ||
        sequence != locked_vm.history_sequence() ||
        !row(database, "history", state.vm_id, sequence, current_body) || current_body.empty())
        return refuse("source publication sequence changed");
    ObjectXML history(current_body);
    int pid = -2, aid = -1, target = -1, ds = -1, current_hid = -1, current_ds = -1;
    int origin = -1, origin_lcm = -1, vstate = -1, lcm = -1, pending = -1;
    long long closed = 0;
    std::string generation, ticket, current_ticket, cleanup_nonce;
    failed.xpath(pid, "/HISTORY/PLAN_ID", -2); failed.xpath(aid, "/HISTORY/ACTION_ID", -1);
    failed.xpath(generation, "/HISTORY/PLAN_ACTION_GENERATION", "");
    if (generation.empty()) failed.xpath(generation, "/HISTORY/CHECKED_PLAN_GENERATION", "");
    failed.xpath(target, "/HISTORY/HID", -1); failed.xpath(ds, "/HISTORY/DS_ID", -1);
    failed.xpath(origin, "/HISTORY/ENFORCED_ADMISSION_STATE", -1);
    failed.xpath(origin_lcm, "/HISTORY/ENFORCED_ADMISSION_LCM_STATE", -1);
    failed.xpath(closed, "/HISTORY/ETIME", 0LL);
    failed.xpath(ticket, "/HISTORY/DRIVER_REQUEST_TOKEN", "");
    failed.xpath(pending, "/HISTORY/DRIVER_REQUEST_PENDING", 0);
    history.xpath(current_hid, "/HISTORY/HID", -1); history.xpath(current_ds, "/HISTORY/DS_ID", -1);
    history.xpath(current_ticket, "/HISTORY/DRIVER_REQUEST_TOKEN", "");
    history.xpath(cleanup_nonce, "/HISTORY/ONE_DRS_CLEANUP_NONCE", "");
    vm.xpath(vstate, "/VM/STATE", -1); vm.xpath(lcm, "/VM/LCM_STATE", -1);
    const bool unplaced = (origin == VirtualMachine::HOLD || origin == VirtualMachine::PENDING) &&
                          origin_lcm == VirtualMachine::LCM_INIT;
    const bool running = origin == VirtualMachine::ACTIVE &&
                         (origin_lcm == VirtualMachine::RUNNING || origin_lcm == VirtualMachine::UNKNOWN);
    const bool offline = (origin == VirtualMachine::POWEROFF || origin == VirtualMachine::SUSPENDED) &&
                         origin_lcm == VirtualMachine::LCM_INIT;
    if (pid != state.plan_id || aid != state.action_id || generation != state.generation ||
        target != state.target_host_id || ds != state.datastore_id || current_ds != ds ||
        closed <= 0 || !ticket.empty() || pending != 0 || !current_ticket.empty() || !cleanup_nonce.empty() ||
        vstate != origin || lcm != origin_lcm ||
        (deploy ? (!unplaced || state.source_host_id != -1) :
         ((!running && !offline) || state.source_host_id < 0 ||
          state.source_host_id == state.target_host_id || current_hid != state.source_host_id)))
        return refuse("original action/source identity or proof of no driver dispatch changed");
    HostShareCapacity capacity;
    locked_vm.get_capacity(capacity);
    if (locked_vm.is_pinned() || !capacity.pci.empty() || !capacity.nodes.empty() ||
        capacity.cpu != state.cpu || capacity.mem != state.memory)
        return refuse("native source demand is not the original simple admission");
    for (int host_id : {state.source_host_id, state.target_host_id})
    {
        if (host_id < 0) continue;
        if (!row(database, "host_pool", host_id, -1, body) || body.empty())
            return refuse("source or target accounting is unavailable");
        ObjectXML host(body);
        std::vector<int> ids;
        host.xpaths(ids, "/HOST/VMS/ID");
        std::set<int> unique(ids.begin(), ids.end());
        if (unique.size() != ids.size() ||
            (unique.count(state.vm_id) != 0) != (host_id == state.source_host_id))
            return refuse("source accounting or released target membership is unresolved");
        if (host_id == state.source_host_id)
        {
            long long cpu = -1, memory = -1;
            host.xpath(cpu, "/HOST/HOST_SHARE/CPU_USAGE", -1LL);
            host.xpath(memory, "/HOST/HOST_SHARE/MEM_USAGE", -1LL);
            if (cpu < state.cpu || memory < state.memory)
                return refuse("source accounting does not contain the original demand");
        }
    }
    Context cleanup;
    cleanup.plan_id = state.plan_id; cleanup.action_id = state.action_id;
    cleanup.generation = state.generation; cleanup.vm_id = state.vm_id;
    cleanup.source_host_id = state.source_host_id; cleanup.target_host_id = state.target_host_id;
    cleanup.datastore_id = state.datastore_id; cleanup.operation = state.operation;
    cleanup.transition = Transition::CLEANUP;
    return finish_action(cleanup, false, error);
}

int retire_undispatched_move(const VirtualMachine& vm, const Context& ctx,
                            int sequence, const std::string& vm_sha256, bool retire,
                            std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    const int rc = current(state, error);
    if (rc != OK) return rc;
    const auto refuse = [&](const std::string& reason) {
        error = "Original no-dispatch reconciliation refused: " + reason;
        return STALE;
    };
    if (state.phase != "STABLE" || ctx.transition != Transition::CLEANUP ||
        ctx.operation != "migrate" || ctx.action_id != 0 ||
        ctx.plan_id < 0 || ctx.vm_id != vm.get_oid() || !sha(ctx.generation) ||
        !sha(vm_sha256) || sequence < 0 || sequence == INT_MAX ||
        ctx.source_host_id < 0 || ctx.target_host_id < 0 ||
        ctx.source_host_id == ctx.target_host_id || ctx.datastore_id < 0 ||
        vm.get_lock_state() != PoolObjectSQL::ST_NONE ||
        !vm.hasHistory() || !vm.is_history_open() || vm.is_previous_history_open() ||
        vm.get_state() != VirtualMachine::ACTIVE || vm.get_lcm_state() != VirtualMachine::RUNNING ||
        vm.driver_request_pending() || vm.capacity_admission_pending() || vm.cleanup_pending() ||
        vm.is_resched() || vm.get_hid() != ctx.source_host_id ||
        vm.get_cid() != ctx.plan_id || vm.get_ds_id() != ctx.datastore_id ||
        vm.history_sequence() != sequence)
        return refuse("source placement or original operation changed");
    std::string body, material, failure;
    if (!row(database, "vm_pool", ctx.vm_id, -1, body) || body.empty() ||
        !one_drs_material::project("vm_pool", body, material, failure) ||
        one_util::sha256_digest(material) != vm_sha256)
        return refuse("canonical VM is not the reviewed source");
    // A separately persisted History row is authoritative, not merely the
    // embedded copy in vm_pool. Never infer no dispatch from a sequence gap.
    if (!row(database, "history", ctx.vm_id, sequence, body) || body.empty())
        return refuse("original source History is unavailable");
    ObjectXML history;
    int vid = -1, seq = -1, hid = -1, cid = -1, ds = -1, pending = -1;
    long long stime = -1, etime = -1;
    if (history.update_from_str(body) != 0 ||
        history.xpath(vid, "/HISTORY/OID", -1) != 0 ||
        history.xpath(seq, "/HISTORY/SEQ", -1) != 0 ||
        history.xpath(hid, "/HISTORY/HID", -1) != 0 ||
        history.xpath(cid, "/HISTORY/CID", -1) != 0 ||
        history.xpath(ds, "/HISTORY/DS_ID", -1) != 0 ||
        history.xpath(stime, "/HISTORY/STIME", -1LL) != 0 ||
        history.xpath(etime, "/HISTORY/ETIME", -1LL) != 0 ||
        history.xpath(pending, "/HISTORY/DRIVER_REQUEST_PENDING", -1) != 0 ||
        vid != ctx.vm_id || seq != sequence || hid != ctx.source_host_id ||
        cid != ctx.plan_id || ds != ctx.datastore_id ||
        stime != vm.get_history_stime() || stime <= 0 || etime != 0 || pending != 0)
        return refuse("canonical source History differs from the original open placement");
    // Verify all higher sequences, including a partially published or
    // nonconsecutive successor, rather than just sequence + 1.
    bool count_present = false;
    if (!select_one(database, "SELECT COUNT(*) FROM history WHERE vid=" + std::to_string(ctx.vm_id) +
                    " AND seq>" + std::to_string(sequence), body, count_present) ||
        !count_present || body != "0")
        return refuse("successor History is present or unprovable");
    HostShareCapacity capacity;
    vm.get_capacity(capacity);
    if (vm.is_pinned() || !capacity.pci.empty() || !capacity.nodes.empty() ||
        capacity.cpu <= 0 || capacity.mem <= 0)
        return refuse("original source demand is not supported");
    for (int hid : {ctx.source_host_id, ctx.target_host_id})
    {
        if (!row(database, "host_pool", hid, -1, body) || body.empty())
        { error = "Original host accounting cannot be read"; return STORAGE_ERROR; }
        ObjectXML host;
        if (host.update_from_str(body) != 0) return refuse("host accounting XML is invalid");
        std::vector<int> ids;
        host.xpaths(ids, "/HOST/VMS/ID");
        std::set<int> unique(ids.begin(), ids.end());
        if (unique.size() != ids.size() ||
            (unique.count(ctx.vm_id) != 0) != (hid == ctx.source_host_id))
            return refuse("source or target host membership changed");
        if (hid == ctx.source_host_id)
        {
            long long cpu = -1, memory = -1;
            host.xpath(cpu, "/HOST/HOST_SHARE/CPU_USAGE", -1LL);
            host.xpath(memory, "/HOST/HOST_SHARE/MEM_USAGE", -1LL);
            if (cpu < capacity.cpu || memory < capacity.mem)
                return refuse("original source capacity is not accounted");
        }
    }
    if (state.lease_state == "NONE" || state.plan_id != ctx.plan_id ||
        state.generation != ctx.generation)
    {
        // Do not retire another plan or action. The caller can still close
        // its own never-dispatched journal.
        error.clear();
        return UNPROTECTED;
    }
    if (state.lease_state == "COMPLETE" || state.steps != 1 || state.next_action != 0 ||
        state.cleanup_state != "NONE")
        return refuse("matching lease contradicts an unused single-action move");
    if (state.action_state != "NONE")
    {
        if (!same_action(state, ctx) || state.source_sequence != sequence ||
            state.target_sequence != sequence + 1 || state.cleanup_state != "NONE" ||
            (state.action_state != "ADMITTING" && state.action_state != "RECOVERY_REQUIRED"))
            return refuse("matching reserve action is not an unused admission");
        if (capacity.cpu != state.cpu || capacity.mem != state.memory)
            return refuse("original demand differs from retained reserve");
    }
    if (!retire || (state.lease_state == "INVALID" && state.action_state == "NONE"))
    { error.clear(); return OK; }
    state.lease_state = "INVALID";
    state.action_state = "NONE";
    state.cleanup_forbidden = true;
    state.epoch = nonce();
    state.cause = "NATIVE_EXPLICIT_MOVE_NEVER_DISPATCHED";
    if (!sha(state.epoch) || !save_state(state))
    { error = "Original unused move admission retirement is unresolved"; return STORAGE_ERROR; }
    error.clear(); return OK;
}

int retire_physically_closed_action(const VirtualMachine& locked_vm,
                                    const std::string& identity, std::string& error)
{
    if (!one_drs_shared_security::fenced_poweroff_plan_ready(locked_vm, identity, error))
        return STALE;
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    const int rc = current(state, error, true);
    if (rc != OK) return rc;
    if (state.action_state == "NONE" || state.lease_state == "NONE" ||
        state.plan_id != locked_vm.plan_id() ||
        state.generation != locked_vm.plan_action_generation() ||
        state.action_id != locked_vm.action_id() ||
        state.vm_id != locked_vm.get_oid()) return UNPROTECTED;
    // The powered-off VM still owns native capacity on the original target.
    // Do not erase another action, cleanup ticket, or unresolved host demand.
    if (state.cleanup_state != "NONE" || state.target_sequence != locked_vm.history_sequence() ||
        state.target_host_id != locked_vm.get_hid() ||
        state.datastore_id != locked_vm.get_ds_id() ||
        (state.operation != "deploy" && state.operation != "migrate"))
    { error = "Original physical action has unresolved native placement or cleanup"; return STALE; }
    HostShareCapacity capacity;
    locked_vm.get_capacity(capacity);
    if (locked_vm.is_pinned() || !capacity.pci.empty() || !capacity.nodes.empty() ||
        capacity.cpu != state.cpu || capacity.mem != state.memory)
    { error = "Original physical action capacity differs from retained demand"; return STALE; }
    for (int host_id : {state.source_host_id, state.target_host_id})
    {
        if (host_id < 0) continue;
        std::string body;
        if (!row(database, "host_pool", host_id, -1, body) || body.empty())
        { error = "Original physical action host accounting is unavailable"; return STORAGE_ERROR; }
        ObjectXML host(body);
        std::vector<int> ids;
        host.xpaths(ids, "/HOST/VMS/ID");
        std::set<int> unique(ids.begin(), ids.end());
        const bool target = host_id == state.target_host_id;
        if (unique.size() != ids.size() || (unique.count(state.vm_id) != 0) != target)
        { error = "Original physical action host membership is unresolved"; return STALE; }
        if (target)
        {
            long long cpu = -1, memory = -1;
            host.xpath(cpu, "/HOST/HOST_SHARE/CPU_USAGE", -1LL);
            host.xpath(memory, "/HOST/HOST_SHARE/MEM_USAGE", -1LL);
            if (cpu < state.cpu || memory < state.memory)
            { error = "Powered-off target no longer accounts for original demand"; return STALE; }
        }
    }
    Context cleanup;
    cleanup.plan_id = state.plan_id; cleanup.action_id = state.action_id;
    cleanup.generation = state.generation; cleanup.vm_id = state.vm_id;
    cleanup.source_host_id = state.source_host_id; cleanup.target_host_id = state.target_host_id;
    cleanup.datastore_id = state.datastore_id; cleanup.operation = state.operation;
    cleanup.transition = Transition::CLEANUP;
    return finish_action(cleanup, false, error);
}

int finish_plan(int plan_id, const std::string& generation, bool success, std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    int rc = current(state, error);
    if (rc) return rc == STALE ? STORAGE_ERROR : rc;
    if (state.lease_state == "NONE" || state.plan_id != plan_id || state.generation != generation)
    { error = "Native plan completion does not own this lease"; return STALE; }
    if (!success && state.lease_state == "INVALID") { error.clear(); return OK; }
    if (success && state.lease_state == "COMPLETE" && state.phase == "STABLE" &&
        state.action_state == "NONE" && state.next_action == state.steps)
    { error.clear(); return OK; }
    if (success && (state.phase != "STABLE" || state.lease_state != "ACTIVE" ||
        state.action_state != "NONE" || state.next_action != state.steps))
    { error = "Native plan cannot claim protected success with an invalid or incomplete lease"; return STALE; }
    state.lease_state = success ? "COMPLETE" : "INVALID";
    state.cause = success ? "NATIVE_PROTECTED_PLAN_COMPLETED" : "NATIVE_PLAN_INVALIDATED";
    if (!save_state(state)) { error = "Unable to persist native plan outcome"; return STORAGE_ERROR; }
    return OK;
}

void invalidate(const std::string& reason, bool unrelated)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    std::string error;
    int rc = current(state, error);
    if (rc == STALE) rc = current(state, error);
    if (rc != OK) { poisoned = true; return; }
    auto tx = outer();
    const auto prior = state.to_xml();
    if (tx && tx->active && (transaction->chain_failed() ||
        tx->state.to_xml() != prior))
    {
        tx->failed = true;
        tx->usable = false;
        return;
    }
    state.epoch = nonce();
    if (state.lease_state != "NONE") state.lease_state = "INVALID";
    if (unrelated)
    {
        state.cleanup_forbidden = true;
        if (state.phase != "STABLE") state.uncertainty = "UNRELATED";
        if (state.cleanup_state != "NONE") state.cleanup_state = "INVALID";
    }
    state.cause = reason.substr(0, 256);
    if (!sha(state.epoch) || !save_state(state))
    {
        poisoned = true;
        if (tx && tx->active) { tx->failed = true; tx->usable = false; }
    }
    else if (tx && tx->active) tx->state = state;
}

int require_source_restore(const VirtualMachine& vm, int cluster_id, int target_host_id,
                           const HostShareCapacity& demand, bool accounted, bool enforced,
                           std::string& error)
{
    const auto refuse = [&](const std::string& reason)
    { error = "Native original-source capacity restoration refused: " + reason; return PROOF_REQUIRED; };
    if (!active_context || active_context->transition != Transition::CLEANUP || !enforced ||
        active_context->operation != "migrate" || active_context->vm_id != vm.get_oid() ||
        demand.vmid != vm.get_oid() || demand.cpu <= 0 || demand.mem <= 0 ||
        !demand.nodes.empty() || !demand.pci.empty() || vm.is_pinned() ||
        !vm.capacity_enforced() || !vm.hasHistory() || !vm.hasPreviousHistory() ||
        vm.driver_request_pending() || vm.cleanup_pending() ||
        target_host_id < 0 || target_host_id != active_context->source_host_id ||
        vm.get_previous_hid() != target_host_id || vm.get_hid() != active_context->target_host_id ||
        vm.get_hid() == target_host_id || cluster_id < 0 || vm.get_cid() != cluster_id ||
        vm.get_previous_cid() != cluster_id || vm.get_ds_id() != active_context->datastore_id ||
        vm.get_previous_ds_id() != vm.get_ds_id() || vm.history_sequence() <= 0 ||
        vm.history_sequence() == INT_MAX)
        return refuse("locked original placement or simple demand changed");
    HostShareCapacity original_demand;
    vm.get_capacity(original_demand);
    if (original_demand.cpu != demand.cpu || original_demand.mem != demand.mem ||
        !original_demand.nodes.empty() || !original_demand.pci.empty())
        return refuse("capacity does not match the locked original VM");

    const auto& ticket = vm.driver_request();
    const int origin = vm.enforced_admission_state(), origin_lcm = vm.enforced_admission_lcm_state();
    const bool migration_origin = (origin == VirtualMachine::ACTIVE &&
                                  (origin_lcm == VirtualMachine::RUNNING || origin_lcm == VirtualMachine::UNKNOWN)) ||
        ((origin == VirtualMachine::POWEROFF || origin == VirtualMachine::SUSPENDED) &&
          origin_lcm == VirtualMachine::LCM_INIT);
    // Only the two explicit original rollback paths may increase capacity.
    // A generic terminal callback's server Context is not this authority.
    const bool canceled = vm.enforced_admission_canceling() && migration_origin && ticket.token.empty() &&
        !vm.checked_capacity_pending();
    const bool transfer_failed = !vm.enforced_admission_canceling() && !vm.is_history_open() &&
        vm.get_state() == VirtualMachine::ACTIVE && vm.get_lcm_state() == VirtualMachine::PROLOG_MIGRATE_FAILURE &&
        origin == VirtualMachine::ACTIVE && origin_lcm == VirtualMachine::RUNNING &&
        sha(ticket.token) && ticket.owner == one_drs_driver::instance() &&
        ticket.operation == "TRANSFER" && ticket.result == "FAILURE" && !vm.checked_capacity_pending();
    if (!canceled && !transfer_failed)
        return refuse("no durable cancellation marker or exact original transfer failure");

    std::lock_guard<std::recursive_mutex> lock(guard);
    State state;
    bool present = false;
    auto tx = outer();
    if (!enabled.load() || !database || !tx || !tx->active || transaction->chain_failed() ||
        exact_pending_local || !control_before.empty() ||
        !load_state(state, present) || !present || state.exact.present() ||
        state.process != instance || !same_term(state.term) ||
        state.to_xml() != tx->state.to_xml() ||
        (state.phase == "STABLE" ? poisoned : state.phase != "UNKNOWN" || state.uncertainty != "OWNED"))
        return refuse("current durable admission or original material is unresolved");

    const auto& context = *active_context;
    const int sequence = vm.history_sequence();
    if (same_action(state, context))
    {
        if (state.lease_state != "INVALID" || state.cleanup_state != "NONE" ||
            state.source_sequence != sequence - 1 || state.target_sequence != sequence ||
            state.cpu != demand.cpu || state.memory != demand.mem || !cleanup_plan_current(state) ||
            context.generation != vm.plan_action_generation() ||
            context.plan_id != vm.plan_id() || context.action_id != vm.action_id() ||
            (state.phase != "STABLE" && state.cleanup_forbidden) ||
            (transfer_failed && (state.action_state != "DISPATCH_AUTHORIZED" || state.cleanup_forbidden)) ||
            (canceled && state.action_state != "ADMITTING" && state.action_state != "DISPATCH_AUTHORIZED" &&
                         state.action_state != "RECOVERY_REQUIRED"))
            return refuse("durable original protected action does not authorize this rollback");
    }
    else
    {
        // Preserve ordinary unprotected pre-driver cancellation, never
        // infer that a missing/changed protected lease became unprotected.
        if (!canceled || state.phase != "STABLE" || protected_cluster(cluster_id) != 0 ||
            (state.action_state != "NONE" && state.vm_id == vm.get_oid()) ||
            context.generation != vm.plan_action_generation())
            return refuse("no exact original protected action or explicitly unprotected cancellation");
        if (!context.generation.empty())
        {
            Plan plan;
            State reviewed;
            reviewed.plan_id = context.plan_id; reviewed.generation = context.generation;
            reviewed.action_id = context.action_id; reviewed.vm_id = context.vm_id;
            reviewed.target_host_id = context.target_host_id; reviewed.datastore_id = context.datastore_id;
            if (context.plan_id != vm.plan_id() || context.action_id != vm.action_id() ||
                !sha(context.generation) || !read_plan(context.plan_id, plan) ||
                (plan.admission_proof().present() && plan.admission_proof().protection != "UNPROTECTED") ||
                plan_protected(plan) != 0 || !cleanup_plan_current(reviewed))
                return refuse("original unprotected plan identity or policy changed");
        }
    }

    std::string persisted, observed, canonical;
    vm.to_xml(observed);
    if (!row(database, "vm_pool", vm.get_oid(), -1, persisted) ||
        !one_drs_move_completion::source_restore_vm(persisted, observed, vm.get_oid(), vm.get_stime(),
            sequence, vm.get_hid(), cluster_id, vm.get_ds_id()))
        return refuse("canonical VM differs from the locked original");
    for (bool previous : {true, false})
    {
        const int seq = previous ? sequence - 1 : sequence;
        const int hid = previous ? target_host_id : vm.get_hid();
        vm.native_history_xml(observed, previous);
        if (!row(database, "history", vm.get_oid(), seq, persisted) ||
            !one_drs_move_completion::source_restore_history(persisted, observed, vm.get_oid(), seq, hid,
                cluster_id, vm.get_ds_id(), previous))
            return refuse("canonical original History differs from the locked VM");
    }
    bool count_present = false;
    if (!select_one(database, "SELECT COUNT(*) FROM history WHERE vid=" + std::to_string(vm.get_oid()) +
                    " AND seq>" + std::to_string(sequence), persisted, count_present) ||
        !count_present || persisted != "0")
        return refuse("a newer or partially published History exists");
    for (int host_id : {target_host_id, vm.get_hid()})
    {
        const bool source = host_id == target_host_id;
        if (!row(database, "host_pool", host_id, -1, persisted) ||
            !one_drs_move_completion::host_row(persisted, host_id, cluster_id, vm.get_oid(),
                source && accounted, demand.cpu, demand.mem, canonical))
            return refuse("source membership or target accounting is unresolved");
        if (source && transfer_failed)
        {
            ObjectXML host(persisted);
            int health = -1;
            if (!one_drs_move_completion::exact_number(host, "/HOST/STATE", health) ||
                health != Host::MONITORED)
                return refuse("original running source is not monitored");
        }
    }
    if (!same_term(state.term)) return refuse("native leader changed during restoration review");
    error.clear();
    return OK;
}

int require_demand_proof(int cluster_id, int vm_id, int target_host_id,
                         bool enforced, bool increase, std::string& error)
{
    if (!increase) return OK;
    if (active_context && active_context->transition == Transition::CLEANUP)
    {
        // A generic positive demand request cannot borrow cleanup authority.
        // The explicit HostPool restoration path supplies its locked VM,
        // original demand, independently persisted rows and durable lease.
        error = "Original source restoration requires the explicit native rollback path";
        return PROOF_REQUIRED;
    }
    if (!enabled.load() || !database)
    { error = "Native reserve admission has not initialized"; return STORAGE_ERROR; }
    std::lock_guard<std::recursive_mutex> lock(guard);
    const int protection = protected_cluster(cluster_id);
    if (protection == 0) return OK;
    if (!enforced)
    {
        invalidate("EXPLICIT_NATIVE_FORCE_INVALIDATED_RESERVE");
        if (poisoned || (transaction && transaction->chain_failed()))
        { error = "Native forced demand invalidation is unresolved"; return STORAGE_ERROR; }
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

bool legacy_admin_sql_allowed(std::string& error)
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    auto& nd = Nebula::instance();
    for (const auto name : {"ONE_DRS_INSTALLATION_UUID", "ONE_DRS_FENCE_CONFIG",
                            "ONE_DRS_SHARED_SECURITY_CONFIG"})
    {
        std::string value;
        nd.get_configuration_attribute(name, value);
        if (!value.empty())
        {
            error = "Arbitrary live SQL is disabled in a managed OneDRS realm; use native APIs";
            return false;
        }
    }
    auto tx = outer();
    State state;
    bool present = false;
    if (!tx || !tx->active || !tx->usable || tx->failed || poisoned ||
        exact_pending_local || !control_before.empty() ||
        !load_state(state, present) || !present ||
        state.to_xml() != tx->state.to_xml() || state.phase != "STABLE" ||
        state.exact.present() || state.lease_state == "ACTIVE" ||
        state.action_state != "NONE" || state.uncertainty != "NONE" ||
        (state.cleanup_state != "NONE" && state.cleanup_state != "COMPLETE") || !same_term(state.term))
    {
        error = "Original native admission or material custody is unresolved";
        return false;
    }
    std::string count;
    bool observed = false;
    if (!select_one(database, "SELECT COUNT(*) FROM system_attributes WHERE "
        "name LIKE 'ONE_DRS_MOVE_V1_%' OR name LIKE 'ONE_DRS_SHARED_SECURITY_V1_%' OR "
        "name LIKE 'ONE_DRS_FENCED_RECOVERY_V1_%' OR "
        "name = 'ONE_DRS_OPERATOR_PUBLICATIONS_V1'", count, observed) ||
        !observed || count != "0")
    {
        error = "Original OneDRS custody records exist or cannot be read; arbitrary live SQL is refused";
        return false;
    }
    for (const auto table : {"user_quotas", "group_quotas"})
    {
        count.clear();
        observed = false;
        if (!select_one(database, std::string("SELECT COUNT(*) FROM ") + table +
            " WHERE body IS NULL OR body LIKE '%ONEDRS_RUNNING_RELEASES%'", count, observed) ||
            !observed || count != "0")
        {
            error = "Original OneDRS quota receipts exist or cannot be read; arbitrary live SQL is refused";
            return false;
        }
    }
    error.clear();
    return true;
}

bool read_only_ready()
{
    std::lock_guard<std::recursive_mutex> lock(guard);
    auto raft = Nebula::instance().get_raftm();
    if (!enabled.load() || !database || poisoned || exact_pending_local ||
        !control_before.empty() || !sha(instance) || !raft ||
        (!raft->is_leader() && !raft->is_solo())) return false;
    const auto term = static_cast<unsigned long long>(raft->get_term());
    State state;
    bool present = false;
    return load_state(state, present) && present && state.process == instance &&
        state.term == term && state.phase == "STABLE" && state.uncertainty == "NONE" &&
        term == static_cast<unsigned long long>(raft->get_term()) &&
        (raft->is_leader() || raft->is_solo());
}

bool read_only_snapshot_token(std::string& token)
{
    token.clear();
    std::lock_guard<std::recursive_mutex> lock(guard);
    auto raft = Nebula::instance().get_raftm();
    if (!enabled.load() || !database || poisoned || exact_pending_local ||
        !control_before.empty() || !sha(instance) || !raft ||
        (!raft->is_leader() && !raft->is_solo())) return false;
    const auto term = static_cast<unsigned long long>(raft->get_term());
    State state;
    bool present = false;
    if (!load_state(state, present) || !present || state.process != instance ||
        state.term != term || state.phase != "STABLE" || state.uncertainty != "NONE" ||
        term != static_cast<unsigned long long>(raft->get_term()) ||
        (!raft->is_leader() && !raft->is_solo())) return false;
    // Every material mutation, including an owned transition, advances epoch.
    // State also binds action/lease changes that need not change pool material.
    token = one_util::sha256_digest(state.to_xml());
    return sha(token);
}

bool completed_move_evidence(const VirtualMachine& vm, const Plan& plan,
                             int source_host, int source_sequence,
                             const std::string& token, std::string& evidence)
{
    evidence.clear();
    std::lock_guard<std::recursive_mutex> lock(guard);
    std::string opening, closing;
    if (!sha(token) || !read_only_snapshot_token(opening) || opening != token ||
        source_sequence < 0 || source_sequence == INT_MAX || source_host < 0 ||
        plan.cid() < 0 || plan.state() != PlanState::DONE ||
        !plan.checked_execution() || !sha(plan.generation()) ||
        !sha(plan.explicit_move_nonce()) || plan.actions().size() != 1 ||
        !vm.hasHistory() || !vm.hasPreviousHistory() || !vm.is_history_open() ||
        vm.is_previous_history_open() || vm.get_state() != VirtualMachine::ACTIVE ||
        vm.get_lcm_state() != VirtualMachine::RUNNING || vm.driver_request_pending() ||
        vm.capacity_admission_pending() || vm.cleanup_pending() ||
        vm.history_sequence() != source_sequence + 1 ||
        vm.get_previous_hid() != source_host || source_host == vm.get_hid() ||
        vm.get_previous_cid() != plan.cid() || vm.get_cid() != plan.cid() ||
        vm.get_previous_ds_id() != vm.get_ds_id() ||
        vm.plan_id() != plan.cid() || vm.action_id() != 0 ||
        vm.plan_action_generation() != plan.generation())
        return false;
    const auto& action = plan.actions().front();
    if (action.id() != 0 || action.state() != PlanState::DONE ||
        action.vm_id() != vm.get_oid() || action.host_id() != vm.get_hid() ||
        action.ds_id() != vm.get_ds_id() || action.operation() != "migrate")
        return false;

    // The plan object's state is insufficient on its own: both canonical
    // persisted XML and the duplicated SQL state index must agree.
    Plan persisted;
    std::string body, index;
    bool present = false;
    if (!read_plan(plan.cid(), persisted) || persisted.sha256() != plan.sha256() ||
        !select_one(database, "SELECT state FROM plan_pool WHERE cid=" +
                    std::to_string(plan.cid()), index, present) || !present ||
        index != std::to_string(static_cast<int>(PlanState::DONE)))
        return false;
    std::string vm_xml, canonical, observed, error;
    vm.to_xml(vm_xml);
    if (!row(database, "vm_pool", vm.get_oid(), -1, body) || body.empty() ||
        !one_drs_material::project("vm_pool", body, canonical, error) ||
        !one_drs_material::project("vm_pool", vm_xml, observed, error) ||
        canonical != observed)
        return false;
    std::string hashes = plan.sha256() + one_util::sha256_digest(canonical);

    // Compare both independently stored History rows with the exact native
    // VM snapshot, rather than treating a missing or unclosed predecessor
    // as a completed move. Reject hidden or nonconsecutive successor rows.
    for (bool previous : {true, false})
    {
        const int seq = previous ? source_sequence : source_sequence + 1;
        const int hid = previous ? source_host : vm.get_hid();
        std::string native;
        vm.native_history_xml(native, previous);
        if (!row(database, "history", vm.get_oid(), seq, body) ||
            !one_drs_move_completion::history_row(body, native, vm.get_oid(),
                seq, hid, plan.cid(), vm.get_ds_id(), previous, canonical))
            return false;
        hashes += one_util::sha256_digest(canonical);
    }
    if (!select_one(database, "SELECT COUNT(*) FROM history WHERE vid=" +
                    std::to_string(vm.get_oid()) + " AND seq>" +
                    std::to_string(source_sequence + 1), body, present) ||
        !present || body != "0")
        return false;

    HostShareCapacity capacity;
    vm.get_capacity(capacity);
    if (vm.is_pinned() || !capacity.pci.empty() || !capacity.nodes.empty() ||
        capacity.cpu <= 0 || capacity.mem <= 0)
        return false;
    for (int hid : {source_host, vm.get_hid()})
    {
        if (!row(database, "host_pool", hid, -1, body) ||
            !one_drs_move_completion::host_row(body, hid, plan.cid(), vm.get_oid(),
                hid == vm.get_hid(), capacity.cpu, capacity.mem, canonical))
            return false;
        hashes += one_util::sha256_digest(canonical);
    }
    if (!read_only_snapshot_token(closing) || closing != token) return false;
    evidence = one_util::sha256_digest("one-drs-canonical-completed-move-v1:" + hashes);
    return sha(evidence);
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

struct SnapshotGuard::Impl
{
    std::unique_lock<std::recursive_mutex> lock;
    bool valid=false;
    explicit Impl(const std::string& expected):lock(guard)
    {
        std::string actual;
        valid=sha(expected)&&read_only_snapshot_token(actual)&&actual==expected;
    }
};
SnapshotGuard::SnapshotGuard(const std::string& expected):impl(new Impl(expected)){}
SnapshotGuard::~SnapshotGuard()=default;
bool SnapshotGuard::ready() const{return impl->valid;}

bool persist_move_journal(int vm_id, const std::string& archive_nonce,
                          const std::string& expected, const std::string& body)
{
    const bool archive = !archive_nonce.empty();
    if (vm_id < 0 || (archive && !sha(archive_nonce)) || body.empty() ||
        body.size() > 16 * 1024 * 1024 || expected.size() > 16 * 1024 * 1024 ||
        body.find("<!") != std::string::npos || body.find('\0') != std::string::npos)
        return false;
    const std::string root = archive
        ? (body.compare(0, 13, "<MOVE_RECORD>") == 0 ? "MOVE_RECORD" : "ONEDRS_MOVE_REFUSAL")
        : "ONEDRS_MOVE_JOURNAL";
    const std::string opening = '<' + root + '>', closing = "</" + root + '>';
    if (body.compare(0, opening.size(), opening) != 0 || body.size() < closing.size() ||
        body.compare(body.size() - closing.size(), closing.size(), closing) != 0)
        return false;
    MutationScope scope;
    if (!scope.ready()) return false;
    ExactWrite marker;
    marker.kind = archive ? "MOVE_ARCHIVE" : "MOVE";
    marker.oid = vm_id; marker.stamp = 0;
    marker.closure = archive ? archive_nonce : one_util::sha256_digest(body);
    marker.before_sha = one_util::sha256_digest(expected);
    marker.after_sha = one_util::sha256_digest(body);
    std::string previous, error;
    if (!exact_row(marker, previous)) return false;
    if (archive && !previous.empty())
        return scope.finish(previous == body ? 0 : -1) == 0;
    if (previous != expected) return false;
    const bool written = exact_write(marker, expected, body, [&](const std::string& intent) {
        return apply_exact_attribute(marker, expected, body, intent);
    }, error);
    return scope.finish(written ? 0 : -1) == 0;
}

bool persist_operator_journal(const std::string& expected, const std::string& body)
{
    const std::string opening = "<ONE_DRS_OPERATOR_PUBLICATIONS>",
                      closing = "</ONE_DRS_OPERATOR_PUBLICATIONS>";
    if (body.empty() || body.size() > 4 * 1024 * 1024 || expected.size() > 4 * 1024 * 1024 ||
        body.find('\0') != std::string::npos ||
        body.compare(0, opening.size(), opening) != 0 || body.size() < closing.size() ||
        body.compare(body.size() - closing.size(), closing.size(), closing) != 0) return false;
    // Publication::to_xml emits CDATA for every scalar. Reject active
    // declarations and processing instructions outside complete CDATA spans,
    // not the canonical serializer's literal data. The journal owns its
    // typed/canonical validation; this persistence boundary also refuses
    // malformed XML before installing an exact-write marker.
    for (std::size_t at = body.find('<'); at != std::string::npos;
         at = body.find('<', at + 1))
    {
        if (body.compare(at, 9, "<![CDATA[") == 0)
        {
            const auto end = body.find("]]>", at + 9);
            if (end == std::string::npos) return false;
            at = end + 2;
        }
        else if (body.compare(at, 2, "<!") == 0 || body.compare(at, 2, "<?") == 0)
            return false;
    }
    ObjectXML xml;
    int version = -1;
    if (xml.update_from_str(body) != 0 ||
        xml.count_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/VERSION") != 1 ||
        xml.xpath(version, "/ONE_DRS_OPERATOR_PUBLICATIONS/VERSION", -1) != 0 || version != 1 ||
        xml.count_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/*[not(self::VERSION or self::OPERATOR_PUBLICATION)]") != 0 ||
        xml.count_nodes("/ONE_DRS_OPERATOR_PUBLICATIONS/OPERATOR_PUBLICATION") > 256) return false;
    MutationScope scope;
    ExactWrite marker;
    marker.kind = "OPERATOR_JOURNAL"; marker.oid = 0; marker.stamp = 0;
    marker.closure = one_util::sha256_digest(body);
    std::string error;
    const bool written = exact_write(marker, expected, body, [&](const std::string& intent) {
        return apply_exact_attribute(marker, expected, body, intent);
    }, error);
    return scope.finish(written ? 0 : -1) == 0;
}

bool persist_fence_context(int host_id, const std::string& configuration,
                           const std::string& expected, const std::string& body,
                           long long expires_at, std::string& error)
{
    if (host_id < 0 || !sha(configuration) || body.empty() ||
        body.size() > 2 * 1024 * 1024 || expected.size() > 2 * 1024 * 1024 ||
        expires_at <= std::time(nullptr))
    { error = "Invalid exact native fence record bound"; return false; }
    // The signed proof and inventory were validated under the fence authority
    // and outer material guard. Never create an independent admission grant.
    MutationScope scope;
    ExactWrite marker;
    marker.kind = "FENCE"; marker.oid = host_id; marker.stamp = 0;
    marker.closure = configuration;
    const bool written = exact_write(marker, expected, body, [&](const std::string& intent) {
        if (expires_at <= std::time(nullptr)) return -1;
        return apply_exact_attribute(marker, expected, body, intent);
    }, error);
    return scope.finish(written ? 0 : -1) == 0;
}

int write_plan_row(SqlDB* db, std::ostringstream& sql, int plan_id,
                   const std::string& expected, const std::string& body)
{
    const bool inserting = expected.empty(), deleting = body.empty();
    if (plan_id < -1 || (inserting && deleting) ||
        body.size() > 16 * 1024 * 1024 || expected.size() > 16 * 1024 * 1024 ||
        (inserting ? sql.str().compare(0, 12, "INSERT INTO ") != 0 :
         deleting ? sql.str().compare(0, 12, "DELETE FROM ") != 0 :
                    sql.str().compare(0, 7, "UPDATE ") != 0)) return -1;
    if (!enabled.load()) return db->exec_wr(sql);
    if (db != database) return -1;
    int plan_state = -2;
    if (!deleting)
    {
        ObjectXML next;
        int cid = -2;
        if (next.update_from_str(body) != 0 ||
            next.xpath(cid, "/PLAN/ID", -2) != 0 || cid != plan_id ||
            next.xpath(plan_state, "/PLAN/STATE", -2) != 0 ||
            plan_state < static_cast<int>(PlanState::NONE) ||
            plan_state > static_cast<int>(PlanState::TIMEOUT)) return -1;
    }
    MutationScope scope(db);
    ExactWrite marker;
    marker.kind = "PLAN"; marker.oid = plan_id; marker.stamp = 0;
    marker.closure = one_util::sha256_digest(body);
    std::string error;
    const bool written = exact_write(marker, expected, body, [&](const std::string& intent) {
        if (!inserting) return apply_exact_sql(sql, expected, intent);
        char* value = database->escape_str(body);
        char* saved = database->escape_str(intent);
        if (!value || !saved)
        {
            if (value) database->free_str(value);
            if (saved) database->free_str(saved);
            return -1;
        }
        std::ostringstream insert;
        insert << "INSERT INTO plan_pool(cid,state,body) SELECT " << plan_id << ','
            << plan_state << ",'" << value
            << "' WHERE (SELECT onedrs_intent_count FROM (SELECT COUNT(*) AS onedrs_intent_count"
            << " FROM system_attributes WHERE name='" << RECORD << "' AND HEX(body)=HEX('"
            << saved << "')) AS onedrs_original_intent)=1"
            << " AND NOT EXISTS(SELECT cid FROM plan_pool WHERE cid=" << plan_id << ')';
        database->free_str(value); database->free_str(saved);
        return database->exec_wr(insert);
    }, error);
    return scope.finish(written ? 0 : -1);
}

int write_poweroff_quota(SqlDB* db, std::ostringstream& sql, const std::string& table,
                         int oid, const std::string& expected, const std::string& body,
                         const std::string& identity)
{
    if (!enabled.load() || db != database || !sha(identity) || oid < 0 ||
        sql.str().compare(0, 7, "UPDATE ") != 0 ||
        !physical_poweroff || physical_poweroff->closure() != identity ||
        (physical_poweroff->mode() != PoweroffWriteScope::Mode::QUOTA_RELEASE &&
         physical_poweroff->mode() != PoweroffWriteScope::Mode::QUOTA_RETIREMENT) ||
        (table != "user_quotas" && table != "group_quotas")) return -1;
    MutationScope scope(db);
    ExactWrite marker;
    marker.kind = table == "user_quotas" ? "USER_QUOTA" : "GROUP_QUOTA";
    marker.oid = oid; marker.stamp = 0; marker.closure = identity;
    std::string error;
    const bool written = exact_write(marker, expected, body,
        [&](const std::string& intent) { return apply_exact_sql(sql, expected, intent); }, error);
    return scope.finish(written ? 0 : -1);
}

bool persist_poweroff_custody(const VirtualMachine& vm, const std::string& expected,
                              const std::string& body, const std::string& identity,
                              std::string& error)
{
    if (vm.get_oid() < 0 || vm.get_stime() <= 0 || !sha(identity) ||
        expected.empty() || body.empty() || body.size() > 2 * 1024 * 1024 ||
        expected.size() > 2 * 1024 * 1024)
    { error = "Invalid physical power-off custody identity or record bound"; return false; }
    MutationScope scope;
    ExactWrite marker;
    marker.kind = "CUSTODY"; marker.oid = vm.get_oid();
    marker.stamp = vm.get_stime(); marker.closure = identity;
    const auto name = "ONE_DRS_SHARED_SECURITY_V1_" + std::to_string(vm.get_oid()) + '_' + std::to_string(vm.get_stime());
    const bool written = exact_write(marker, expected, body, [&](const std::string& intent) {
        char* value = database->escape_str(body);
        if (!value) return -1;
        std::ostringstream sql;
        sql << "UPDATE system_attributes SET body='" << value << "' WHERE name='" << name << "'";
        database->free_str(value);
        return apply_exact_sql(sql, expected, intent);
    }, error);
    return scope.finish(written ? 0 : -1) == 0;
}

namespace
{
// JSON custody is native generated canonical data. SystemDB's generic writer
// accepts XML only, so this typed key/body path writes through the same LogDB
// directly, with original row and current material-intent predicates.
bool persist_custody_row(int vm_id, long long stime, const std::string& expected,
                         const std::string& body, bool owned, std::string& error)
{
    MutationScope scope;
    auto tx = outer();
    if (!scope.ready() || !tx || !tx->active || tx->failed ||
        vm_id < 0 || stime <= 0 || body.empty() || body.front() != '{' || body.back() != '}' ||
        body.find('\0') != std::string::npos || body.size() > 2 * 1024 * 1024 ||
        expected.size() > 2 * 1024 * 1024)
    { error = "Invalid or unresolved original native custody write"; return false; }
    ExactWrite marker;
    marker.kind = "CUSTODY"; marker.oid = vm_id; marker.stamp = stime;
    marker.closure = one_util::sha256_digest(body);
    marker.before_sha = one_util::sha256_digest(expected);
    marker.after_sha = one_util::sha256_digest(body);
    if (!tx->material)
    {
        const bool written = exact_write(marker, expected, body, [&](const std::string& intent) {
            return apply_exact_attribute(marker, expected, body, intent);
        }, error, owned);
        return scope.finish(written ? 0 : -1) == 0;
    }
    // An existing compound native lifecycle scope must keep its entire intent.
    // Do not replace it with a one-row proof or clear any earlier uncertainty.
    std::string actual;
    if (!exact_row(marker, actual) || actual != expected ||
        !material_begin("ONE_DRS_SHARED_SECURITY", vm_id, owned))
    { error = "Original native custody or compound material scope changed"; return false; }
    State observed;
    bool present = false;
    if (!load_state(observed, present) || !present || observed.to_xml() != tx->state.to_xml() ||
        observed.phase != "UPDATING" || observed.exact.present() || !same_term(observed.term))
    { error = "Compound native custody intent is unavailable"; return false; }
    int rc;
    {
        Bypass custody_write;
        rc = apply_exact_attribute(marker, expected, body, observed.to_xml());
    }
    if (rc != 0 || !same_term(observed.term) || !exact_row(marker, actual) || actual != body)
    {
        poisoned = true;
        error = "Native shared-state persistence is uncertain; reconcile the original compound attempt";
        scope.finish(-1); return false;
    }
    return scope.finish(0) == 0;
}
}

bool persist_shared_security(const VirtualMachine& vm, const std::string& expected,
                             const std::string& body, bool boot_transition,
                             std::string& error)
{
    MutationScope scope;
    if (!scope.ready()) { error = "Native material authority is unresolved"; return false; }
    bool owned = false;
    if (boot_transition)
    {
        if (!vm.driver_request_pending() || vm.driver_request().operation != "DEPLOY" ||
            vm.driver_request().owner != one_drs_driver::instance())
        { error = "Shared-state transition lacks the original current driver request"; return false; }
        if (vm.capacity_enforced() && !vm.plan_action_generation().empty())
        {
            Context context;
            if (!context_from_history(vm, Transition::DISPATCH, context, error) ||
                continue_dispatch(context, error) != OK) return false;
            const auto tx = outer();
            owned = tx && same_action(tx->state, context) && tx->state.lease_state == "ACTIVE";
            if (!owned) { error = "Shared-state transition does not own the active native action"; return false; }
        }
    }
    const bool written = persist_custody_row(vm.get_oid(), vm.get_stime(), expected, body, owned, error);
    return scope.finish(written ? 0 : -1) == 0;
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
    if (std::regex_search(command, match, table_pattern))
    {
        table = match[1].str();
        std::transform(table.begin(), table.end(), table.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
    }
    static const std::set<std::string> nonmaterial = {
        "plan_pool", "pool_control", "host_monitoring", "vm_monitoring", "vm_showback", "logdb"
    };
    // All native plan table mutations enter through write_plan_row. Do not
    // allow a raw writer to race its persisted exact intent.
    if (table == "plan_pool") return -1;
    if (nonmaterial.count(table)) return writer();
    MutationScope scope(db);
    auto tx = outer();
    if (physical_poweroff || operator_publication || transaction->chain_failed() ||
        (!tx->usable && !untracked_material_allowed()))
        return scope.finish(-1);
    if (!material_begin(table, -1, false))
    {
        if (transaction->chain_failed() ||
            (active_context && active_context->transition != Transition::CLEANUP) ||
            !retain_untracked_uncertainty(table, -1, false)) return scope.finish(-1);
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
