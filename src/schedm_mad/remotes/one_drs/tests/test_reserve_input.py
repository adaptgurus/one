"""Source-only native reserve correlation/parser tests; no runtime authority."""
from copy import deepcopy
from pathlib import Path
from unittest.mock import patch
import unittest
import xml.etree.ElementTree as ET
from pulp import PULP_CBC_CMD

from lib.reserve_input import reserve_input
from lib.optimizer_parser import OptimizerParser
from lib.models.plan import Plan
from lib.mapper.model import VMState
from lib.resilience import ResiliencePolicy, validate_resilience
from lib.optimizer_serializer import OptimizerSerializer


POLICY = {
    "ENABLED": "YES", "HOST_FAILURE_TOLERANCE": "1", "FAILURE_DOMAIN_TOLERANCE": "0",
    "CPU_RESERVE_PERCENT": "0", "MEMORY_RESERVE_PERCENT": "0", "MIN_HEALTHY_HOSTS": "1",
    "FAILURE_DOMAIN_SPREAD": "NO", "REQUIRE_FAILURE_DOMAIN_LABELS": "NO",
    "COMBINED_FAILURE_MODES": "NO", "MAX_GROUP_MIGRATIONS": "-1", "MAX_FAILURE_SCENARIOS": "1024",
}


def bound_input(mode="OPTIMIZE", resource=7, policy=None, background=(), recovery=False):
    root = ET.Element("SCHEDULER_DRIVER_ACTION")
    clusters = ET.SubElement(root, "CLUSTER_POOL")
    cluster = ET.SubElement(clusters, "CLUSTER")
    ET.SubElement(cluster, "ID").text = "7"
    vector = ET.SubElement(ET.SubElement(cluster, "TEMPLATE"), "ONE_DRS")
    for name, value in (POLICY if policy is None else policy).items():
        ET.SubElement(vector, name).text = value
    vms = ET.SubElement(root, "VM_POOL")
    requirements = ET.SubElement(root, "REQUIREMENTS")
    for vid in background:
        ET.SubElement(ET.SubElement(vms, "VM"), "ID").text = str(vid)
        ET.SubElement(ET.SubElement(requirements, "VM"), "ID").text = str(vid)
    context = ET.SubElement(root, "ONE_DRS_CONTEXT")
    ET.SubElement(context, "RECOVERY_ONLY").text = str(int(recovery))
    residents = ET.SubElement(context, "BACKGROUND_VMS")
    for vid in background: ET.SubElement(residents, "ID").text = str(vid)
    binding = ET.SubElement(root, "ONE_DRS_ADMISSION")
    for name, value in {"NONCE": "1"*64, "EPOCH": "2"*64, "INPUT_SHA256": "3"*64,
                        "INSTANCE": "4"*64, "MODE": mode, "RESOURCE_ID": str(resource)}.items():
        ET.SubElement(binding, name).text = value
    return root


def wire(root):
    return ET.tostring(root)


