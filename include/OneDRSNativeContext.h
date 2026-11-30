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


// Recover only the original failed destination from the canonical immediate
// predecessor. The persisted authority, never these cursors, decides whether
// the exact source cleanup is still authorized.
inline bool cleanup_context_from_history(const VirtualMachine& vm, Context& out,
                                         CleanupIdentity& identity, std::string& error)
{
    out = {};
    identity = {};
    if (!vm.hasHistory() || !vm.hasPreviousHistory() || !vm.has_cleanup_identity() ||
        vm.history_sequence() <= 0 || vm.get_hid() < 0 || vm.get_ds_id() < 0)
    { error = "Native source cleanup has no complete canonical history identity"; return false; }
    std::string body;
    ObjectXML previous(vm.native_history_xml(body, true));
    int sequence = -1, target = -1, ds = -1, pid = -2, aid = -1;
    std::string generation;
    previous.xpath(sequence, "/HISTORY/SEQ", -1);
    previous.xpath(target, "/HISTORY/HID", -1);
    previous.xpath(ds, "/HISTORY/DS_ID", -1);
    previous.xpath(pid, "/HISTORY/PLAN_ID", -2);
    previous.xpath(aid, "/HISTORY/ACTION_ID", -1);
    previous.xpath(generation, "/HISTORY/PLAN_ACTION_GENERATION", "");
    if (sequence != vm.history_sequence() - 1 || target < 0 || target == vm.get_hid() ||
        ds != vm.get_ds_id() || pid < -1 || aid < 0 ||
        generation.size() != 64 || generation.find_first_not_of("0123456789abcdef") != std::string::npos)
    { error = "Native source cleanup predecessor does not identify the failed action"; return false; }
    out.plan_id = pid; out.action_id = aid; out.generation = generation;
    out.vm_id = vm.get_oid(); out.operation = "migrate";
    out.source_host_id = vm.get_hid(); out.target_host_id = target;
    out.datastore_id = ds; out.transition = Transition::CLEANUP;
    identity = {vm.cleanup_nonce(), vm.cleanup_owner(), vm.history_sequence()};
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
        cleanup = vm.cleanup_pending();
        required = cleanup || (vm.hasHistory() && vm.capacity_enforced() &&
                               !vm.plan_action_generation().empty());
        if (!required) { result = UNPROTECTED; return; }
        identified = cleanup ? cleanup_context_from_history(vm, context, cleanup_identity, failure) :
                               context_from_history(vm, transition, context, failure);
        if (!identified) { result = STALE; return; }
        result = cleanup ? continue_cleanup(context, cleanup_identity, failure) :
                           continue_action(context, failure);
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
    bool cleanup_action() const { return cleanup; }
    const Context& identity() const { return context; }
    void close() { owner.reset(); }
    void transition(Transition phase)
    {
        close();
        context.transition = cleanup ? Transition::CLEANUP : phase;
        if (identified && result == OK) owner.reset(new ContextScope(context));
    }

    bool authorize_first(std::string& error)
    {
        close();
        if (!required || result == UNPROTECTED) return true;
        if (!identified || result != OK) { error = failure; return false; }
        if (cleanup) { error = "Source cleanup cannot acquire placement dispatch authority"; return false; }
        return authorize_dispatch(context, error) == OK;
    }

    bool next_dispatch(std::string& error)
    {
        close();
        if (!required || result == UNPROTECTED) return true;
        if (!identified) { error = failure; return false; }
        return (cleanup ? continue_cleanup(context, cleanup_identity, error) :
                          continue_dispatch(context, error)) == OK;
    }

    bool finish(const VirtualMachine& locked_vm, bool success, std::string& error,
                const std::function<int()>& persist_terminal = {})
    {
        close();
        if (!required || result == UNPROTECTED) return true;
        if (!identified) { error = failure; return false; }
        if (cleanup)
            return finish_cleanup(locked_vm, context, cleanup_identity, success, persist_terminal, error) == OK;
        auto terminal = context;
        terminal.transition = success ? Transition::COMPLETE : Transition::CLEANUP;
        return finish_action(terminal, success, error) == OK;
    }

private:
    Context context;
    CleanupIdentity cleanup_identity;
    std::unique_ptr<ContextScope> owner;
    bool required = false, identified = false, cleanup = false;
    int result = STALE;
    std::string failure;
};
}
#endif
