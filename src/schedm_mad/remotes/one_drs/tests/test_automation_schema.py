"""Validate the documented native types with actual libxml2/xmllint."""
from pathlib import Path
import subprocess
import tempfile
import unittest
import xml.etree.ElementTree as ET

from lib.models.admission import AdmissionInput, AdmissionProof
from lib.models.plan import Plan
from lib.optimizer_serializer import OptimizerSerializer
from test_native_automation_context import context_element, context_fixture

NS = "http://opennebula.org/XMLSchema"
SCHEMA = Path(__file__).resolve().parents[5] / "share/doc/xsd/one_drs_admission.xsd"


class AutomationSchemaTests(unittest.TestCase):
    def validate(self, node, type_name):
        with tempfile.TemporaryDirectory(prefix="native-schema-") as directory:
            base = Path(directory)
            wrapper = base / "wrapper.xsd"
            wrapper.write_text(
                '<xs:schema xmlns:xs="http://www.w3.org/2001/XMLSchema" '
                'targetNamespace="' + NS + '" xmlns="' + NS + '" elementFormDefault="qualified">'
                '<xs:include schemaLocation="' + str(SCHEMA) + '"/>'
                '<xs:element name="' + node.tag + '" type="' + type_name + '"/>'
                '</xs:schema>')
            for child in node.iter():
                child.tag = "{" + NS + "}" + child.tag
            doc = base / "input.xml"
            doc.write_bytes(ET.tostring(node))
            result = subprocess.run(['/usr/bin/xmllint', '--nonet', '--noout', '--schema',
                                     str(wrapper), str(doc)], capture_output=True, timeout=10)
            return result.returncode, result.stderr.decode()

    def proof(self, qualification=None):
        native = AdmissionInput("1" * 64, "2" * 64, "3" * 64, "4" * 64, "OPTIMIZE", 0)
        proof = AdmissionProof(native, "UNPROTECTED", "5" * 64, 0, qualification)
        xml = OptimizerSerializer(0).render(Plan(id=0, admission_proof=proof))
        return ET.fromstring(xml).find("ADMISSION_PROOF")

    def test_actual_serialized_legacy_and_qualified_proofs_validate(self):
        for qualification in (None, "6" * 64):
            with self.subTest(qualification=qualification):
                code, stderr = self.validate(self.proof(qualification), "OneDRSAdmissionProof")
                self.assertEqual(code, 0, stderr)

    def test_duplicate_malformed_or_reordered_qualification_refuses(self):
        for mode in ("duplicate", "malformed", "reordered"):
            with self.subTest(mode=mode):
                node = self.proof("6" * 64)
                if mode == "duplicate":
                    ET.SubElement(node, "AUTOMATION_QUALIFICATION_SHA256").text = "6" * 64
                elif mode == "malformed":
                    node.find("AUTOMATION_QUALIFICATION_SHA256").text = "Z" * 64
                else:
                    last = node[-1]
                    node.remove(last)
                    node.insert(0, last)
                code, unused = self.validate(node, "OneDRSAdmissionProof")
                self.assertNotEqual(code, 0)

    def test_full_nine_field_context_validates_and_missing_entry_refuses(self):
        node = context_element(context_fixture())
        code, stderr = self.validate(node, "OneDRSAutomationContext")
        self.assertEqual(code, 0, stderr)
        node = context_element(context_fixture())
        node.remove(node.find("PYTHON_LIBRARY"))
        code, unused = self.validate(node, "OneDRSAutomationContext")
        self.assertNotEqual(code, 0)


if __name__ == "__main__":
    unittest.main()
