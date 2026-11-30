#ifndef ONE_DRS_ADMISSION_H_
#define ONE_DRS_ADMISSION_H_

#include <memory>
#include <functional>
#include <sstream>
#include <string>

class SqlDB;
class ObjectXML;
class Plan;
class PlanAction;
class VirtualMachine;
struct HostShareCapacity;

namespace one_drs_admission
{
enum Result { OK = 0, BUSY = 1, UNPROTECTED = 2, STALE = -1, STORAGE_ERROR = -2, PROOF_REQUIRED = -3 };
enum class Transition { PREPARE, RESERVE, DISPATCH, COMPLETE, CLEANUP };

struct InputBinding
{
    std::string nonce, epoch, input_sha256, instance, mode;
    int resource_id = -1;
    bool present() const { return !nonce.empty(); }
    std::string to_xml(const std::string& name = "ONE_DRS_ADMISSION") const;
};

struct Proof
{
    InputBinding input;
    std::string protection, outcome_sha256;
    int steps = 0;
    // Present only for a native v2 ordinary optimizer input. This must match
    // the original pending context; it cannot be inferred from later state.
    std::string automation_qualification_sha256;
    bool present() const { return input.present(); }
    std::string to_xml() const;
    bool from_xml(const std::string& xml, std::string& error);
};

// Only trusted native code constructs this. It is not a request/template field.
// An old History identity alone never creates or reacquires an active lease.
struct CleanupIdentity
{
    std::string nonce, owner;
    int sequence = -1;
};

struct Context
{
    int plan_id = -2, action_id = -1, vm_id = -1;
    int source_host_id = -1, target_host_id = -1, datastore_id = -1;
    std::string generation, operation;
    Transition transition = Transition::PREPARE;
};

class ContextScope
{
public:
    explicit ContextScope(const Context& context);
    ~ContextScope();
    ContextScope(const ContextScope&) = delete;
    ContextScope& operator=(const ContextScope&) = delete;
private:
    const Context* previous;
    Context context;
};

// Construct only AFTER all native object locks needed by the contained writes.
// No get(), object-lock acquisition, driver call or callback that acquires an
// object lock is allowed while this scope lives. Native allocation persistence
// callbacks may update their already-held VM. Nested scopes join the outer one.
class MutationScope
{
public:
    struct Impl; // internal implementation, exposed only for native compilation
    // Uses the already-enabled native database; unavailable startup is not a
    // disabled guard. ready() is false until the native admission owner exists.
    MutationScope();
    explicit MutationScope(SqlDB* db);
    ~MutationScope();
    MutationScope(const MutationScope&) = delete;
    MutationScope& operator=(const MutationScope&) = delete;
    bool ready() const;
    int finish(int canonical_result);
private:
    std::unique_ptr<Impl> impl;
    friend int write(SqlDB*, std::ostringstream&, const std::string&, int,
                     const std::string&, int);
};

// Explicit canonical boundaries; the XML is native serialization, never SQL
// parsing or user-built projection. Empty XML denotes deletion. seq is history
// sequence only. SystemDB metadata bypasses this entry point by construction.
int write(SqlDB* db, std::ostringstream& sql, const std::string& table, int oid,
          const std::string& native_xml, int seq = -1);
int raw_write(SqlDB* db, std::ostringstream& sql, const std::function<int()>& writer);
// Native-only, scoped to the original, validated physical power-off closure.
// Only existing VM/History rows of that exact incarnation may be updated.
class PoweroffWriteScope
{
public:
    enum class Mode { REQUEST_RETIREMENT, VM_PUBLICATION, QUOTA_RELEASE, QUOTA_RETIREMENT };
    PoweroffWriteScope(const VirtualMachine& vm, const std::string& identity,
                       const std::string& custody, Mode mode, long long closed_at = 0);
    ~PoweroffWriteScope();
    PoweroffWriteScope(const PoweroffWriteScope&) = delete;
    PoweroffWriteScope& operator=(const PoweroffWriteScope&) = delete;
    int vm_id() const { return id; }
    long long vm_stime() const { return stamp; }
    int history_sequence() const { return sequence; }
    const std::string& closure() const { return identity; }
    const std::string& expected_custody() const { return custody; }
    Mode mode() const { return operation; }
    long long closed_at() const { return closure_time; }
private:
    const PoweroffWriteScope* previous;
    int id, sequence;
    long long stamp;
    std::string identity, custody;
    Mode operation;
    long long closure_time;
};

// Native membership repair is a recorded two-row operation. The caller holds
// the VM, VMGroup and journal locks; each canonical row gets its own durable
// exact intent. This scope authorizes neither placement nor arbitrary writes.
class OperatorWriteScope
{
public:
    OperatorWriteScope(const VirtualMachine& vm, int group_id,
                       const std::string& publication, const std::string& journal);
    ~OperatorWriteScope();
    OperatorWriteScope(const OperatorWriteScope&) = delete;
    OperatorWriteScope& operator=(const OperatorWriteScope&) = delete;
    int vm_id() const { return id; }
    int group_id() const { return group; }
    long long vm_stime() const { return stamp; }
    const std::string& publication() const { return record; }
    const std::string& expected_journal() const { return journal; }
private:
    const OperatorWriteScope* previous;
    int id, group;
    long long stamp;
    std::string record, journal;
};

// Quota callers already own the locked user/group row and its exact receipt
// mutation. No generic SQL caller can choose an arbitrary recovery row.
int write_poweroff_quota(SqlDB* db, std::ostringstream& sql, const std::string& table,
                         int oid, const std::string& expected, const std::string& body,
                         const std::string& identity);
bool persist_poweroff_custody(const VirtualMachine& vm, const std::string& expected,
                              const std::string& body, const std::string& identity,
                              std::string& error);


// Activate only after bootstrap and native pools exist, before admitting work.
void enable(SqlDB* db);
// Fenced native cluster policy is authoritative. Missing/invalid explicit
// ENABLED is not an unprotected grant. OK means YES; UNPROTECTED means NO.
int protection_policy(ObjectXML& cluster, std::string& error);
int capture_start(std::string& epoch, std::string& error);
// Existing physical power-off completion is not new placement admission.
// Allow the exact retained action to be closed without first erasing its busy
// marker. Caller holds the VM lock, fence authority and material guard.
int capture_terminal_poweroff(const VirtualMachine& vm, std::string& error);
int bind_input(const std::string& mode, int resource_id, const std::string& epoch,
               const std::string& native_input, InputBinding& binding, std::string& error,
               const std::string& automation_qualification_sha256 = "");
// Discard only an exact correlation that the native producer did not dispatch.
// This has no effect on any persisted plan, admission lease or VM action.
void abandon_input(const InputBinding& binding);
// An ordinary response without a usable original identity cannot identify one
// of several concurrent inputs. Retain every original qualified OPTIMIZE input
// in this resource scope but prevent any of them from later being published.
// Other resources, PLACE and original empty-qualification inputs are untouched.
// Each later exact reply still consumes only its own pending correlation.
void reject_unbound_qualified_optimizer_response(int resource_id);
// The optional native verifier runs under the low admission guard. Its caller
// must already hold every needed object lock; it must not acquire another one.
// It receives the exact original pending qualification, including empty. An
// originally qualified input always requires this fresh verifier. Failed
// verification consumes the original response once, without renewing authority.
int accept_response(const std::string& mode, int resource_id, const Proof& proof,
                    const std::string& outcome_sha256, std::string& error,
                    const std::function<bool(const std::string&, std::string&)>&
                        verify_qualification = {});

std::string outcome_sha256(const Plan& plan);
// check_plan is read-only apart from mandatory leader-epoch invalidation.
// check_plan/acquire_plan/begin_action return UNPROTECTED for legacy scope.
int check_plan(const Plan& plan, std::string& error);
// Exact ACTIVE matching acquisition is idempotent; INVALID is never renewed.
int acquire_plan(const Plan& plan, std::string& error);
int begin_action(const Context& context, std::string& error);
// Revalidates only an existing exact lease. Never acquire authority from
// persisted History; a stale result may continue cleanup only.
int continue_action(const Context& context, std::string& error);
// Driver-ticket preparation must observe an already durable dispatch grant.
// This check never authorizes, renews or advances an admission.
int continue_dispatch(const Context& context, std::string& error);
int authorize_dispatch(const Context& context, std::string& error);
int finish_action(const Context& context, bool success, std::string& error);
// Read canonical no-driver cancellation evidence; retire only its busy marker.
// UNPROTECTED here means no matching retained action, not a dispatch grant.
int retire_canceled_action(const VirtualMachine& locked_vm, std::string& error);
// The original explicit move journal is still PREPARED/AUTHORIZED, with
// checked owner and plan/VM/journal locks held. Confirm canonical source
// material and absence of target History/accounting before retiring only
// the matching unused reserve admission.
int retire_undispatched_move(const VirtualMachine& locked_vm, const Context& context,
                            int sequence, const std::string& vm_sha256, bool retire,
                            std::string& error);
// Read-only terminal explicit-move evidence. The caller's coherent token
// must still cover the exact persisted plan, VM, two History rows and hosts.
// Does not acquire, retire or renew any placement or physical authority.
bool completed_move_evidence(const VirtualMachine& vm, const Plan& plan,
                             int source_host, int source_sequence,
                             const std::string& token, std::string& evidence);
// Physically closed original VM, with durable running-quota accounting.
// Retires only the matching busy marker after canonical host accounting checks.
int retire_physically_closed_action(const VirtualMachine& locked_vm,
                                    const std::string& identity, std::string& error);
int finish_plan(int plan_id, const std::string& generation, bool success, std::string& error);
void invalidate(const std::string& reason, bool unrelated = true);

// Source-only native recovery of a retained failed action. These never create
// or renew a placement lease. Callers hold the canonical VM lock and all
// needed group/host locks before any low mutation scope.
int begin_cleanup(const Context& context, int restored_sequence,
                  CleanupIdentity& identity, std::string& error);
int continue_cleanup(const Context& context, const CleanupIdentity& identity,
                     std::string& error, bool unused_only = false);
int authorize_cleanup_dispatch(const Context& context, const CleanupIdentity& identity,
                               const std::string& operation, std::string& error);
int finish_cleanup(const VirtualMachine& locked_vm, const Context& context,
                   const CleanupIdentity& identity, bool success,
                   const std::function<int()>& persist_terminal, std::string& error);

// Final native capacity paths call this under their existing locks. Protected
// positive demand needs the exact active owner context; unprotected demand and
// explicit native force remain distinct. Safe decreases may invalidate proof.
int require_demand_proof(int cluster_id, int vm_id, int target_host_id,
                         bool enforced, bool increase, std::string& error);
// Only a validated native rollback may restore its exact original source.
// This is cleanup authority, never a lease or protected dispatch grant.
int require_source_restore(const VirtualMachine& locked_vm, int cluster_id, int target_host_id,
                           const HostShareCapacity& demand, bool accounted, bool enforced,
                           std::string& error);
// Read-only readiness for reconciliation endpoints. Never initializes or
// invalidates metadata, changes poison state, or writes a native record.
bool read_only_ready();
// Privileged arbitrary SQL cannot guarantee immutable OneDRS evidence or
// replicated read-only semantics. Refuse it in a managed realm or while
// durable custody/material uncertainty exists. Caller owns MutationScope.
bool legacy_admin_sql_allowed(std::string& error);
// Coherent observation only: read the current leader/process/material identity
// without initialization, invalidation, lease acquisition or any metadata write.
// Compare two tokens around all native RO reads; changed/unavailable is UNKNOWN.
bool read_only_snapshot_token(std::string& token);

// Native move journal metadata only. The key is generated from native VM/nonce
// identity, never supplied SQL or an arbitrary system-attribute name. The caller
// holds its Journal lock and has validated the canonical receipt. This performs
// exact previous-body comparison, first insert/later update through SystemDB's
// durable database, and readback under the existing low guard. It does not grant
// a plan/action lease or exclude generic SystemDB writes from material admission.
bool persist_move_journal(int vm_id, const std::string& archive_nonce,
                          const std::string& expected, const std::string& body);
// Native membership journal, including its first absent-row insertion. The
// exact original body is retained by Journal across every mutation.
bool persist_operator_journal(const std::string& expected, const std::string& body);
// Exact canonical plan row insert/update/delete and signed fence contexts
// use isolated replicated intents. Plan/journal writes preserve the stable epoch only on
// successful same-term acknowledgement; interrupted writes invalidate leases.
int write_plan_row(SqlDB* db, std::ostringstream& sql, int plan_id,
                   const std::string& expected, const std::string& body);
bool persist_fence_context(int host_id, const std::string& configuration,
                           const std::string& expected, const std::string& body,
                           long long expires_at, std::string& error);

// The shared-state owner validates the entire record transition first. This
// writes only this VM's generated custody key with exact previous-body CAS.
// Boot transitions preserve only the already-dispatched matching native lease;
// enrollment and stopped reconciliation invalidate unrelated material normally.
bool persist_shared_security(const VirtualMachine& vm, const std::string& expected,
                             const std::string& body, bool boot_transition,
                             std::string& error);

// A native caller may retain an already-observed coherent token while publishing
// only its own plan/journal and acquiring the existing admission lease. Acquire
// after every object lock and the move-journal lock; never take object locks or
// perform a driver call while this guard exists. No metadata initialization.
class SnapshotGuard
{
public:
    explicit SnapshotGuard(const std::string& expected);
    ~SnapshotGuard();
    bool ready() const;
    SnapshotGuard(const SnapshotGuard&) = delete;
    SnapshotGuard& operator=(const SnapshotGuard&) = delete;
private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

std::string status_xml();
}
#endif
