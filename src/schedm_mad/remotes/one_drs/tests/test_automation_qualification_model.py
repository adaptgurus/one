"""The scheduler must retain native automation facts without treating them as capacity proof."""
import dataclasses
import pathlib
import sys
import unittest
import xml.etree.ElementTree as ET

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
from lib.models.cluster import Cluster
from xsdata.formats.dataclass.parsers import XmlParser
from xsdata.formats.dataclass.parsers.config import ParserConfig
from xsdata.formats.dataclass.serializers import XmlSerializer


class AutomationQualificationModelTests(unittest.TestCase):
    @staticmethod
    def document(state="LAB_QUALIFICATION"):
        sha = "a" * 64
        active = state != "DISABLED"
        record = ("<ONE_DRS_AUTOMATION_QUALIFICATION><VERSION>1</VERSION>"
                  f"<STATE>{state}</STATE><BINARY_SHA256>{sha}</BINARY_SHA256>"
                  f"<QUALIFICATION_SHA256>{sha if active else ''}</QUALIFICATION_SHA256>"
                  f"<EVIDENCE_SHA256>{sha if active else ''}</EVIDENCE_SHA256>"
                  f"<MODES>{'partial,full' if active else ''}</MODES>"
                  "<REASON>Native software qualification</REASON>"
                  "<PHYSICAL_QUALIFICATION>NOT_MEASURED</PHYSICAL_QUALIFICATION>"
                  "</ONE_DRS_AUTOMATION_QUALIFICATION>")
        return ("<CLUSTER><ID>100</ID><NAME>isolated-test</NAME><HOSTS/>"
                "<DATASTORES/><VNETS/><TEMPLATE/>" + record + "</CLUSTER>")

    def test_lab_record_retained_with_physical_status_separate(self):
        model = XmlParser().from_string(self.document(), Cluster)
        q = model.one_drs_automation_qualification
        self.assertEqual((q.version, q.state, q.modes), (1, "LAB_QUALIFICATION", "partial,full"))
        self.assertEqual(q.physical_qualification, "NOT_MEASURED")
        self.assertEqual(q.qualification_sha256, "a" * 64)

    def test_disabled_record_does_not_acquire_fields(self):
        q = XmlParser().from_string(self.document("DISABLED"), Cluster).one_drs_automation_qualification
        self.assertEqual(q.state, "DISABLED")
        self.assertFalse(q.modes)
        self.assertFalse(q.qualification_sha256)
        self.assertEqual(q.physical_qualification, "NOT_MEASURED")

    def test_qualified_roundtrip_preserves_all_native_facts(self):
        parser = XmlParser()
        before = parser.from_string(self.document("QUALIFIED"), Cluster)
        after = parser.from_string(XmlSerializer().render(before), Cluster)
        self.assertEqual(dataclasses.asdict(before), dataclasses.asdict(after))

    def test_unknown_record_field_is_rejected(self):
        parser = XmlParser(config=ParserConfig(fail_on_unknown_properties=True))
        xml = self.document().replace("<MODES>", "<UNRECOGNIZED>YES</UNRECOGNIZED><MODES>")
        with self.assertRaises(Exception):
            parser.from_string(xml, Cluster)

    def test_schema_and_model_record_fields_agree(self):
        repo = ROOT.parents[3]
        schema = ET.parse(repo / "share/doc/xsd/cluster.xsd")
        ns = {"xs": "http://www.w3.org/2001/XMLSchema"}
        node = schema.find(".//xs:element[@name='ONE_DRS_AUTOMATION_QUALIFICATION']", ns)
        names = [n.attrib["name"] for n in node.findall("xs:complexType/xs:sequence/xs:element", ns)]
        self.assertEqual(names, [f.metadata["name"] for f in dataclasses.fields(Cluster.OneDrsAutomationQualification)])


if __name__ == "__main__":
    unittest.main()
