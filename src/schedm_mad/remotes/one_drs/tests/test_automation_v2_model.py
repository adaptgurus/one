"""Actual xsdata/libxml2 parsing of synthetic native public status shapes.

The field order follows OneDRSAutomation.cc::status_xml. No synthetic ID or
status grants release authority, and parsed status is not an Allows decision.
"""
import dataclasses
from pathlib import Path
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET

from lib.models.cluster import Cluster
from xsdata.formats.dataclass.parsers import XmlParser
from xsdata.formats.dataclass.serializers import XmlSerializer
import test_automation_qualification_model as legacy


FIELDS = ("RUNTIME_MANIFEST_SHA256", "CONFIG_SHA256", "POLICY_SHA256",
          "ISSUED_UNIX_SECONDS", "EXPIRES_UNIX_SECONDS")


def document(state="QUALIFIED", version=2):
    root = ET.fromstring(legacy.AutomationQualificationModelTests.document(state))
    node = root.find("ONE_DRS_AUTOMATION_QUALIFICATION")
    node.find("VERSION").text = str(version)
    values = ("d" * 64, "e" * 64, "f" * 64, "1800000000", "1800043200")
    if state == "DISABLED":
        values = ("", "", "", "0", "0")
    for key, value in zip(FIELDS, values):
        ET.SubElement(node, key).text = value
    return root


def parse(root):
    return XmlParser().from_bytes(ET.tostring(root), Cluster)


class AutomationV2ModelTests(unittest.TestCase):
    def validate_schema(self, root):
        schema = Path(__file__).resolve().parents[5] / "share/doc/xsd/cluster.xsd"
        for node in root.iter():
            node.tag = "{http://opennebula.org/XMLSchema}" + node.tag
        with tempfile.TemporaryDirectory(prefix="native-public-schema-") as directory:
            path = Path(directory) / "cluster.xml"
            path.write_bytes(ET.tostring(root))
            result = subprocess.run(["/usr/bin/xmllint", "--nonet", "--noout", "--schema",
                                     str(schema), str(path)], capture_output=True, timeout=10)
            return result.returncode, result.stderr.decode()

    def test_v2_qualified_actual_parse_and_roundtrip_retains_all_thirteen_fields(self):
        before = parse(document())
        q = before.one_drs_automation_qualification
        self.assertEqual((q.version, q.state, q.runtime_manifest_sha256, q.config_sha256,
                          q.policy_sha256, q.issued_unix_seconds, q.expires_unix_seconds),
                         (2, "QUALIFIED", "d" * 64, "e" * 64, "f" * 64, 1800000000, 1800043200))
        self.assertEqual(q.physical_qualification, "NOT_MEASURED")
        xml = XmlSerializer().render(before)
        node = ET.fromstring(xml).find("ONE_DRS_AUTOMATION_QUALIFICATION")
        self.assertEqual(len(node), 13)
        self.assertEqual([x.tag for x in node][-5:], list(FIELDS))
        self.assertEqual(dataclasses.asdict(XmlParser().from_string(xml, Cluster)), dataclasses.asdict(before))

    def test_v2_disabled_preserves_explicit_empty_hashes_and_zero_interval(self):
        model = parse(document("DISABLED"))
        q = model.one_drs_automation_qualification
        self.assertEqual((q.runtime_manifest_sha256, q.config_sha256, q.policy_sha256), ("", "", ""))
        self.assertEqual((q.issued_unix_seconds, q.expires_unix_seconds), (0, 0))
        node = ET.fromstring(XmlSerializer().render(model)).find("ONE_DRS_AUTOMATION_QUALIFICATION")
        self.assertEqual([x.tag for x in node][-5:], list(FIELDS))

    def test_cross_version_shape_and_unsupported_state_are_refused(self):
        for case in ("v1_suffix", "v2_no_suffix", "v2_lab", "version3"):
            with self.subTest(case=case):
                root = document()
                node = root.find("ONE_DRS_AUTOMATION_QUALIFICATION")
                if case == "v1_suffix": node.find("VERSION").text = "1"
                elif case == "v2_no_suffix":
                    for key in FIELDS: node.remove(node.find(key))
                elif case == "v2_lab": node.find("STATE").text = "LAB_QUALIFICATION"
                else: node.find("VERSION").text = "3"
                with self.assertRaises(Exception): parse(root)

    def test_v2_active_and_disabled_values_cannot_exchange_authority(self):
        changes = [("CONFIG_SHA256", ""), ("POLICY_SHA256", "F" * 64),
                   ("ISSUED_UNIX_SECONDS", "0"), ("ISSUED_UNIX_SECONDS", "1800043200"),
                   ("EXPIRES_UNIX_SECONDS", "1800000000"), ("EXPIRES_UNIX_SECONDS", "253402300800")]
        for key, value in changes:
            with self.subTest(key=key, value=value):
                root = document(); root.find("ONE_DRS_AUTOMATION_QUALIFICATION/" + key).text = value
                with self.assertRaises(Exception): parse(root)
        root = document("DISABLED")
        root.find("ONE_DRS_AUTOMATION_QUALIFICATION/CONFIG_SHA256").text = "e" * 64
        with self.assertRaises(Exception): parse(root)

    def test_xsd_accepts_legacy_and_both_native_v2_statuses(self):
        roots = [ET.fromstring(legacy.AutomationQualificationModelTests.document()), document(), document("DISABLED")]
        for index, root in enumerate(roots):
            with self.subTest(index=index):
                code, error = self.validate_schema(root)
                self.assertEqual(code, 0, error)

    def test_xsd_refuses_partial_duplicate_reordered_or_malformed_suffix(self):
        for case in ("missing", "duplicate", "reordered", "uppercase", "overflow", "negative"):
            with self.subTest(case=case):
                root = document(); node = root.find("ONE_DRS_AUTOMATION_QUALIFICATION")
                if case == "missing": node.remove(node.find("CONFIG_SHA256"))
                elif case == "duplicate": ET.SubElement(node, "CONFIG_SHA256").text = "e" * 64
                elif case == "reordered":
                    last = node[-1]; node.remove(last); node.insert(8, last)
                elif case == "uppercase": node.find("CONFIG_SHA256").text = "E" * 64
                elif case == "overflow": node.find("EXPIRES_UNIX_SECONDS").text = "253402300800"
                else: node.find("ISSUED_UNIX_SECONDS").text = "-1"
                code, unused = self.validate_schema(root)
                self.assertNotEqual(code, 0)

    def test_real_optimizer_parser_keeps_public_v2_observation(self):
        from lib.optimizer_parser import OptimizerParser
        from test_solver_parser_integration import native_wire, RetainedConfigDouble
        from test_native_solver_binding import fixture_config
        root = ET.fromstring(native_wire())
        q = document().find("ONE_DRS_AUTOMATION_QUALIFICATION")
        root.find("CLUSTER_POOL/CLUSTER").append(q)
        actor = OptimizerParser(ET.tostring(root), "OPTIMIZE", decision_evidence=RetainedConfigDouble(fixture_config()))
        observed = actor.scheduler_driver_action.cluster_pool.cluster[0].one_drs_automation_qualification
        self.assertEqual(observed.runtime_manifest_sha256, "d" * 64)
        self.assertIsNone(actor.automation_context)


if __name__ == "__main__":
    unittest.main()