class ReserveInputTests(unittest.TestCase):
    def test_native_identity_and_policy_are_preserved(self):
        value = reserve_input(wire(bound_input()), "optimize")
        self.assertEqual(value.binding.nonce, "1"*64)
        self.assertEqual(value.binding.epoch, "2"*64)
        self.assertEqual(value.binding.input_sha256, "3"*64)
        self.assertEqual(value.binding.instance, "4"*64)
        self.assertEqual(value.binding.resource_id, 7)
        self.assertEqual(value.policy["HOST_FAILURE_TOLERANCE"], 1)
        self.assertEqual(value.policy["MAX_GROUP_MIGRATIONS"], -1)

    def test_native_boolean_case_preserves_exact_enabled_semantics(self):
        policy = {key: value.lower() if key in {
            "ENABLED", "FAILURE_DOMAIN_SPREAD", "REQUIRE_FAILURE_DOMAIN_LABELS",
            "COMBINED_FAILURE_MODES"} else value for key, value in POLICY.items()}
        value = reserve_input(wire(bound_input(policy=policy)), "optimize")
        self.assertTrue(value.policy["ENABLED"])
        self.assertFalse(value.policy["FAILURE_DOMAIN_SPREAD"])
        self.assertEqual(value.policy["HOST_FAILURE_TOLERANCE"], 1)
        disabled = reserve_input(wire(bound_input(policy={"ENABLED": "no"})), "optimize")
        self.assertEqual(disabled.policy, {"ENABLED": False})

    def test_legacy_input_carries_no_authority(self):
        self.assertIsNone(reserve_input(b"<SCHEDULER_DRIVER_ACTION/>", "optimize"))

    def test_malformed_or_repaired_identity_is_refused(self):
        for key in ["NONCE", "EPOCH", "INPUT_SHA256", "INSTANCE"]:
            for value in ["", "A"*64, "1"*63, "1"*65, "z"*64]:
                root=bound_input();root.find("ONE_DRS_ADMISSION/"+key).text=value
                with self.subTest(key=key,value=value), self.assertRaises(ValueError):
                    reserve_input(wire(root),"optimize")

    def test_resource_and_transport_mode_are_bound(self):
        for mode, resource, call in [("PLACE",7,"place"),("OPTIMIZE",-1,"optimize"),
                                     ("PLACE",-1,"optimize"),("OPTIMIZE",7,"place")]:
            with self.subTest(mode=mode,resource=resource), self.assertRaises(ValueError):
                reserve_input(wire(bound_input(mode,resource)),call)

    def test_duplicate_unknown_or_nested_binding_is_refused(self):
        for mutation in ["duplicate","unknown","nested","attribute","two_bindings"]:
            root=bound_input();binding=root.find("ONE_DRS_ADMISSION")
            if mutation=="duplicate":binding.append(deepcopy(binding.find("NONCE")))
            elif mutation=="unknown":ET.SubElement(binding,"EXTRA").text="x"
            elif mutation=="nested":ET.SubElement(binding.find("NONCE"),"EXTRA").text="x"
            elif mutation=="attribute":binding.set("extra","x")
            else:root.append(deepcopy(binding))
            with self.subTest(mutation=mutation),self.assertRaises(ValueError):
                reserve_input(wire(root),"optimize")

    def test_native_context_is_required_and_cannot_be_inferred(self):
        root=bound_input();root.remove(root.find("ONE_DRS_CONTEXT"))
        with self.assertRaises(ValueError):reserve_input(wire(root),"optimize")

    def test_recovery_only_is_place_only(self):
        with self.assertRaises(ValueError):
            reserve_input(wire(bound_input(recovery=True)),"optimize")
        value=reserve_input(wire(bound_input("PLACE",-1,recovery=True)),"place")
        self.assertTrue(value.recovery_only)

    def test_background_requires_exact_inventory_and_requirements(self):
        root=bound_input("PLACE",-1,background=[2])
        self.assertEqual(reserve_input(wire(root),"place").background_ids,frozenset([2]))
        for section in ["VM_POOL","REQUIREMENTS"]:
            bad=deepcopy(root);bad.remove(bad.find(section))
            with self.assertRaises(ValueError):reserve_input(wire(bad),"place")

    def test_background_duplicate_and_optimize_background_refused(self):
        for root,mode in [(bound_input("PLACE",-1,background=[2,2]),"place"),
                          (bound_input(background=[2]),"optimize")]:
            with self.assertRaises(ValueError):reserve_input(wire(root),mode)

    def test_explicit_native_policy_is_mandatory(self):
        for policy in [{},{**POLICY,"ENABLED":""},{**POLICY,"ENABLED":"TRUE"},{**POLICY,"ENABLED":"garbage"}]:
            with self.subTest(policy=policy),self.assertRaisesRegex(ValueError,"ENABLED"):
                reserve_input(wire(bound_input(policy=policy)),"optimize")

    def test_native_disabled_policy_is_explicit_unprotected(self):
        value=reserve_input(wire(bound_input(policy={"ENABLED":"NO"})),"optimize")
        self.assertEqual(value.policy,{"ENABLED":False})

    def test_every_protected_hard_value_must_be_native(self):
        for key in POLICY:
            if key=="ENABLED":continue
            policy=POLICY.copy();del policy[key]
            with self.subTest(key=key),self.assertRaisesRegex(ValueError,"missing"):
                reserve_input(wire(bound_input(policy=policy)),"optimize")

    def test_percentages_never_clamp_or_weaken(self):
        policy={**POLICY,"CPU_RESERVE_PERCENT":"99.9","MEMORY_RESERVE_PERCENT":"99.999"}
        value=reserve_input(wire(bound_input(policy=policy)),"optimize")
        self.assertEqual(value.policy["CPU_RESERVE_PERCENT"],99.9)
        self.assertEqual(value.policy["MEMORY_RESERVE_PERCENT"],99.999)
        for invalid in ["100","-1","nan","inf","1e1"]:
            with self.subTest(invalid=invalid),self.assertRaises(ValueError):
                reserve_input(wire(bound_input(policy={**POLICY,"CPU_RESERVE_PERCENT":invalid})),"optimize")

    def test_native_bounds_never_silently_normalize(self):
        for key,value in [("MIN_HEALTHY_HOSTS","0"),("MAX_FAILURE_SCENARIOS","0"),
                           ("HOST_FAILURE_TOLERANCE","-1"),("MAX_GROUP_MIGRATIONS","-2"),
                           ("FAILURE_DOMAIN_SPREAD","unknown"),("HOST_FAILURE_TOLERANCE","2147483648")]:
            with self.subTest(key=key,value=value),self.assertRaises(ValueError):
                reserve_input(wire(bound_input(policy={**POLICY,key:value})),"optimize")

    def test_duplicate_policy_and_inconsistent_clusters_refused(self):
        root=bound_input();vector=root.find("CLUSTER_POOL/CLUSTER/TEMPLATE/ONE_DRS")
        vector.append(deepcopy(vector.find("ENABLED")))
        with self.assertRaises(ValueError):reserve_input(wire(root),"optimize")
        root=bound_input();second=deepcopy(root.find("CLUSTER_POOL/CLUSTER"));second.find("ID").text="8"
        second.find("TEMPLATE/ONE_DRS/HOST_FAILURE_TOLERANCE").text="2";root.find("CLUSTER_POOL").append(second)
        with self.assertRaises(ValueError):reserve_input(wire(root),"optimize")

    def test_dtd_never_becomes_native_input(self):
        with self.assertRaises(ValueError):
            reserve_input(b"<!DOCTYPE SCHEDULER_DRIVER_ACTION><SCHEDULER_DRIVER_ACTION/>","optimize")

    def test_native_driver_ticket_fields_survive_typed_history_roundtrip(self):
        from xsdata.formats.dataclass.parsers import XmlParser
        from xsdata.formats.dataclass.serializers import XmlSerializer
        from lib.models.vm import Vm
        fields={"TOKEN":"a"*64,"OWNER":"b"*64,"OPERATION":"MIGRATE",
                "STATE":"3","LCM_STATE":"34","PENDING":"1"}
        ticket="".join("<DRIVER_REQUEST_"+name+">"+value+"</DRIVER_REQUEST_"+name+">" for name,value in fields.items())
        raw="<VM><ID>7</ID><HISTORY_RECORDS><HISTORY><OID>7</OID><SEQ>2</SEQ>"+ticket+"</HISTORY></HISTORY_RECORDS></VM>"
        vm=XmlParser().from_string(raw,Vm)
        history=vm.history_records.history[0]
        self.assertEqual(history.driver_request_token,"a"*64)
        self.assertEqual(history.driver_request_owner,"b"*64)
        self.assertEqual(history.driver_request_operation,"MIGRATE")
        self.assertEqual((history.driver_request_state,history.driver_request_lcm_state,history.driver_request_pending),(3,34,1))
        rendered=ET.fromstring(XmlSerializer().render(vm))
        for name,value in fields.items():
            self.assertEqual(rendered.findtext("HISTORY_RECORDS/HISTORY/DRIVER_REQUEST_"+name),value)

    def test_bound_vendor_classifier_does_not_accept_unemitted_state(self):
        self.assertTrue(OptimizerParser._host_drs_healthy(2,True,qualified=True))
        self.assertFalse(OptimizerParser._host_drs_healthy(1,True,qualified=True))
        self.assertFalse(OptimizerParser._host_drs_healthy(2,False,qualified=True))


