"""Source-only regression: unchanged custom CPU still needs target admission.

Imports the actual frozen/candidate collector and executes its fixed remote
program with the inherited libvirt observation harness. No SSH, libvirt, native
API, host, or VM mutation is performed by this test.
"""
import copy
import importlib.util
import os
from pathlib import Path
import unittest
import xml.etree.ElementTree as ET


ROOT = Path(os.environ.get("ONEDRS_CPU_TEST_SOURCE_ROOT", str(Path(__file__).resolve().parents[3])))
FIXTURE = ROOT / "tools/onedrs_qualification/move_cpu/test_onedrs_cpu_preflight.py"
spec = importlib.util.spec_from_file_location("actual_cpu_collector_fixture", FIXTURE)
fixture = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixture)


class ColdCPUCompatibilityTests(unittest.TestCase):
    def setUp(self):
        self.remote = fixture.RemoteReadOnlyTests()
        self.remote.setUp()

    def target_request(self, live):
        request = self.remote.req("SOURCE")
        request["live"] = live
        source = self.remote.observe(request)
        target = copy.deepcopy(request)
        target.update(action="TARGET", source=source)
        return target

    def test_incompatible_custom_cpu_refuses_before_cold_admission(self):
        target = self.target_request("0")
        original = self.remote.ns["virsh"]

        def incompatible(*args, **kwargs):
            if args[0] == "hypervisor-cpu-compare":
                raise self.remote.ns["Refused"]("PROBE_REFUSED")
            return original(*args, **kwargs)

        self.remote.ns["virsh"] = incompatible
        with self.assertRaises(self.remote.ns["Refused"]):
            self.remote.observe(target)

    def test_compatible_cold_move_compares_the_actual_source_cpu(self):
        target = self.target_request("0")
        result = self.remote.observe(target)
        comparisons = [call for call in self.remote.calls if call[0][0] == "hypervisor-cpu-compare"]
        self.assertEqual(len(comparisons), 1)
        self.assertEqual(comparisons[0][1], target["source"]["cpu_xml"].encode())
        self.assertTrue(result["cpu_checked"])
        self.assertRegex(result["compare_sha256"], r"^[0-9a-f]{64}$")

    def test_cold_receipt_without_cpu_comparison_is_rejected(self):
        def observe(host, data, deadline):
            if data["action"] == "SOURCE":
                return fixture.source_profile()
            target = fixture.target_profile()
            target.update(cpu_checked=False, compare_sha256="")
            return target

        with self.assertRaises(fixture.collector.Unqualified):
            fixture.collector.collect(fixture.request(live="0"), observe)

    def test_live_and_cold_remain_distinct_with_cpu_comparison_for_both(self):
        def observe(host, data, deadline):
            return fixture.source_profile() if data["action"] == "SOURCE" else fixture.target_profile()

        proofs = [ET.fromstring(fixture.collector.collect(fixture.request(live=mode), observe, lambda: 1800000000))
                  for mode in ("0", "1")]
        self.assertEqual([p.findtext("LIVE") for p in proofs], ["0", "1"])
        self.assertEqual([p.findtext("CPU_CHECKED") for p in proofs], ["1", "1"])
        self.assertNotEqual(proofs[0].findtext("SEMANTIC_SHA256"), proofs[1].findtext("SEMANTIC_SHA256"))


if __name__ == "__main__":
    unittest.main()
