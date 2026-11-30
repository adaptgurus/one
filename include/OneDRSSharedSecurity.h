#ifndef ONE_DRS_SHARED_SECURITY_H
#define ONE_DRS_SHARED_SECURITY_H

#include <string>
#include <cstdint>
#include <vector>
#include "OneDRSFenceProof.h"
class VirtualMachine;

// Continuous shared current state, not a backup restore. The immutable native
// catalog and replicated writer record are outside VM templates. A host agent
// can acknowledge only its own pinned identity and original native request.
namespace one_drs_shared_security
{
enum Result { PRESENT = 0, ABSENT = 1, INVALID = -1 };
Result security_supported(const VirtualMachine& vm, int host_id, std::string& error);
Result deployment(const VirtualMachine& vm, std::string& domain, std::string& error);
bool action_allowed(const VirtualMachine& vm, const std::string& action, std::string& error);
bool recovery_allowed(const VirtualMachine& vm, int operation, std::string& error);
Result reconciled_driver(const VirtualMachine& vm, std::string& error);
// Persist the exact native DEPLOY reservation before any MAD dispatch. A
// reservation records possible ownership, never evidence that a guest ran.
Result reserve_driver(const VirtualMachine& vm, std::string& error);
// Read-only custody facts, bracketed by native material snapshots by callers.
// They retain original writers while another target is unsettled, and never
// grant admission, a physical hold or a driver dispatch.
Result fence_histories(const VirtualMachine& vm,
                      std::vector<one_drs_fence_proof::VMHistory>& histories,
                      std::string& error);
Result fence_projection(const VirtualMachine& vm, std::string& xml, std::string& error);
Result writer_released(const VirtualMachine& vm, const one_drs_fence_proof::VMHistory& source,
                       std::string& error);
// Caller holds VM -> native fence authority -> material guard and supplies the
// exact fresh registered physical claim. No host capacity or guest operation.
Result reconcile_fenced_attempt(VirtualMachine& vm, const one_drs_fence_proof::Proof& claim,
                               const one_drs_fence_proof::VMHistory& history, std::string& error);
// Exact, durable physical closure of an existing native power-off intent.
// Identity reads require the VM lock; commits additionally hold the material
// guard. Resumption requires both. This never synthesizes a MAD result.
Result fenced_poweroff_identity(const VirtualMachine& vm, std::string& identity, std::string& error);
Result resume_fenced_poweroff(VirtualMachine& vm, std::string& identity, std::string& error);
// VM lock held; owner-row locks are acquired without the low material guard.
struct PoweroffCompletion
{
    int plan_id = -2;
    int action_id = -1;
    std::string generation;
    bool plan_reconciled = false;
};
bool complete_fenced_poweroff(VirtualMachine&, const std::string&, PoweroffCompletion&, std::string&);
bool acknowledge_fenced_poweroff(VirtualMachine&, const std::string&, std::string&);
bool fenced_poweroff_plan_ready(const VirtualMachine&, const std::string&, std::string&);
// Close retained ancestors of an already powered-off placement using exact
// registered physical evidence. Same lock order as reconcile_fenced_attempt.
Result reconcile_closed_writers(const VirtualMachine& vm, const one_drs_fence_proof::Proof& claim,
                               const one_drs_fence_proof::VMHistory& history, std::string& error);
// No transfer or guest ticket exists on this exact native shared handoff.
// Only the existing idempotent capacity/history cancellation may consume it.
Result cancelable_handoff(const VirtualMachine& vm, std::string& error);
// Bounded leader maintenance. Cancels only exact no-driver handoffs whose
// target is ERROR, including interrupted capacity/history publication windows,
// and resumes already-recorded physical power-off closure after a restart.
void reconcile_unstarted_handoffs();
bool rebase_canceled_writer(const VirtualMachine& vm, int old_sequence,
                           std::int64_t old_history_stime, std::string& error);
int host_request(int host_id, int vm_id, int authenticated_uid,
                 const std::string& action, const std::string& request,
                 std::string& response, std::string& error);
}
#endif
