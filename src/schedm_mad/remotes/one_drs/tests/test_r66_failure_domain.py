"""Exact native failure domain parsing and real CBC placement regression."""
import unittest
from types import SimpleNamespace as NS
from xsdata.formats.dataclass.models.generics import AnyElement
from pulp import PULP_CBC_CMD
from lib.optimizer_parser import OptimizerParser
from lib.mapper.ilp_optimizer import ILPOptimizer
from lib.mapper.model import Allocation, VMGroup
from test_native_memory_units import native_host, parse
from test_resilience import host, vm

def field(name, text="", **kw):
    return AnyElement(qname=name,text=text,**kw)

class NativeFailureDomain(unittest.TestCase):
    def test_actual_host_capacity_parser_preserves_precedence_and_fallback(self):
        cases = [
            ([], "host:41", False),
            ([field("ZONE","zone-a"),field("RACK","rack-b")], "zone-a", True),
            ([field("FAILURE_DOMAIN"," rack-a "),field("ZONE","zone-b")], "rack-a", True),
            ([field("LAYERSENTRY_FAILURE_DOMAIN",""),field("RACK","rack-b")], "rack-b", True),
            ([field("RACK","rack-á")], "rack-á", True),
        ]
        for fields, domain, explicit in cases:
            with self.subTest(domain=domain):
                h=native_host(41,1048576,0,0,0)
                h.template.children=fields
                actual=parse([h])[0]
                self.assertEqual((actual.failure_domain,actual.failure_domain_labeled),(domain,explicit))

    def test_ambiguous_lower_precedence_and_nonscalar_fields_fail(self):
        cases=[
            [field("RACK","rack-a"),field("RACK","rack-a")],
            [field("RACK","rack-a"),field("RACK","rack-b")],
            [field("ZONE","zone-a"),field("RACK","rack-a"),field("RACK","rack-b")],
            [field("RACK","rack-a",attributes={"authority":"foreign"})],
            [field("RACK","",children=[field("VALUE","rack-a")])],
            [field("rack","rack-a")],
            [field("{urn:foreign}RACK","rack-a")],
            [field("RACK","a"*257)],
            [field("RACK","é"*129)],
            [field("RACK","rack\x7fa")],
            [field("RACK","rack\ta")],
        ]
        for fields in cases:
            with self.subTest(fields=fields):
                h=native_host(41,1048576,0,0,0)
                h.template.children=fields
                with self.assertRaisesRegex(ValueError,"native failure-domain label"):
                    parse([h])

    def test_real_cbc_distinct_labels_with_colliding_display_names(self):
        hosts=[host(1,16,64,"rack-a"),host(2,16,64,"rack-a"),
               host(3,16,64,"rack_a"),host(4,16,64,"rack_a")]
        optimizer=ILPOptimizer(
            current_placement=[Allocation(1,1),Allocation(2,2)],
            vm_requirements=[vm(1,2,4),vm(2,2,4)],
            vm_groups=[VMGroup(id=7,affined=False,vm_ids={1,2})],
            host_capacities=hosts,dstore_capacities=[],image_dstore_capacities=[],
            vnet_capacities=[],criteria="pack",allowed_migrations=2,
            allowed_host_migrations=2,allowed_storage_migrations=0,
            failure_domain_spread=True,solver=PULP_CBC_CMD(msg=False))
        optimizer.map()
        placements=optimizer.placements()[0]
        self.assertIsNotNone(placements[1])
        self.assertIsNotNone(placements[2])
        domains={h.id:h.failure_domain for h in hosts}
        self.assertNotEqual(domains[placements[1].host_id],domains[placements[2].host_id])
        names=[name for name in optimizer._model.constraints if "failure_domain_" in name]
        self.assertEqual(len(names),2)
        self.assertNotEqual(names[0],names[1])

if __name__=="__main__":unittest.main()
