#ifndef ONE_DRS_FENCED_RECOVERY_H
#define ONE_DRS_FENCED_RECOVERY_H
#include <string>
#include <vector>
#include <set>
#include "OneDRSFenceProof.h"
class VirtualMachine;
class Host;

// Authentication and native metadata only. This authority never powers a host,
// moves a VM, supplies an alternate placement database, or retries an action.
namespace one_drs_fenced_recovery
{
enum Result { KNOWN = 0, ABSENT = 1, INVALID = -1 };

// A power fence does not prove durable firmware or TPM state. Current recovery
// supports explicit plain BIOS domains or the enrolled continuous shared-state
// profile; check source custody and target runtime. target_hid=-1 validates
// source eligibility for scheduler input.
bool security_supported(const VirtualMachine& vm, int target_hid, std::string& error);

// Shared-state consumers call these under native MutationScope. These perform
// only coherent get_ro/SystemDB reads and never take the authority writer mutex.
bool configuration_identity(std::string& sha256, std::string& error);
bool configured_host_identity(int host_id, const std::string& uuid,
                              const std::string& incarnation, std::string& error);
bool physical_hold(int host_id, const std::string& boot_id, int target_host_id,
                   std::int64_t& expires_at, std::string& error);
// Closure-only evidence for this exact original History and boot. It grants
// no survivor, guest execution or destination admission.
bool physical_closure(const one_drs_fence_proof::VMHistory& history, const std::string& boot_id,
                      std::string& claim_sha256, std::int64_t& expires_at, std::string& error);

// Read-only native snapshots, safe while the caller holds VM -> VMGroup. No
// mutable peer VM/host lock is acquired. KNOWN is a source placement fact only;
// it does not authorize membership/policy edits or bypass pending transitions.
Result known_source(const VirtualMachine& vm, int& source_hid, std::string& error,
                    int target_hid = -1, one_drs_fence_proof::Proof* verified = nullptr);

// A scoped proof grants only its exact, still-ready native host identities.
// Callers must obtain the proof via known_source or history_source.
bool target_permitted(const one_drs_fence_proof::Proof& proof, const Host& target);

// Final LCM check of the immediate canonical predecessor after the API has
// published an enforced UNKNOWN-origin target History. No synthesized VM/XML.
Result known_admitted_source(const VirtualMachine& vm, int& source_hid, std::string& error);

// Serialize exact verified authority before the scheduler's material input is
// hashed. UNKNOWN candidates without a current context are always refused.
Result snapshot(const std::vector<const VirtualMachine*>& vms,
                std::string& xml, std::string& error,
                const std::set<int>& stranded = {});

// Leader maintenance repairs exact no-driver shared handoffs and missing native
// RESCHED publication for a still-current durable production claim. No fence RPC, driver request,
// proof renewal, destination choice or power/storage action is replayed.
// Returns true for a new durable queue request or a once-per-proof/term wake-up.
bool reconcile_pending();

// Call only after native HOST ADMIN authorization. Only normal SystemDB writes
// are used; they invalidate native material admission through LogDB.
int register_context(int host_id, const std::string& envelope,
                     std::string& receipt, std::string& error);
int refresh_context(int host_id, const std::string& envelope,
                    std::string& receipt, std::string& error);
int revoke_context(int host_id, const std::string& envelope,
                   std::string& receipt, std::string& error);
int info(int host_id, std::string& receipt, std::string& error);
}
#endif
