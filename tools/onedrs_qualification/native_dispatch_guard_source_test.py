#!/usr/bin/env python3
"""Source-level checks of the integrated dispatch boundary, not live admission."""
from pathlib import Path
import unittest
ROOT=Path(__file__).resolve().parents[2]
def read(p):return (ROOT/p).read_text()
class DispatchGuard(unittest.TestCase):
    def test_optional_legacy_but_no_marked_host_bypass(self):
        s=read("src/schedm/PlanManager.cc")
        a=s[s.index("bool PlanManager::start_action("):s.index("void PlanManager::action_finished(")]
        self.assertLess(a.index("!dispatch_guard && action_requires_enrollment_guard(action)"),a.index("one_drs_admission::begin_action"))
        self.assertLess(a.index("guard.admit(authorized)"),a.index("action.state(PlanState::APPLYING)"))
        self.assertLess(a.index("guard.admit(authorized)"),a.index("one_drs_move::action_dispatch"))
        self.assertIn("!action_requires_enrollment_guard(action, &vm)",a)
        self.assertIn("one_drs_production::scheduled_target(vm,*target,*cluster,",a)
        self.assertIn("plan_id>=0 || degraded,policy_error",a)
    def test_actual_vm_lock_precedes_guard_recheck_and_history(self):
        s=read("src/rm/api/VirtualMachineAPI.cc")
        for name,next_name in (("deploy","action"),("migrate","disk_save_as")):
            a=s[s.index("Request::ErrorCode VirtualMachineAPI::"+name+"("):s.index("Request::ErrorCode VirtualMachineAPI::"+next_name+"(")]
            self.assertLess(a.index("vmpool->get(vid)"),a.index("scheduler_validate(*vm)"))
            self.assertLess(a.index("scheduler_validate(*vm)"),a.index("add_history(vm.get()"))
        a=s[s.index("int VirtualMachineAPI::add_history("):]
        self.assertLess(a.index("vm->add_history("),a.index("att.scheduler_history_attempted = true"))
        self.assertLess(a.index("att.scheduler_history_attempted = true"),a.index("vmpool->upsert_checked_history(vm)"))
        self.assertLess(a.index("att.scheduler_history_attempted = true"),a.index("vmpool->insert_history(vm)"))
        self.assertIn("vm->plan_action_generation(att.plan_action.generation)",a)
    def test_no_dispatch_is_only_pre_history(self):
        s=read("src/schedm/PlanManager.cc")
        a=s[s.index("bool PlanManager::start_action("):s.index("void PlanManager::action_finished(")]
        self.assertLess(a.index("guard.begin_api()"),a.index("api.deploy("))
        self.assertLess(a.index("api.migrate("),a.index("guard.complete("))
        self.assertIn("!ra.scheduler_history_attempted",a)
        self.assertIn("no_dispatch ? Request::ONEDRS_NO_DISPATCH : rc",a)
        t=read("src/schedm/SchedulerDispatchGuard.cc")
        self.assertIn("admitted && !api_started",t)
        self.assertIn("SO_PEERCRED",t)
        self.assertIn("CLOCK_BOOTTIME",t)
        self.assertIn("MSG_TRUNC",t)
    def test_fenced_source_is_not_new_physical_authority(self):
        s=read("src/schedm/PlanManager.cc")
        a=s[s.index("bool verified_guarded_fenced_source("):s.index("bool action_requires_enrollment_guard(")]
        for token in ('"DEGRADED_RECOVERY"','VirtualMachine::UNKNOWN','Host::ERROR','one_drs_production::selected',
                      'one_drs_fenced_recovery::known_source','source==locked->get_hid()',
                      'proof.survivor_scope','!proof.physical_evidence_sha256.empty()'):
            self.assertIn(token,a)
        self.assertIn('verified_guarded_fenced_source(plan,action,&vm)',s)
    def test_exact_device_readset(self):
        s=read("src/schedm/PlanManager.cc")
        a=s[s.index("std::string dispatch_action("):s.index("bool host_requires_enrollment_guard(")]
        for token in ('"NIC"', '"NIC_ALIAS"', '"PCI"', '"NETWORK_ID"', '"DISK"', '"DATASTORE_ID"', 'generation','fenced_source'):
            self.assertIn(token,a)
        self.assertIn("get_fence_incarnation()",s)
if __name__=="__main__":unittest.main(verbosity=2)
