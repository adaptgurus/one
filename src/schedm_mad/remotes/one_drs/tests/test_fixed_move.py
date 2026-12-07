"""Fixed native destination uses unchanged reserve admission; no provider calls."""
from copy import deepcopy
from dataclasses import replace
from types import SimpleNamespace
import unittest
import xml.etree.ElementTree as ET

from lib.checked_request import CheckedRequest
from lib.fixed_move import FixedMove, fixed_request, fixed_plan
from lib.mapper.model import Allocation, Capacity, DStoreRequirement, HostCapacity, VMGroup, VMRequirements, VMState
from lib.models.admission import AdmissionInput
from lib.optimizer_parser import OptimizerParser
from lib.reserve_input import NativeReserveInput
from lib.resilience import ResiliencePolicy


def parser():
    hosts = [HostCapacity(i, Capacity(100, 0), Capacity(10, 0), failure_domain=str(i),
                          failure_domain_labeled=True, healthy=True,
                          committed_memory=0, committed_cpu=0) for i in range(5)]
    requirements = [VMRequirements(i, VMState.RUNNING, 20, 2, storage={0: DStoreRequirement(0, i, 1, {}, [0])})
                    for i in (42, 43)]
    current = {42: Allocation(42, 0, 0, "shared", {}), 43: Allocation(43, 2, 0, "shared", {})}
    policy = ResiliencePolicy(enabled=True, host_failure_tolerance=2)
    class ActualReserveParser(OptimizerParser):
        checked_request = CheckedRequest("a" * 64, 100, "b" * 64)
        plan_id = 100
        plan_template_sha256 = "b" * 64
        plan_eligibility = {(42, 1): "c" * 64}
        _reserve_input = NativeReserveInput(AdmissionInput("1"*64, "2"*64, "3"*64, "4"*64, "OPTIMIZE", 100),
                                           frozenset(), False, {})
        _reserve_state = (hosts, requirements, policy, [], set(), set(), False)
        optimizer = SimpleNamespace(_curr_placement=current)
        def __init__(self):
            # This fixed-move fixture has no production optimization context,
            # exactly as the real parser initializes that legacy input scope.
            self._automation_context = None
            self._confidential_requirements = {req.id: req for req in requirements}
            self._confidential_capacity = {}
        def build_optimizer(self):
            return self.optimizer
        # Real unchanged production proof producer; no mock proof/solver.
        reserve_proof = OptimizerParser.reserve_proof
    return ActualReserveParser()


