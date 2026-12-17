"""Exercise missing and zero observations through the native PLACE wire format."""
import base64
import contextlib
import io
from pathlib import Path
import runpy
import sys
import unittest
from unittest.mock import patch
from xml.etree import ElementTree as ET

import test_benefit_parser as native
from test_pending_capacity_regression import pending_wire


class InitialPlacementObservations(unittest.TestCase):
    def test_incomplete_native_policy_is_refused_without_a_plan_or_traceback(self):
        from test_reserve_input import POLICY, bound_input, wire

        policy = POLICY.copy()
        del policy["MAX_GROUP_MIGRATIONS"]
        root = bound_input(mode="PLACE", resource=-1, policy=policy)
        root.append(ET.fromstring(pending_wire()).find("HOST_POOL"))
        request = base64.b64encode(wire(root)).decode()
        entry = Path(__file__).resolve().parents[1] / "place"
        out, err = io.StringIO(), io.StringIO()
        with patch.object(sys, "stdin", io.StringIO(request)), patch.object(sys, "path", sys.path[:]), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            main = runpy.run_path(str(entry))["main"]
            self.assertEqual(main(), 1)
        self.assertEqual(out.getvalue(), "")
        self.assertIn("missing: MAX_GROUP_MIGRATIONS", err.getvalue())
        self.assertEqual(len(err.getvalue().splitlines()), 1)

    def test_unobserved_capacity_cannot_look_like_free_space(self):
        for path in ("MONITORING", "MONITORING/CAPACITY", "MONITORING/CAPACITY/USED_MEMORY",
                     "HOST_SHARE/CPU_USAGE"):
            with self.subTest(path=path):
                root = ET.fromstring(pending_wire())
                host = root.find("HOST_POOL/HOST")
                prefix, _, field = path.rpartition("/")
                parent = host.find(prefix) if prefix else host
                parent.remove(parent.find(field))
                actor = native.parser(ET.tostring(root), mode="PLACE")
                with self.assertRaisesRegex(ValueError, "Host 1 lacks placement observations"):
                    actor.build_optimizer()

    def test_an_observed_idle_host_can_accept_work(self):
        actor = native.parser(pending_wire(), mode="PLACE")
        optimizer = actor.build_optimizer()
        optimizer.map()
        self.assertEqual(set(optimizer._opt_placement), {1, 2})
        self.assertTrue(all(optimizer._opt_placement.values()))


if __name__ == "__main__":
    unittest.main()
