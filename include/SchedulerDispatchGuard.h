// LayerSentry's optional OpenNebula 7.4 PlanManager admission transport.
// This is a dispatch admission boundary, not cancellation of asynchronous work.
#ifndef LAYERSENTRY_SCHEDULER_DISPATCH_GUARD_H
#define LAYERSENTRY_SCHEDULER_DISPATCH_GUARD_H
#include <string>
#include <cstdint>
class SchedulerDispatchGuard
{
public:
    explicit SchedulerDispatchGuard(bool required): required(required) {}
    ~SchedulerDispatchGuard();
    SchedulerDispatchGuard(const SchedulerDispatchGuard&) = delete;
    SchedulerDispatchGuard& operator=(const SchedulerDispatchGuard&) = delete;
    bool admit(const std::string& action);
    // Mark API entry immediately before invoking the native API. An accepted
    // request abandoned before entry is explicitly cancelled; an unknown API
    // outcome is NEVER described as a pre-API cancellation.
    void begin_api() { api_started = true; }
    void complete(int native_result);
    bool denied() const { return refused; }
    static std::string quote(const std::string&);
    static constexpr const char* protocol = "layersentry.oned.dispatch/v1";
    static constexpr const char* socket_path = "/run/layersentry-hostenroll-dispatch/guard.sock";
private:
    bool required = false;
    bool attempted = false;
    bool refused = false;
    bool admitted = false;
    bool api_started = false;
    int fd = -1;
    std::string nonce;
    std::string original_request;
    bool connect_guard();
    int64_t deadline = 0;
    bool packet(const std::string&, std::string&, int64_t);
    void cancel();
};
#endif
