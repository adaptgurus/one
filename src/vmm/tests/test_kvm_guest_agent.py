"""Guard the KVM generator's device section, including the optional QGA port."""

import re
import unittest
from pathlib import Path


class GuestAgentChannel(unittest.TestCase):
    def test_one_devices_group_contains_the_agent(self):
        source = (Path(__file__).resolve().parents[1] / "LibVirtDriverKVM.cc").read_text()
        tags = re.findall(r'<devices>|</devices>|org\.qemu\.guest_agent\.0',
                          re.sub(r"//.*", "", source))
        self.assertEqual(tags, ["<devices>", "org.qemu.guest_agent.0", "</devices>"])
        read = source.index('"FEATURES", "GUEST_AGENT", guest_agent')
        guard = source.index("if ( guest_agent )")
        self.assertLess(read, guard)
        self.assertLess(guard, source.index("org.qemu.guest_agent.0"))


if __name__ == "__main__":
    unittest.main()
