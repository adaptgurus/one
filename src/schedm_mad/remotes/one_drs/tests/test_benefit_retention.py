"""Compose real native custody + parser + solver on explicitly synthetic XML.

The native test helper writes only a temporary private directory. No record is
fed to a daemon, native acceptance is never claimed, and source fixtures cannot
qualify a workload or production release.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import unittest
import xml.etree.ElementTree as ET

import test_decision_evidence as custody
import test_benefit_parser as benefit


class BenefitRetentionCompositionTests(unittest.TestCase):
    def capture(self, threshold, *, missing_metrics=False):
        harness = custody.NativeDecisionEvidenceTests()
        harness.setUp()
        try:
            now = int(time.time())
            root = ET.fromstring(benefit.wire(
                {**benefit.QUALITY, "BALANCE_MIN_IMPROVEMENT": threshold},
                timestamp=None if missing_metrics else now,
                host_timestamp=now, started=now - 1000))
            cluster = root.find("CLUSTER_POOL/CLUSTER")
            ET.SubElement(cluster, "TEMPLATE_SHA256").text = custody.POLICY
            ET.SubElement(cluster.find("TEMPLATE/ONE_DRS"), "ENABLED").text = "NO"
            context = ET.SubElement(root, "ONE_DRS_CONTEXT")
            ET.SubElement(context, "RECOVERY_ONLY").text = "0"
            ET.SubElement(context, "BACKGROUND_VMS")
            request = ET.SubElement(root, "ONE_DRS_REQUEST")
            for field, value in (("NONCE", custody.REQUEST), ("CLUSTER_ID", "0"),
                                 ("TEMPLATE_SHA256", custody.POLICY)):
                ET.SubElement(request, field).text = value
            original = ET.tostring(root)
            data, record, unused = harness.prepare(original, 0)
            path = harness.base / "benefit-wire"
            custody.private_write(path, data)
            config, raw_config = harness.config()
            completed = subprocess.run([sys.executable, "-B", "-c", custody.CHILD,
                str(custody.SOURCE), str(harness.root), str(path), str(config)],
                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
            self.assertEqual(completed.returncode, 0, completed.stderr.decode())
            output = ET.fromstring(completed.stdout)
            if output.find("REQUEST_ERROR") is not None:
                detail = (record / "failure.json").read_text() if (record / "failure.json").exists() else "incomplete private record"
                self.fail("composed native source invocation failed: " + detail)
            complete = json.loads((record / "complete.json").read_bytes())
            trace = json.loads((record / "decision.json").read_bytes())
            placement = json.loads((record / "placements.json").read_bytes())
            self.assertEqual((record / "input.bin").read_bytes(), original)
            self.assertEqual((record / "config.bin").read_bytes(), raw_config)
            self.assertEqual(complete["state"], "RESULT_PREPARED")
            self.assertFalse(complete["native_acceptance_claimed"])
            self.assertEqual(trace["config_sha256"], custody.digest(raw_config))
            self.assertEqual(custody.digest((record / "placements.json").read_bytes()),
                             complete["files"]["placements.json"]["sha256"])
            self.assertEqual((record / "result.xml").read_bytes(), completed.stdout)
            self.assertIn("lib.mapper.benefit", trace["runtime"]["modules"])
            self.assertIn("lib.benefit_inputs", trace["runtime"]["modules"])
            expected = os.environ.get("ONEDRS_BENEFIT_DEPENDENCIES")
            if expected:
                for name in ("pulp.apis.coin_api", "xsdata", "yaml"):
                    identity = trace["runtime"]["modules"][name]
                    actual = Path(identity["path"])
                    if actual.is_relative_to(expected):
                        relative = actual.relative_to(expected)
                    else:
                        self.assertTrue(actual.is_relative_to("/usr/lib/one/python"), str(actual))
                        relative = actual.relative_to("/usr/lib/one/python")
                    selected = Path(expected) / relative
                    self.assertTrue(actual.samefile(selected), str(actual) + " is not the selected dependency file")
                    self.assertEqual(custody.digest(selected.read_bytes()), identity["sha256"])
            decision = placement["native_benefit_decision"]
            self.assertEqual(decision["inputs"]["decision_unix_seconds"],
                             trace["effective"]["decision_unix_seconds"])
            self.assertEqual(decision["policy"], trace["effective"]["benefit_policy"])
            self.assertFalse(decision["native_acceptance_claimed"])
            self.assertFalse(decision["production_qualification_claimed"])
            return output, decision
        finally:
            harness.tearDown()

    def test_actual_enabled_decision_and_primary_threshold_survive_private_custody(self):
        for threshold, reason, moves in (("0.26", "HOLD_BELOW_BENEFIT_THRESHOLD", 0),
                                         ("0.25", "BENEFIT_THRESHOLD_MET", 1)):
            with self.subTest(threshold=threshold):
                output, decision = self.capture(threshold)
                self.assertEqual(decision["reason"], reason)
                self.assertEqual(decision["expected_benefit"]["decimal"], "0.25")
                self.assertEqual(len(output.findall("ACTION")), moves)

    def test_missing_measurement_is_retained_without_primary_quality_credit(self):
        output, decision = self.capture("0.01", missing_metrics=True)
        self.assertEqual(decision["reason"], "HOLD_QUALITY_INPUT_UNAVAILABLE")
        self.assertIsNone(decision["expected_benefit"])
        self.assertFalse(decision["primary_comparison_available"])
        self.assertEqual(output.findall("ACTION"), [])


if __name__ == "__main__":
    unittest.main(verbosity=2)
