"""A synchronous retry of PLACE must not reacquire the caller's plan lock."""

from pathlib import Path
import re
import unittest


class PlacementLockOrder(unittest.TestCase):
    def test_rejected_actions_use_scheduler_retry_window(self):
        source = (Path(__file__).resolve().parents[1] / "PlanManager.cc").read_text()
        methods = re.split(r"^(?:bool|void|int) PlanManager::", source, flags=re.M)
        for name in ("action_finished", "execute_plans"):
            method, = [m for m in methods if m.startswith(name + "(")]
            with self.subTest(method=name):
                self.assertIn("plan_id == -1 && plan->state() == PlanState::DONE", method)
                self.assertNotIn("plan_id == -1 && plan->state() != PlanState::APPLYING", method)

    def test_terminal_callbacks_release_the_locked_plan(self):
        source = (Path(__file__).resolve().parents[1] / "PlanManager.cc").read_text()
        methods = re.split(r"^(?:bool|void|int) PlanManager::", source, flags=re.M)
        callers = [method for method in methods if "->place_finished();" in method]
        self.assertEqual(len(callers), 3)
        for method in callers:
            with self.subTest(method=method.split("(")[0]):
                before = method.split("->place_finished();")[0]
                lock = before.rfind("plan_pool->get(plan_id)")
                self.assertGreaterEqual(lock, 0)
                release = before.rfind("plan.reset();")
                self.assertGreater(release, lock)
                self.assertNotIn("plan->", before[release:])


if __name__ == "__main__":
    unittest.main()
