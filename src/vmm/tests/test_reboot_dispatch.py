"""Check the two distinct driver replies registered at VMM startup."""

import re
import unittest
from pathlib import Path


class RebootDispatch(unittest.TestCase):
    def test_each_restart_reply_has_its_own_handler(self):
        source = (Path(__file__).resolve().parents[1] / "VirtualMachineManager.cc").read_text()
        routes = re.findall(
            r"register_action\s*\(\s*VMManagerMessages::(REBOOT|RESET)\s*,\s*"
            r"bind\s*\(\s*&VirtualMachineManager::(\w+)\s*,",
            source,
        )
        self.assertCountEqual(routes, [("REBOOT", "_reboot"), ("RESET", "_reset")])


if __name__ == "__main__":
    unittest.main()
