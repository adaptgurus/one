"""Original native migration exclusion and resilience marker regressions."""
import unittest
import xml.etree.ElementTree as ET
from types import SimpleNamespace as N
from xsdata.formats.dataclass.models.generics import AnyElement
from lib.optimizer_parser import OptimizerParser
from test_benefit_parser import wire, parser, build
from copy import deepcopy

def vm(*fields):
    return N(user_template=N(any_element=list(fields)))

class WorkloadPolicy(unittest.TestCase):
    def test_boolean_aliases_and_ambiguous_native_flag(self):
        for text,want in [("YES",True),(" true ",True),("1",True),("unknown",True),
                          ("NO",False),("FALSE",False),("0",False),("",False)]:
            with self.subTest(text=text):
                self.assertEqual(OptimizerParser._vm_migration_blocked(vm(AnyElement(qname="ONEDRS_BLOCKED",text=text))),want)
        self.assertFalse(OptimizerParser._vm_migration_blocked(vm()))
        for fields in [(AnyElement(qname="ONEDRS_BLOCKED",text="NO"),AnyElement(qname="ONEDRS_BLOCKED",text="YES")),
                       (AnyElement(qname="ONEDRS_BLOCKED",text="NO",attributes={"source":"foreign"}),),
                       (AnyElement(qname="ONEDRS_BLOCKED",children=[AnyElement(qname="VALUE",text="NO")]),)]:
            self.assertTrue(OptimizerParser._vm_migration_blocked(vm(*fields)))

    def test_resilience_exemption_must_be_one_original_scalar(self):
        key="LAYERSENTRY_DRS_RESILIENCE_EXEMPT"
        self.assertTrue(OptimizerParser._vm_resilience_exempt(vm(AnyElement(qname=key,text=" yes "))))
        self.assertFalse(OptimizerParser._vm_resilience_exempt(vm(AnyElement(qname="ONEDRS_BLOCKED",text="YES"))))
        for fields in [(AnyElement(qname=key,text="YES"),AnyElement(qname=key,text="NO")),
                       (AnyElement(qname=key,text="YES",attributes={"source":"foreign"}),),
                       (AnyElement(qname=key,text="YES",children=[AnyElement(qname="VALUE",text="YES")]),)]:
            with self.assertRaisesRegex(ValueError,"Ambiguous native VM policy"):
                OptimizerParser._vm_resilience_exempt(vm(*fields))

    def test_actual_native_optimizer_pins_host_and_datastore_for_blocked_vm(self):
        root=ET.fromstring(wire())
        ET.SubElement(root.find("VM_POOL/VM/USER_TEMPLATE"),"ONEDRS_BLOCKED").text="TRUE"
        pool=root.find("DATASTORE_POOL")
        ds=pool.find("DATASTORE")
        ET.SubElement(ds.find("TEMPLATE"),"DS_MIGRATE").text="YES"
        another=deepcopy(ds);another.find("ID").text="101";pool.append(another)
        for req in root.findall("REQUIREMENTS/VM"):
            ET.SubElement(req.find("DATASTORES"),"ID").text="101"
        actor=parser(ET.tostring(root))
        reqs=actor._parse_vm_requirements()
        self.assertEqual(reqs[1].host_ids,{1})
        optimizer,_=build(actor)
        optimizer.map()
        placement=optimizer.placements()[0][1]
        self.assertIsNotNone(placement)
        self.assertEqual((placement.host_id,placement.dstore_id),(1,100))
