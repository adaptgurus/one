#ifndef ONE_DRS_SHARED_SECURITY_H
#define ONE_DRS_SHARED_SECURITY_H

#include <string>
#include <cstdint>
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
bool rebase_canceled_writer(const VirtualMachine& vm, int old_sequence,
                           std::int64_t old_history_stime, std::string& error);
int host_request(int host_id, int vm_id, int authenticated_uid,
                 const std::string& action, const std::string& request,
                 std::string& response, std::string& error);
}
#endif
