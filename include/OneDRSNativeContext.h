#ifndef ONE_DRS_NATIVE_CONTEXT_H_
#define ONE_DRS_NATIVE_CONTEXT_H_

#include "OneDRSAdmission.h"
#include "VirtualMachine.h"

namespace one_drs_admission
{
// Caller holds the canonical VM lock. This function reads only server-owned
// History and acquires no lock. A constructed Context is not an authorization:
// continue_action must validate the already existing lease before owned writes.
// Capture before history copies; rollback must retain the original destination.
inline bool context_from_history(const VirtualMachine& vm, Transition transition,
                                 Context& out, std::string& error)
{
    out = {};
    if (!vm.hasHistory())
    {
        error = "Native action has no canonical history";
        return false;
    }
    const auto& generation = vm.plan_action_generation();
    if (!vm.capacity_enforced() || vm.plan_id() < -1 ||
        vm.action_id() < 0 || generation.size() != 64 ||
        generation.find_first_not_of("0123456789abcdef") != std::string::npos ||
        vm.get_hid() < 0 || vm.get_ds_id() < 0)
    {
        error = "Native action has no complete enforced admission identity";
        return false;
    }

    const int origin = vm.enforced_admission_state();
    const int origin_lcm = vm.enforced_admission_lcm_state();
    const bool deploy = (origin == VirtualMachine::HOLD || origin == VirtualMachine::PENDING ||
                         origin == VirtualMachine::STOPPED || origin == VirtualMachine::UNDEPLOYED) &&
                        origin_lcm == VirtualMachine::LCM_INIT;
    const bool migrate = (origin == VirtualMachine::ACTIVE &&
                          (origin_lcm == VirtualMachine::RUNNING || origin_lcm == VirtualMachine::UNKNOWN)) ||
                         ((origin == VirtualMachine::POWEROFF || origin == VirtualMachine::SUSPENDED) &&
                          origin_lcm == VirtualMachine::LCM_INIT);
    if ((!deploy && !migrate) ||
        (migrate && (!vm.hasPreviousHistory() || vm.get_previous_hid() < 0)))
    {
        error = "Native action origin cannot identify a deploy or migration continuation";
        return false;
    }

    out.plan_id = vm.plan_id();
    out.action_id = vm.action_id();
    out.generation = generation;
    out.vm_id = vm.get_oid();
    out.operation = deploy ? "deploy" : "migrate";
    out.source_host_id = deploy ? -1 : vm.get_previous_hid();
    out.target_host_id = vm.get_hid();
    out.datastore_id = vm.get_ds_id();
    out.transition = transition;
    error.clear();
    return true;
}

// A short server identity scope, not a lock. It never acquires a lease.
// Terminal callbacks may persist physical cleanup after invalidation, but their
// completion returns false and cannot report protected DONE. Call close() before
// handing work to any driver; asynchronous preparation rechecks dispatch again.
class LifecycleContext
{
public:
    LifecycleContext(const VirtualMachine& vm, Transition transition,
                     bool terminal = false)
    {
        required = vm.hasHistory() && vm.capacity_enforced() &&
                   !vm.plan_action_generation().empty();
        if (!required) { result = UNPROTECTED; return; }
        identified = context_from_history(vm, transition, context, failure);
        if (!identified) { result = STALE; return; }
        result = continue_action(context, failure);
        if (result == OK)
            owner.reset(new ContextScope(context));
        else if (terminal && result != UNPROTECTED)
        {
            auto cleanup = context;
            cleanup.transition = Transition::CLEANUP;
            owner.reset(new ContextScope(cleanup));
        }
    }

    bool valid() const { return result == OK || result == UNPROTECTED; }
    const std::string& error() const { return failure; }
    bool protected_action() const { return result != UNPROTECTED && required; }
    const Context& identity() const { return context; }
    void close() { owner.reset(); }
    void transition(Transition phase)
    {
        close();
        context.transition = phase;
        if (identified && result == OK) owner.reset(new ContextScope(context));
    }

    bool authorize_first(std::string& error)
    {
        close();
        if (!required || result == UNPROTECTED) return true;
        if (!identified || result != OK) { error = failure; return false; }
        return authorize_dispatch(context, error) == OK;
    }

    bool next_dispatch(std::string& error)
    {
        close();
        if (!required || result == UNPROTECTED) return true;
        if (!identified) { error = failure; return false; }
        return continue_dispatch(context, error) == OK;
    }

    bool finish(bool success, std::string& error)
    {
        close();
        if (!required || result == UNPROTECTED) return true;
        if (!identified) { error = failure; return false; }
        auto terminal = context;
        terminal.transition = success ? Transition::COMPLETE : Transition::CLEANUP;
        return finish_action(terminal, success, error) == OK;
    }

private:
    Context context;
    std::unique_ptr<ContextScope> owner;
    bool required = false, identified = false;
    int result = STALE;
    std::string failure;
};
}
#endif