class FixedMoveTests(unittest.TestCase):
    def test_exact_one_action_without_optimizer_search_or_resident_move(self):
        native = parser()
        before = deepcopy(native.optimizer._curr_placement)
        material = deepcopy(native._reserve_state)
        def forbidden_search(*args, **kwargs):
            raise AssertionError("explicit destination must not invoke a second placement search")
        native.optimizer.map = forbidden_search
        output = ET.fromstring(fixed_plan(native, FixedMove("a"*64, 42, 1, False)))
        actions = output.findall("ACTION")
        self.assertEqual(len(actions), 1)
        self.assertEqual((actions[0].findtext("VM_ID"), actions[0].findtext("HOST_ID"), actions[0].findtext("DS_ID")), ("42", "1", "0"))
        self.assertEqual(actions[0].findtext("OPERATION"), "migrate")
        self.assertEqual(output.findtext("ADMISSION_PROOF/PROTECTION"), "PROTECTED")
        self.assertEqual(output.findtext("ADMISSION_PROOF/STEPS"), "1")
        self.assertEqual(native.optimizer._curr_placement, before)
        self.assertEqual(native._reserve_state, material)

    def test_protected_resident_cannot_use_explicit_fixed_move(self):
        native = parser()
        hosts, reqs, policy, groups, background, recovery, degraded = native._reserve_state
        protected = [replace(req, confidential_profile="SEV", native_movement_restricted=True)
                     if req.id == 42 else req for req in reqs]
        native._reserve_state = (hosts, protected, policy, groups, background, recovery, degraded)
        native._confidential_requirements = {req.id: req for req in protected}
        with self.assertRaisesRegex(ValueError, "protected workload"):
            fixed_plan(native, FixedMove("a"*64, 42, 1, False))

    def test_caller_cannot_supply_destination_outside_native_match(self):
        native = parser()
        with self.assertRaisesRegex(ValueError, "authorization and hard requirements"):
            fixed_plan(native, FixedMove("a"*64, 42, 4, False))

    def test_policy_and_request_correlation_are_exact(self):
        native = parser()
        with self.assertRaisesRegex(ValueError, "input correlation"):
            fixed_plan(native, FixedMove("d"*64, 42, 1, False))
        native.plan_template_sha256 = "e"*64
        with self.assertRaisesRegex(ValueError, "cluster policy"):
            fixed_plan(native, FixedMove("a"*64, 42, 1, False))

    def test_full_N_plus_K_surviving_resident_proof_cannot_be_waived(self):
        native = parser()
        hosts, reqs, policy, groups, background, recovery, degraded = native._reserve_state
        # A destination can fit both the requested move and its residents while
        # the required two-failure reserve is still impossible. The fixed path
        # must return the actual production proof refusal, with K unchanged.
        hosts = [replace(h, memory=Capacity(25, 0)) for h in hosts[:3]]
        native._reserve_state = (hosts, reqs, policy, groups, background, recovery, degraded)
        with self.assertRaises(ValueError):
            fixed_plan(native, FixedMove("a"*64, 42, 1, False))
        self.assertEqual(policy.host_failure_tolerance, 2)
        self.assertTrue(policy.enabled)

    def test_group_exception_cannot_bypass_unchanged_protection(self):
        native = parser()
        native.optimizer._curr_placement[43] = replace(native.optimizer._curr_placement[43], host_id=1)
        hosts, reqs, policy, _, background, recovery, degraded = native._reserve_state
        native._reserve_state = (hosts, reqs, policy, [VMGroup(7, False, {42, 43})], background, recovery, degraded)
        with self.assertRaises(ValueError):
            fixed_plan(native, FixedMove("a"*64, 42, 1, False))
        self.assertEqual(native._reserve_state[3], [VMGroup(7, False, {42, 43})])

    def test_disabled_protection_never_invents_protected_claim(self):
        native = parser()
        values = list(native._reserve_state);values[2] = ResiliencePolicy(enabled=False)
        native._reserve_state = tuple(values)
        output = ET.fromstring(fixed_plan(native, FixedMove("a"*64, 42, 1, False)))
        self.assertEqual(output.findtext("ADMISSION_PROOF/PROTECTION"), "UNPROTECTED")
        values[0][1] = replace(values[0][1], committed_memory=90)
        with self.assertRaisesRegex(ValueError, "insufficient native capacity"):
            fixed_plan(native, FixedMove("a"*64, 42, 1, False))

    def test_current_state_resident_cannot_be_moved_even_without_reserve(self):
        for enabled in (True, False):
            with self.subTest(enabled=enabled):
                native = parser()
                values = list(native._reserve_state)
                values[2] = replace(values[2], enabled=enabled)
                native._reserve_state = tuple(values)
                native._reserve_input = replace(native._reserve_input, live_pinned_ids=frozenset({42}))
                before = deepcopy(native.optimizer._curr_placement)
                with self.assertRaisesRegex(ValueError, "enrolled current-state resident"):
                    fixed_plan(native, FixedMove("a"*64, 42, 1, False))
                self.assertEqual(before, native.optimizer._curr_placement)

    def test_recovery_background_or_unhealthy_target_never_replaced(self):
        for field, value in ((4, {42}), (5, {43}), (6, True)):
            with self.subTest(field=field):
                native = parser();values = list(native._reserve_state);values[field] = value
                native._reserve_state = tuple(values)
                with self.assertRaises(ValueError):
                    fixed_plan(native, FixedMove("a"*64, 42, 1, False))
        native = parser();native._reserve_state[0][1] = replace(native._reserve_state[0][1], healthy=False)
        with self.assertRaises(ValueError):
            fixed_plan(native, FixedMove("a"*64, 42, 1, False))

    def test_no_storage_change_missing_source_or_duplicate_move(self):
        for edit in (lambda x: x.optimizer._curr_placement.pop(42),
                     lambda x: x.optimizer._curr_placement.update({42: replace(x.optimizer._curr_placement[42], dstore_type="ssh")}),
                     lambda x: x.optimizer._curr_placement.update({42: replace(x.optimizer._curr_placement[42], host_id=1)})):
            native = parser();edit(native)
            with self.assertRaises(ValueError):
                fixed_plan(native, FixedMove("a"*64, 42, 1, False))

    def test_strict_fixed_request_and_ordinary_input_unchanged(self):
        self.assertIsNone(fixed_request(b"<ordinary-original-native-input/>"))
        valid = ("<SCHEDULER_DRIVER_ACTION><ONE_DRS_FIXED_MOVE><NONCE>"+"a"*64+
                 "</NONCE><VM_ID>42</VM_ID><TARGET_HOST_ID>1</TARGET_HOST_ID><LIVE>0</LIVE>"
                 "</ONE_DRS_FIXED_MOVE></SCHEDULER_DRIVER_ACTION>")
        self.assertEqual(fixed_request(valid.encode()), FixedMove("a"*64, 42, 1, False))
        for bad in (valid.replace("<VM_ID>42</VM_ID>", "<VM_ID>42</VM_ID><VM_ID>43</VM_ID>"),
                    valid.replace("<VM_ID>42</VM_ID>", "<VM_ID>042</VM_ID>"),
                    valid.replace("<VM_ID>42</VM_ID>", "<VM_ID>2147483648</VM_ID>"),
                    valid.replace("<LIVE>0</LIVE>", "<LIVE>2</LIVE>"),
                    valid.replace("<LIVE>0</LIVE>", "<LIVE><X>0</X></LIVE>"),
                    valid.replace("<LIVE>0</LIVE>", "<LIVE>0</LIVE>injected"),
                    valid.replace("<ONE_DRS_FIXED_MOVE>", "<ONE_DRS_FIXED_MOVE path='/tmp/anything'>"),
                    valid.replace("SCHEDULER_DRIVER_ACTION", "FOREIGN"),
                    "<!DOCTYPE SCHEDULER_DRIVER_ACTION>"+valid):
            with self.subTest(bad=bad), self.assertRaises((ValueError, ET.ParseError)):
                fixed_request(bad.encode())


if __name__ == "__main__":
    unittest.main()
