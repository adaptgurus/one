#ifndef NATIVE_DRIVER_REQUEST_H_
#define NATIVE_DRIVER_REQUEST_H_

#include <string>

class VirtualMachine;
class VirtualMachinePool;

// Native history owns this identity. It is never read from a user template.
// Copies into a new history sequence start with the default, empty value.
struct NativeDriverRequestState
{
    std::string token;
    std::string owner;
    std::string operation;
    // Written only by exact terminal response consumption. Manual retirement
    // deliberately leaves this empty and cannot mint source cleanup authority.
    std::string result;
    int state = -1;
    int lcm_state = -1;
    bool pending = false;
};

// A value captured from one MAD response and copied into the LCM queue.
// An empty value is reserved for an internal, pre-dispatch failure/recovery.
struct NativeDriverReply
{
    bool valid = true;
    bool external = false;
    std::string token;
    std::string operation;
    std::string status;
    std::string payload;
};

namespace one_drs_driver
{
const std::string& instance();
inline bool token_valid(const std::string& value)
{
    return value.size() == 64 &&
           value.find_first_not_of("0123456789abcdef") == std::string::npos;
}

// A manually retired request has an empty result. A protected internal
// completion can replay only the original consumed SUCCESS in this History.
inline bool consumed_confidential_success(const NativeDriverRequestState& ticket,
                                          const std::string& action,
                                          int state, int lcm_state)
{
    return (action == "DEPLOY" || action == "SHUTDOWN" || action == "CANCEL") &&
           !ticket.pending && ticket.result == "SUCCESS" && ticket.operation == action &&
           token_valid(ticket.token) && token_valid(ticket.owner) &&
           ticket.state == state && ticket.lcm_state == lcm_state;
}

// The caller holds the VM lock. Persistence precedes writing the MAD pipe.
// Non-lifecycle TM operations retain the vendor protocol.
bool prepare(VirtualMachine* vm, VirtualMachinePool* pool,
             const std::string& operation, std::string& payload);

NativeDriverReply parse(const std::string& operation,
                        const std::string& status,
                        const std::string& payload, bool legacy = false);

bool matches(const VirtualMachine* vm, const NativeDriverReply& reply);
// A read-only protected launch observation is tied to the original
// same-instance request. Neither a new request nor another effect is created.
bool launch_observation_allowed(const VirtualMachine* vm);
bool bind_launch_observation(const VirtualMachine* vm, std::string& payload);

bool critical_transfer_state(const VirtualMachine* vm);

// Re-check and consume under the same VM lock as the LCM transition. The
// history row is canonical; a failed consume never advances state or a plan.
bool consume(VirtualMachine* vm, VirtualMachinePool* pool,
             const NativeDriverReply& reply, const std::string& family);

// Explicit recovery cannot supersede a request on the current MAD pipe.
// After a daemon restart, only explicit manual reconciliation can retire the
// old instance's ticket. This is not evidence of hypervisor quiescence.
bool manual_recovery(VirtualMachine* vm, VirtualMachinePool* pool,
                     std::string& error);
}

#endif
