"""Actual optimizer projection retains domain rules for fixed native peers."""
import unittest
from contextlib import ExitStack
from types import SimpleNamespace as N
from unittest.mock import patch

from lib.optimizer_parser import OptimizerParser
from lib.mapper.model import VMRequirements, VMState, VMGroup
from test_native_vmgroup_constraints import fixture, role
from test_cascade_admission import host

class FixedDomainPeers(unittest.TestCase):
    def project(self, spread, peer_domain_available=True, require_labels=False,
                labeled_peer=True):
        parser=fixture([role("replica",{1,2},"ANTI_AFFINED")],required={1},placements={2:2})
        parser.mode="PLACE"
        parser.config={"MODE":{"POLICY":"PACK"},
                       "RESILIENCE":OptimizerParser.DEFAULT_CONFIG["RESILIENCE"].copy(),
                       "SOLVER":None}
        parser.config["RESILIENCE"].update(
            FAILURE_DOMAIN_SPREAD=spread, REQUIRE_FAILURE_DOMAIN_LABELS=require_labels)
        parser._used_local_dstores={}
        parser._used_shared_dstores={}
        original={1:VMRequirements(id=1,state=VMState.RUNNING,cpu_ratio=1,memory=2,host_ids={1,2,3})}
        hosts=[host(1,64,"rack-a"),host(2,64,"rack-a"),host(3,64,"rack-b"),host(4,64,"rack-c")]
        from dataclasses import replace
        if not labeled_peer:
            hosts[1]=replace(hosts[1],failure_domain_labeled=False,failure_domain="host:2")
        if not peer_domain_available:
            hosts.pop(1)
        with ExitStack() as stack:
            for method,result in {
                "_parse_vm_requirements":original.copy(),"_parse_cluster":{},
                "_build_current_placement":[],"_parse_host_capacities":hosts,
                "_parse_shared_dstore_capacities":[],"_parse_image_dstore_capacities":[],
                "_parse_vnet_capacities":[],
            }.items():
                stack.enter_context(patch.object(OptimizerParser,method,return_value=result))
            stack.enter_context(patch.object(OptimizerParser,"log_general"))
            admission=stack.enter_context(patch("lib.optimizer_parser.validate_resilience",
                return_value=N(healthy_hosts=4,host_failure_tolerance=0,failure_domain_tolerance=0)))
            optimizer=stack.enter_context(patch("lib.optimizer_parser.ILPOptimizer"))
            parser.build_optimizer()
        self.assertEqual(original[1].host_ids,{1,2,3})
        return (optimizer.call_args.kwargs["vm_requirements"][0].host_ids,
                admission.call_args.args[1][0].host_ids)

    def test_fixed_peer_domain_excludes_same_rack_not_future_recovery(self):
        # Native source and static requirements remain unchanged. The
        # unrequested fixed peer stays on rack-a; host 1 must not be offered.
        self.assertEqual(self.project(True),({3},{1,2,3}))

    def test_disabled_spread_preserves_original_host_only_affinity(self):
        self.assertEqual(self.project(False),({1,3},{1,2,3}))

    def test_missing_fixed_peer_domain_fails_closed_only_when_spread_requested(self):
        self.assertEqual(self.project(False,False),({1,3},{1,2,3}))
        with self.assertRaisesRegex(ValueError,"fixed peer failure domain unavailable"):
            self.project(True,False)

    def test_required_label_cannot_be_replaced_by_host_fallback(self):
        with self.assertRaisesRegex(ValueError,"fixed peer failure domain label required"):
            self.project(True,require_labels=True,labeled_peer=False)
        self.assertEqual(self.project(True,require_labels=False,labeled_peer=False),({1,3},{1,2,3}))

    def test_explicit_labels_for_dynamic_group_even_without_fixed_peer(self):
        from dataclasses import replace
        h=[host(1,64,"rack-a"),replace(host(2,64,"host:2"),failure_domain_labeled=False)]
        req={1:VMRequirements(id=1,state=VMState.RUNNING,cpu_ratio=1,memory=2,host_ids={1,2})}
        OptimizerParser._apply_fixed_domain_peers(req,h,{},True,[VMGroup(7,False,{1})])
        self.assertEqual(req[1].host_ids,{1})
