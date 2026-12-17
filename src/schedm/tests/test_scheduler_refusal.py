"""A refused first placement must not poison the successful VM's readback."""

from pathlib import Path
import unittest


class RefusalRouting(unittest.TestCase):
    def test_initial_refusal_is_distinct_from_lifecycle_failure(self):
        src = Path(__file__).resolve().parents[2]
        api = (src / "rm/api/VirtualMachineAPI.cc").read_text()
        history = api.split("int VirtualMachineAPI::add_history(", 1)[1].split("vm->add_history(", 1)[0]
        self.assertIn("proof == one_drs_admission::PROOF_REQUIRED", history)
        self.assertIn("!vm->hasHistory()", history)
        self.assertIn("att.plan_action.plan_id == -1", history)
        self.assertIn("!att.plan_action.generation.empty()", history)
        self.assertIn("Request::ONEDRS_NO_DISPATCH", history)
        manager = (src / "schedm/PlanManager.cc").read_text()
        branch = manager.split("auto error_msg = Request::failure_message(rc, ra, aname", 1)[1]
        for guard in ("no_dispatch", "plan_id == -1", "rc == Request::ONEDRS_NO_DISPATCH",
                      "admission == one_drs_admission::OK", "vm_action == VMActions::DEPLOY_ACTION",
                      "vm->get_state() == VirtualMachine::PENDING", "!vm->hasHistory()"):
            self.assertIn(guard, branch.split('vm->set_template_error_message("SCHED_MESSAGE"', 1)[0])
        self.assertIn('vm->set_template_error_message("SCHED_MESSAGE", error_msg)', branch)
        self.assertIn("vm->set_template_error_message(error_msg)", branch)
        self.assertNotIn("clear_template_error_message()", branch)


if __name__ == "__main__":
    unittest.main()
