"""Parse actual source-emitted static capability bytes with synthetic status.

The fixture XML comes from the compiled current native capability producer.
Only the added qualification, IDs and workload are synthetic. The emitted
production capability is explicitly UNAVAILABLE and grants no authority.
"""
import dataclasses
from pathlib import Path
import tempfile
import subprocess
import unittest
import xml.etree.ElementTree as ET

from lib.models.cluster import Cluster
from xsdata.formats.dataclass.parsers import XmlParser
from xsdata.formats.dataclass.serializers import XmlSerializer
import test_automation_v2_model as qualification


ROOT = Path(__file__).resolve().parents[1]
FIXTURE = Path(__file__).with_name("fixtures") / "native_cluster_capabilities.xml"


def static_capabilities():
    """Fresh elements from exact compiled native static capability output."""
    return list(ET.fromstring(FIXTURE.read_bytes()))


def document_with_capabilities(state="QUALIFIED"):
    """Complete current static cluster capability shape, synthetic v2 status."""
    root = qualification.document(state)
    at = list(root).index(root.find("ONE_DRS_AUTOMATION_QUALIFICATION"))
    for offset, node in enumerate(static_capabilities()):
        root.insert(at + offset, node)
    return root


class NativeQualityCapabilityModelTests(unittest.TestCase):
    def test_actual_native_static_capabilities_parse_and_roundtrip(self):
        before = XmlParser().from_bytes(ET.tostring(document_with_capabilities()), Cluster)
        q = before.one_drs_optimization_quality_capabilities
        self.assertEqual(dataclasses.asdict(q), {
            "version": 1, "benefit_gate": "NATIVE_PRIMARY_OBJECTIVE",
            "balance_units": "ABSOLUTE_WEIGHTED_PEAK_LOAD", "pack_units": "USED_HOST_REDUCTION",
            "repair": "MINIMUM_MIGRATIONS_AFTER_MINIMUM_COOLDOWN_VIOLATIONS",
            "production_qualification": "UNAVAILABLE"})
        self.assertEqual(before.one_drs_checked_capabilities.version, 4)
        self.assertEqual(before.one_drs_fenced_recovery_capabilities.version, 1)
        self.assertEqual(before.one_drs_compliance_capabilities.version, 1)
        self.assertEqual(before.one_drs_automation_qualification.version, 2)
        after = XmlParser().from_string(XmlSerializer().render(before), Cluster)
        self.assertEqual(dataclasses.asdict(before), dataclasses.asdict(after))

    def test_actual_optimizer_parser_consumes_all_current_native_capability_children(self):
        from lib.optimizer_parser import OptimizerParser
        from test_solver_parser_integration import native_wire, RetainedConfigDouble
        from test_native_solver_binding import fixture_config
        root = ET.fromstring(native_wire())
        cluster = root.find("CLUSTER_POOL/CLUSTER")
        for node in static_capabilities(): cluster.append(node)
        cluster.append(qualification.document().find("ONE_DRS_AUTOMATION_QUALIFICATION"))
        actor = OptimizerParser(ET.tostring(root), "OPTIMIZE", decision_evidence=RetainedConfigDouble(fixture_config()))
        observed = actor.scheduler_driver_action.cluster_pool.cluster[0]
        self.assertEqual(observed.one_drs_optimization_quality_capabilities.production_qualification, "UNAVAILABLE")
        self.assertEqual(observed.one_drs_automation_qualification.runtime_manifest_sha256, "d" * 64)
        self.assertIsNone(actor.automation_context)

    def test_full_static_shape_schema_and_unknown_quality_child(self):
        for state in ("QUALIFIED", "DISABLED"):
            with self.subTest(state=state):
                root = document_with_capabilities(state)
                for node in root.iter(): node.tag = "{http://opennebula.org/XMLSchema}" + node.tag
                with tempfile.TemporaryDirectory(prefix="native-full-cluster-") as directory:
                    path = Path(directory) / "cluster.xml"; path.write_bytes(ET.tostring(root))
                    schema = ROOT.parents[3] / "share/doc/xsd/cluster.xsd"
                    result = subprocess.run(["/usr/bin/xmllint", "--nonet", "--noout", "--schema",
                                             str(schema), str(path)], capture_output=True, timeout=10)
                    self.assertEqual(result.returncode, 0, result.stderr.decode())
        root = document_with_capabilities()
        ET.SubElement(root.find("ONE_DRS_OPTIMIZATION_QUALITY_CAPABILITIES"), "UNRECOGNIZED").text = "YES"
        with self.assertRaises(Exception): XmlParser().from_bytes(ET.tostring(root), Cluster)


if __name__ == "__main__":
    unittest.main()