class NativeFixtureProofTests(unittest.TestCase):
    """Captured private input, with synthetic source-test correlation only."""
    @classmethod
    def setUpClass(cls):
        repo=Path(__file__).resolve().parents[5]
        cls.fixture=repo/"evidence/onedrs-native-reserve-admission-20261120/before-drift-native-input.xml"

    def fixture_parser(self, enabled=True):
        root=ET.fromstring(self.fixture.read_bytes())
        cluster=root.find("CLUSTER_POOL/CLUSTER");cid=int(cluster.findtext("ID"))
        vector=cluster.find("TEMPLATE/ONE_DRS")
        for child in list(vector):
            if child.tag in POLICY:vector.remove(child)
        for name,value in POLICY.items():
            ET.SubElement(vector,name).text=value if name!="ENABLED" or enabled else "NO"
        binding_root=bound_input("OPTIMIZE",cid)
        root.append(deepcopy(binding_root.find("ONE_DRS_ADMISSION")))
        root.append(deepcopy(binding_root.find("ONE_DRS_CONTEXT")))
        config={
            "MODE":deepcopy(OptimizerParser.DEFAULT_CONFIG["OPTIMIZE"]),
            "SOLVER":PULP_CBC_CMD(msg=False,timeLimit=5),
            "MEMORY_SYSTEM_DS_SCALE":0,"DIFFERENT_VNETS":True,"PREDICTIVE":0,
            "RESILIENCE":{**OptimizerParser.DEFAULT_CONFIG["RESILIENCE"],
                          "ENABLED":True,"HOST_FAILURE_TOLERANCE":17},
        }
        with patch.object(OptimizerParser,"_load_config",return_value=config):
            parser=OptimizerParser(wire(root),"optimize")
        return parser,cid

    def test_native_policy_overrides_unfenced_global_enable_and_tolerance(self):
        parser,_=self.fixture_parser()
        parser.build_optimizer()
        self.assertEqual(parser._reserve_state[2].host_failure_tolerance,1)
        parser,_=self.fixture_parser(False)
        optimizer=parser.build_optimizer()
        self.assertFalse(parser._reserve_state[2].enabled)
        unprotected = parser.reserve_proof(Plan(id=parser.plan_id),optimizer._curr_placement,optimizer._curr_placement)
        self.assertEqual(unprotected.protection, "UNPROTECTED")
        self.assertEqual(unprotected.input, parser._reserve_input.binding)

    def test_complete_native_fixture_noop_receives_exact_outcome_proof(self):
        parser,cid=self.fixture_parser();optimizer=parser.build_optimizer()
        plan=Plan(id=cid)
        proof=parser.reserve_proof(plan,optimizer._curr_placement,optimizer._curr_placement)
        self.assertEqual(proof.protection,"PROTECTED")
        self.assertEqual(proof.steps,0)
        self.assertEqual(proof.input,parser._reserve_input.binding)
        with self.assertRaisesRegex(ValueError,"resource"):
            parser.reserve_proof(Plan(id=cid+1),optimizer._curr_placement,optimizer._curr_placement)


if __name__=="__main__":
    unittest.main()
