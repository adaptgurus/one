"""Actual compiled v2 code capability with explicitly synthetic public status.

This projection never creates or verifies an automation authority record.
The predecessor VERSION1/UNAVAILABLE producer fixture remains unchanged.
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
import test_automation_v2_model as qualification


ROOT = Path(__file__).resolve().parents[1]
FIXTURE = Path(__file__).with_name("fixtures") / "native_cluster_capabilities_v2.xml"


def static_capabilities_v2():
    """Fresh elements from the exact compiled native v2 capability producer."""
    return list(ET.fromstring(FIXTURE.read_bytes()))


def document_with_capabilities_v2(state="QUALIFIED"):
    root = qualification.document(state)
    at = list(root).index(root.find("ONE_DRS_AUTOMATION_QUALIFICATION"))
    for offset, node in enumerate(static_capabilities_v2()):
        root.insert(at + offset, node)
    return root


class NativeQualityCapabilityV2ModelTests(unittest.TestCase):
    def test_actual_compiled_v2_declaration_through_native_parser_and_roundtrip(self):
        from lib.optimizer_parser import OptimizerParser
        from test_solver_parser_integration import native_wire, RetainedConfigDouble
        from test_native_solver_binding import fixture_config
        for state in ("QUALIFIED", "DISABLED"):
            with self.subTest(state=state):
                root = ET.fromstring(native_wire())
                cluster = root.find("CLUSTER_POOL/CLUSTER")
                for node in static_capabilities_v2():
                    cluster.append(node)
                cluster.append(qualification.document(state).find("ONE_DRS_AUTOMATION_QUALIFICATION"))
                parser = OptimizerParser(ET.tostring(root), "OPTIMIZE",
                    decision_evidence=RetainedConfigDouble(fixture_config()))
                observed = parser.scheduler_driver_action.cluster_pool.cluster[0]
                self.assertEqual(dataclasses.asdict(observed.one_drs_optimization_quality_capabilities), {
                    "version": 2, "benefit_gate": "NATIVE_PRIMARY_OBJECTIVE",
                    "balance_units": "ABSOLUTE_WEIGHTED_PEAK_LOAD", "pack_units": "USED_HOST_REDUCTION",
                    "repair": "MINIMUM_MIGRATIONS_AFTER_MINIMUM_COOLDOWN_VIOLATIONS",
                    "production_qualification": "NATIVE_RUNTIME_CONFIG_POLICY_V2"})
                self.assertEqual(observed.one_drs_checked_capabilities.version, 4)
                self.assertEqual(observed.one_drs_fenced_recovery_capabilities.version, 1)
                self.assertEqual(observed.one_drs_compliance_capabilities.version, 1)
                self.assertEqual(observed.one_drs_automation_qualification.state, state)
                self.assertIsNone(parser.automation_context)
                before = XmlParser().from_bytes(ET.tostring(document_with_capabilities_v2(state)), Cluster)
                after = XmlParser().from_string(XmlSerializer().render(before), Cluster)
                self.assertEqual(dataclasses.asdict(before), dataclasses.asdict(after))

    def test_actual_compiled_v2_declaration_preserves_public_schema(self):
        for state in ("QUALIFIED", "DISABLED"):
            with self.subTest(state=state):
                root = document_with_capabilities_v2(state)
                for node in root.iter():
                    node.tag = "{http://opennebula.org/XMLSchema}" + node.tag
                with tempfile.TemporaryDirectory(prefix="native-capability-v2-") as directory:
                    path = Path(directory) / "cluster.xml"
                    path.write_bytes(ET.tostring(root))
                    schema = ROOT.parents[3] / "share/doc/xsd/cluster.xsd"
                    result = subprocess.run(["/usr/bin/xmllint", "--nonet", "--noout", "--schema",
                        str(schema), str(path)], capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())


if __name__ == "__main__":
    unittest.main()
