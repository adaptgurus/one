"""Compliance discovery is independent from the checked migration profile."""
import unittest
from xsdata.formats.dataclass.parsers import XmlParser
from lib.models.cluster import Cluster


class NativeComplianceModelTests(unittest.TestCase):
    def parse(self, capability=""):
        return XmlParser().from_string("<CLUSTER><ID>7</ID><NAME>test</NAME><HOSTS/><DATASTORES/><VNETS/><TEMPLATE/>"
            "<ONE_DRS_CHECKED_CAPABILITIES><VERSION>4</VERSION></ONE_DRS_CHECKED_CAPABILITIES>" + capability + "</CLUSTER>", Cluster)

    def test_checked_v4_does_not_invent_compliance_support(self):
        result = self.parse()
        self.assertEqual(result.one_drs_checked_capabilities.version, 4)
        self.assertIsNone(result.one_drs_compliance_capabilities)

    def test_native_compliance_scope_is_preserved(self):
        result = self.parse("<ONE_DRS_COMPLIANCE_CAPABILITIES><VERSION>1</VERSION>"
            "<SCOPE>NATIVE_VMGROUP_CURRENT_PLACEMENT</SCOPE>"
            "<HEALING>NATIVE_CHECKED_GENERATE_REVIEW_APPLY</HEALING></ONE_DRS_COMPLIANCE_CAPABILITIES>")
        self.assertEqual(result.one_drs_compliance_capabilities.version, 1)
        self.assertEqual(result.one_drs_compliance_capabilities.scope, "NATIVE_VMGROUP_CURRENT_PLACEMENT")
        self.assertEqual(result.one_drs_compliance_capabilities.healing, "NATIVE_CHECKED_GENERATE_REVIEW_APPLY")
        self.assertEqual(result.one_drs_checked_capabilities.version, 4)
