"""Native resource parser regression and actual CBC boundary fixtures."""
import unittest
from types import SimpleNamespace as N
from lib.optimizer_parser import OptimizerParser
from lib.mapper.model import Capacity
from test_optimizer_resource_boundaries import requirement, solve
from lib.models.vnet import Vnet
from xsdata.formats.dataclass.parsers import XmlParser

def actor():
    return object.__new__(OptimizerParser)

def local_host(used=100,free=900,entries=(),cluster=7):
    return N(cluster_id=cluster,host_share=N(datastores=N(
        ds=list(entries),used_disk=used,free_disk=free)))

def ds_entry(id=100,total=1000,used=100):
    return N(id=id,total_mb=total,used_mb=used)

def network(id=8,used=9,ranges=((0,5,4),(1,10,5))):
    if ranges is None:
        pool=None
    else:
        pool=N(ar=[N(ar_id=str(a),size=b,used_leases=str(c) if c is not None else None)
                   for a,b,c in ranges])
    return N(id=id,used_leases=used,ar_pool=pool,clusters=N(id=[7]))

class ResourceInventory(unittest.TestCase):
    def local(self,host,attrs=None):
        p=actor()
        p._system_local_dstore_attrs={100:{"CLUSTERS":[7]}} if attrs is None else attrs
        return p._parse_local_dstore_capacities(host)

    def networks(self,*rows):
        p=actor();p.scheduler_driver_action=N(vnet_pool=N(vnet=list(rows)))
        return p._parse_vnet_capacities()

    def test_unknown_generic_usage_is_not_zero_capacity_evidence(self):
        self.assertEqual(self.local(local_host(None,900)),{})
        self.assertEqual(self.local(local_host(100,None)),{})
        self.assertEqual(self.local(local_host(-1,900)),{})
        self.assertEqual(self.local(local_host(100,900)),{100:Capacity(1000,100)})

    def test_exact_entry_missing_counter_never_borrows_generic(self):
        for entry in (ds_entry(used=None),ds_entry(total=None),ds_entry(used=-1)):
            with self.subTest(entry=entry):
                self.assertEqual(self.local(local_host(entries=[entry])),{})
        self.assertEqual(self.local(local_host(entries=[ds_entry()])),{100:Capacity(1000,100)})
        with self.assertRaisesRegex(ValueError,"Duplicate native local datastore"):
            self.local(local_host(entries=[ds_entry(),ds_entry()]))

    def test_limit_requires_actual_used_and_cluster_membership(self):
        attrs={100:{"CLUSTERS":[7],"LIMIT_MB":500}}
        self.assertEqual(self.local(local_host(None,900),attrs),{})
        self.assertEqual(self.local(local_host(100,None),attrs),{100:Capacity(500,100)})
        self.assertEqual(self.local(local_host(entries=[ds_entry()],cluster=8),attrs),{})

    def test_shared_and_image_missing_counters_do_not_supply_space(self):
        p=actor()
        caps=p._parse_dstore_capacities({
            1:{"CLUSTERS":[7],"TOTAL_MB":1000,"USED_MB":100},
            2:{"CLUSTERS":[7],"TOTAL_MB":1000,"USED_MB":None},
            3:{"CLUSTERS":[7],"TOTAL_MB":None,"USED_MB":100},
            4:{"CLUSTERS":[7],"LIMIT_MB":500,"USED_MB":100},
            5:{"CLUSTERS":[7],"TOTAL_MB":1000,"USED_MB":-1},
        })
        self.assertEqual({c.id:c.size for c in caps},{1:Capacity(1000,100),4:Capacity(500,100)})

    def test_vnet_all_address_ranges_and_cbc_pending_capacity(self):
        caps=self.networks(network())
        self.assertEqual(caps[0].n_free_ip_addresses,6)
        reqs=[requirement(i,nic_matches={0:[8]}) for i in range(1,9)]
        actual=solve(reqs,networks=caps).placements()[0]
        self.assertEqual(sum(a is not None for a in actual.values()),6)

    def test_vnet_actual_xml_typed_fields(self):
        raw='<VNET><ID>8</ID><CLUSTERS><ID>7</ID></CLUSTERS><USED_LEASES>9</USED_LEASES><AR_POOL><AR><AR_ID>0</AR_ID><SIZE>5</SIZE><USED_LEASES>4</USED_LEASES></AR><AR><AR_ID>1</AR_ID><SIZE>10</SIZE><USED_LEASES>5</USED_LEASES></AR></AR_POOL></VNET>'
        net=XmlParser().from_string(raw,Vnet)
        self.assertEqual(self.networks(net)[0].n_free_ip_addresses,6)

    def test_empty_or_contradictory_vnet_never_grants_capacity(self):
        self.assertEqual(self.networks(network(used=0,ranges=[]))[0].n_free_ip_addresses,0)
        for net in (network(used=1,ranges=[]),network(used=1,ranges=None),
                    network(used=None),network(used=8),
                    network(used=9,ranges=((0,5,6),(1,10,3))),
                    network(used=9,ranges=((0,None,4),(1,10,5))),
                    network(used=9,ranges=((0,5,None),(1,10,5)))):
            with self.subTest(net=net):
                self.assertEqual(self.networks(net),[])

    def test_actual_native_datastore_snapshot_rejects_duplicate_id_or_policy(self):
        from copy import deepcopy
        import xml.etree.ElementTree as ET
        from test_solver_parser_integration import native_wire, RetainedConfigDouble
        from test_native_solver_binding import fixture_config
        for mode in ("exact","duplicate-id","duplicate-shared","duplicate-limit","duplicate-migrate"):
            with self.subTest(mode=mode):
                root=ET.fromstring(native_wire())
                pool=root.find("DATASTORE_POOL")
                ds=pool.find("DATASTORE")
                template=ds.find("TEMPLATE")
                if mode=="duplicate-id":
                    pool.append(deepcopy(ds))
                elif mode=="duplicate-shared":
                    ET.SubElement(template,"SHARED").text="NO"
                elif mode=="duplicate-limit":
                    ET.SubElement(template,"LIMIT_MB").text="1000"
                    ET.SubElement(template,"LIMIT_MB").text="2000"
                elif mode=="duplicate-migrate":
                    ET.SubElement(template,"DS_MIGRATE").text="YES"
                    ET.SubElement(template,"DS_MIGRATE").text="NO"
                if mode=="exact":
                    parser=OptimizerParser(ET.tostring(root),"OPTIMIZE",
                                decision_evidence=RetainedConfigDouble(fixture_config()))
                    self.assertEqual(parser._parse_shared_dstore_capacities()[0].size,Capacity(1000,0))
                else:
                    with self.assertRaisesRegex(ValueError,"native datastore"):
                        OptimizerParser(ET.tostring(root),"OPTIMIZE",
                                decision_evidence=RetainedConfigDouble(fixture_config()))

    def test_duplicate_network_or_range_identity_refused(self):
        with self.assertRaisesRegex(ValueError,"duplicate native virtual network"):
            self.networks(network(),network())
        with self.assertRaisesRegex(ValueError,"duplicate native address range"):
            self.networks(network(ranges=((0,5,4),(0,10,5))))

if __name__=="__main__":unittest.main()
