#ifndef ONE_DRS_MOVE_H_
#define ONE_DRS_MOVE_H_

#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

class Plan;
class PlanAction;
class VirtualMachine;
class VMGroup;
class RequestAttributes;

namespace one_drs_move
{
constexpr const char* CAPABILITY = "NATIVE_DESTINATION_PLACEMENT_CAS_V1";
constexpr long long PREFLIGHT_TTL_SECONDS = 300;

struct Finding
{
    std::string id, code, detail;
};

struct Snapshot
{
    int vm_id=-1, uid=-1, gid=-1, source=-1, target=-1, cluster=-1;
    int datastore=-1, sequence=-1, state=-1, lcm=-1;
    bool live=false;
    long long expires_at=0;
    std::string realm, resource, tenant, grant, vm_sha, sha;
    std::vector<Finding> blocks, violations;
    std::string to_xml() const;
    bool from_xml(const std::string&);
    std::set<std::string> violation_ids() const;
};

struct MoveRequest
{
    int target=-1;
    bool live=false;
    long long expires_at=0;
    std::string operation, nonce, actor, resource, tenant, reason;
    std::set<std::string> waive;
    std::string to_xml() const;
    bool from_xml(const std::string&, std::string& error);
};

struct Record
{
    Snapshot snapshot;
    MoveRequest request;
    int caller_uid=-1, caller_gid=-1;
    unsigned long long term=0;
    std::string request_sha, generation, instance, phase="PREPARED";
    std::string group_sha, compatibility_proof_sha;
    std::string no_dispatch_proof,terminal_proof;
    bool exercised=false;
    std::string to_xml() const;
    bool from_xml(const std::string&);
};

// A received pre-claim refusal still has durable nonce lineage. It contains no
// invented VM history or placement; readback returns this distinct XML arm.
struct Refusal
{
    int vm_id=-1,caller_uid=-1,caller_gid=-1;
    long long refused_at=0;
    MoveRequest request;
    std::string snapshot_sha,request_sha,realm,code,proof;
    std::string to_xml() const;
    std::string proof_sha() const;
    bool from_xml(const std::string&);
};

struct JournalBackend
{
    std::function<bool(std::string&)> read;
    std::function<bool(const std::string&)> write;
    std::function<bool(const std::string&,std::string&)> read_archive;
    std::function<bool(const std::string&,const std::string&)> write_archive;
};

// Lower than native object/plan locks. No further native object lock may be
// acquired while this guard lives. Reads never settle or authorize a request.
class Journal
{
public:
    explicit Journal(int vm_id);
    Journal(int vm_id, JournalBackend);
    bool ready() const { return valid; }
    bool idle() const;
    const Record* find(const std::string& nonce);
    const Refusal* refusal(const std::string& nonce);
    const Record* unresolved() const;
    bool prepare(const Record&, std::string& error);
    bool refuse(const Refusal&, std::string& error);
    bool transition(const std::string& nonce, const std::string& expected,
                    const std::string& next, bool exercised,
                    const std::string& no_dispatch_proof, std::string& error,
                    const std::string& terminal_proof="");
private:
    bool save(std::string& error);
    bool load_archive(const std::string& nonce);
    bool make_room(size_t incoming_bytes,std::string& error);
    static std::mutex mutex;
    std::unique_lock<std::mutex> lock;
    JournalBackend backend;
    int vm_id;
    bool valid=false;
    std::vector<Record> records;
    std::vector<Refusal> refusals;
    std::set<std::string> archive_reads;
    std::map<std::string,Record> archived_records;
    std::map<std::string,Refusal> archived_refusals;
};

// Only the native XML-RPC owner may consume a cached proof and publish a plan.
bool preflight(int vm_id, int target, bool live, const RequestAttributes&,
               std::string& response, std::string& error);
bool checked(int vm_id, const std::string& snapshot, const std::string& request,
             const RequestAttributes&, std::string& error,bool& rejected_before_claim);
bool readback(int vm_id, const std::string& nonce, const RequestAttributes&,
              std::string& response, std::string& error);

// Scheduler transport is only the existing native matcher and proof producer.
void scheduler_failed(const std::string& nonce, const std::string& error);
bool scheduler_input(const std::string& nonce, const std::string& native_input,
                     std::string& error);
bool scheduler_response(const std::string& payload, int cluster_id);

// These methods do not allocate a lease or invoke a driver. The owner is the
// existing checked native Plan/OneDRSAdmission state machine.
bool idle(int vm_id);
bool settle_completed(const Plan&,std::string& error);
// Bounded leader maintenance for abandoned PREPARED/AUTHORIZED requests.
// Never dispatch, repeat a move or infer closure of a dispatched attempt.
void reconcile_undispatched();
// Historical physical closure is not a successful move or a no-dispatch refusal.
bool reconcile_physical_closure(int vid, int plan_id, int action_id,
                                const std::string& generation, const std::string& nonce,
                                const std::string& identity, std::string& error);
bool action_authority(const Plan&, const PlanAction&, bool& live, std::string& error);
bool action_dispatch(const Plan&, const PlanAction&, std::string& error);
// api_invoked is true only at the synchronous native API return boundary.
// Other planner failures cannot manufacture an observed API refusal.
void action_result(const Plan&, const PlanAction&, bool api_accepted, bool api_invoked=false);
void action_finished(const Plan&, bool successful);
bool placement_waivers(const VirtualMachine&, int target, const VMGroup&,
                       const std::string& explicit_nonce,
                       std::set<std::string>& waiver_ids, std::string& error);
bool dispatch_vm(const VirtualMachine&, int target, bool live,
                 const RequestAttributes&, std::string& error,bool final_history=false);
std::string violation_id(const VMGroup&, int vm_id, int target,
                         const std::string& code, int peer_id);

// PlanManager calls this only while holding its cluster and plan locks, before
// persistence. No user-provided plan or proof can use this internal boundary.
bool publish_authority(const Record&, const std::string& material_token,
                       const std::string& base_plan_sha, Plan& current,
                       const Plan& proposed, std::string& error);
}
#endif
