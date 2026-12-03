#!/usr/bin/env python3
"""Source caller and configuration applicability checks; not live evacuation."""
from pathlib import Path
import unittest
R=Path(__file__).resolve().parents[2]
class Maintenance(unittest.TestCase):
    def test_native_live_capability(self):
        s=(R/"src/rm/xml-rpc/OneDRSOperatorXRPC.cc").read_text()
        self.assertIn('get_configuration_attribute("LIVE_RESCHEDS",live)',s)
        self.assertIn('return live == 1;',s)
        self.assertRegex(s,r'if \(live_maintenance_configured\(\)\)\s+extra \+= "<OPERATOR_RESCHED_CAS>')
        op=s[s.index("        if (action == VMAction::RESCHED)\n        {"):]
        self.assertLess(op.index("if (!live_maintenance_configured())"),op.index("stamp_vm(*vm"))
        self.assertLess(op.index("if (!live_maintenance_configured())"),op.index("vm->set_resched(true)"))
        self.assertIn("source->get_state() != Host::DISABLED",op)
    def test_global_live_source_only(self):
        s=(R/"src/rm/api/VirtualMachineAPI.cc").read_text()
        self.assertIn("att.plan_action.plan_id == -1 && live",s)
        plan=(R/"src/schedm/PlanManager.cc").read_text()
        self.assertIn("plan.cid() == -1 && !checked",plan)
        self.assertIn("plan_id!=-1 || !action_live || !target",plan)
        self.assertIn("one_drs_production::scheduled_target(vm,*target,*cluster,",plan)
        production=(R/"include/OneDRSProduction.h").read_text()
        self.assertIn("host.get_state() != Host::MONITORED",production)
        vm=(R/"src/vm/VirtualMachine.cc").read_text()
        self.assertIn("maintenance_reschedule && is_resched() && source->get_state() == Host::DISABLED",vm)
        self.assertIn("destination->get_state() != Host::MONITORED",vm)
if __name__=="__main__":unittest.main(verbosity=2)
