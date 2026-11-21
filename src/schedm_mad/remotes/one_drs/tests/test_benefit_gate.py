"""Synthetic native model inputs; actual CBC solves, zero service/guest calls."""
import os
import pathlib
import sys
import unittest

ROOT = pathlib.Path(os.environ.get("ONEDRS_BENEFIT_SOURCE_ROOT", str(pathlib.Path(__file__).resolve().parents[1])))
sys.path.insert(0, str(ROOT))

from unittest.mock import patch
from pulp import COIN_CMD, LpStatusNotSolved, LpSolutionNoSolutionFound
from lib.mapper.ilp_optimizer import ILPOptimizer
from lib.mapper.model import (Allocation, Capacity, HostCapacity, VMRequirements, VMState,
                              VMGroup, DStoreCapacity, DStoreRequirement)
from lib.mapper.benefit import parse_policy


def vm(vm_id, hosts=(1, 2), usage=0.2):
    return VMRequirements(id=vm_id, state=VMState.RUNNING, memory=256,
                          cpu_ratio=0.1, cpu_usage=usage, host_ids=set(hosts))

def solve(requirements, current, criteria, *, balance="0.25", pack=2,
          objective_available=True, cooldown=(), groups=(), hosts=None,
          allocations=None, datastores=(), input_changes=None, **native):
    host_ids = sorted(set(current.values()) | set().union(
        *(item.host_ids for item in requirements)))
    optimizer = ILPOptimizer(
        current_placement=(allocations if allocations is not None else
                           [Allocation(vid, hid) for vid, hid in current.items()]),
        vm_requirements=requirements, vm_groups=list(groups),
        host_capacities=(hosts if hosts is not None else
                         [HostCapacity(id=hid, memory=Capacity(4096, 0),
                                       cpu=Capacity(1, 0)) for hid in host_ids]),
        dstore_capacities=list(datastores), image_dstore_capacities=[], vnet_capacities=[],
        criteria=criteria,
        solver=COIN_CMD(msg=False, timeLimit=10, path=os.environ["ONEDRS_BENEFIT_CBC"]),
        benefit_policy={"BENEFIT_GATE_ENABLED": "YES",
                        "BALANCE_MIN_IMPROVEMENT": balance,
                        "PACK_MIN_HOST_REDUCTION": pack,
                        "METRICS_MAX_AGE_SECONDS": 300},
        benefit_inputs={"hard_input_available": True,
                        "objective_available": objective_available,
                        "cooldown_available": True,
                        "decision_unix_seconds": 1000,
                        "unavailable_reasons": [], **(input_changes or {})},
        cooldown_vm_ids=set(cooldown),
        **native,
    )
    optimizer.map()
    return optimizer


def migrations(optimizer, current):
    return {vid for vid, hid in current.items()
            if optimizer._opt_placement[vid].host_id != hid}


class NativeBenefitRedTests(unittest.TestCase):
    def test_balance_below_threshold_keeps_feasible_native_current(self):
        current = {1: 1, 2: 1}
        actual = solve([vm(1), vm(2)], current, {"cpu_usage_balance": 1})
        self.assertEqual(migrations(actual, current), set(),
                         "below-threshold primary gain must not create migration")

    def test_pack_one_host_gain_is_below_two_host_threshold(self):
        current = {1: 1, 2: 2}
        actual = solve([vm(1), vm(2)], current, "pack")
        self.assertEqual(migrations(actual, current), set(),
                         "migration tie cost must not count as host benefit")

    def test_unavailable_objective_is_not_an_invented_score(self):
        current = {1: 1, 2: 1}
        actual = solve([vm(1), vm(2)], current, {"cpu_usage_balance": 1},
                       balance="0.01", objective_available=False)
        self.assertEqual(migrations(actual, current), set())

    def test_cooldown_prevents_healthy_back_and_forth(self):
        current = {1: 1, 2: 1}
        actual = solve([vm(1), vm(2)], current, {"cpu_usage_balance": 1},
                       balance="0.01", cooldown=(1, 2))
        self.assertEqual(migrations(actual, current), set())

    def test_constraint_repair_cannot_carry_extra_pack_migration(self):
        current = {1: 1, 2: 2, 3: 3}
        actual = solve([vm(1, (2,), 0.1), vm(2, (2, 3), 0.1),
                        vm(3, (2, 3), 0.1)], current, "pack", cooldown=(3,))
        self.assertEqual(migrations(actual, current), {1},
                         "only the minimum necessary repair migration is allowed")


class NativeBenefitBoundaryTests(unittest.TestCase):
    def test_balance_below_equal_above_threshold_use_primary_load_points(self):
        for threshold, moved in (("0.26", False), ("0.25", True), ("0.24", True)):
            with self.subTest(threshold=threshold):
                current = {1: 1, 2: 1}
                actual = solve([vm(1, usage=0.25), vm(2, usage=0.25)], current,
                               {"cpu_usage_balance": 1}, balance=threshold)
                self.assertEqual(bool(migrations(actual, current)), moved)
                decision = actual.benefit_decision
                self.assertEqual(decision["expected_benefit"]["decimal"], "0.25")
                self.assertEqual(decision["units"], "ABSOLUTE_WEIGHTED_PEAK_LOAD")

    def test_no_numeric_tolerance_credits_subthreshold_gain(self):
        current = {1: 1, 2: 1}
        actual = solve([vm(1, usage=0.25), vm(2, usage=0.25)], current,
                       {"cpu_usage_balance": 1}, balance="0.2500000000000000000001")
        self.assertEqual(migrations(actual, current), set())
        self.assertEqual(actual.benefit_decision["reason"], "HOLD_BELOW_BENEFIT_THRESHOLD")

    def test_pack_below_equal_above_threshold_count_whole_hosts(self):
        for threshold, moved in ((3, False), (2, True), (1, True)):
            with self.subTest(threshold=threshold):
                current = {1: 1, 2: 2, 3: 3}
                actual = solve([vm(i, (1, 2, 3), 0.1) for i in current], current,
                               "pack", pack=threshold)
                self.assertEqual(bool(migrations(actual, current)), moved)
                self.assertEqual(actual.benefit_decision["expected_benefit"]["decimal"], "2")

    def test_weighted_peak_expression_retains_normalized_native_weights(self):
        current = {1: 1, 2: 1}
        actual = solve([vm(1, usage=0.25), vm(2, usage=0.25)], current,
                       {"cpu_usage_balance": 3, "memory_balance": 1}, balance="0.2")
        # CPU gain .25 weighted .75; memory gain256/4096 weighted .25.
        self.assertEqual(actual.benefit_decision["expected_benefit"]["decimal"], "0.203125")
        self.assertTrue(migrations(actual, current))

    def test_repair_minimizes_cooldown_violations_before_move_count(self):
        current = {1: 1, 2: 1}
        group = VMGroup(id=7, affined=False, vm_ids={1, 2})
        actual = solve([vm(1), vm(2)], current, "pack", groups=[group], cooldown=(1,))
        self.assertEqual(migrations(actual, current), {2})
        decision = actual.benefit_decision
        self.assertFalse(decision["current_baseline_feasible"])
        self.assertEqual(decision["minimum_cooldown_violations"], 0)
        self.assertEqual(decision["minimum_repair_migrations"], 1)

    def test_hard_group_repair_can_move_one_recent_vm_without_ping_pong_exemption(self):
        current = {1: 1, 2: 1}
        actual = solve([vm(1), vm(2)], current, "pack",
                       groups=[VMGroup(id=7, affined=False, vm_ids={1, 2})], cooldown=(1, 2))
        self.assertEqual(len(migrations(actual, current)), 1)
        self.assertEqual(actual.benefit_decision["minimum_cooldown_violations"], 1)
        self.assertEqual(len(actual.benefit_decision["moved_during_cooldown"]), 1)

    def test_repair_never_relaxes_group_migration_budget(self):
        with self.assertRaisesRegex(ValueError, "lacks a proven optimum"):
            solve([vm(1), vm(2)], {1: 1, 2: 1}, "pack",
                  groups=[VMGroup(id=7, affined=False, vm_ids={1, 2})], max_group_migrations=0)

    def test_fault_source_repair_preserves_other_residents_without_objective_score(self):
        current = {1: 1, 2: 2, 3: 3}
        actual = solve([vm(1, (2,)), vm(2, (2, 3)), vm(3, (2, 3))], current,
                       {"cpu_usage_balance": 1}, objective_available=False)
        self.assertEqual(migrations(actual, current), {1})
        self.assertIsNone(actual.benefit_decision["expected_benefit"])
        self.assertEqual(actual.benefit_decision["reason"], "HARD_PLACEMENT_REPAIR")

    def test_unavailable_hard_input_is_not_called_a_repair(self):
        with self.assertRaisesRegex(ValueError, "hard capacity/host observations"):
            solve([vm(1, (2,))], {1: 1}, "pack",
                  input_changes={"hard_input_available": False})

    def test_unknown_current_baseline_is_not_infeasible_repair(self):
        original = COIN_CMD.actualSolve
        def unknown_baseline(solver, model, **kwargs):
            if any(name.startswith("benefit_current_") for name in model.constraints):
                model.assignStatus(LpStatusNotSolved, LpSolutionNoSolutionFound)
                return LpStatusNotSolved
            return original(solver, model, **kwargs)
        with patch.object(COIN_CMD, "actualSolve", unknown_baseline):
            with self.assertRaisesRegex(ValueError, "CURRENT_PLACEMENT_BASELINE"):
                solve([vm(1), vm(2)], {1: 1, 2: 1}, "pack")

    def test_baseline_pins_current_datastore_not_only_host(self):
        requirement = vm(1, (1,))
        requirement.storage[0] = DStoreRequirement(id=0, vm_id=1, size=10,
                                                  local_dstore_ids={}, shared_dstore_ids=[101])
        actual = solve([requirement], {1: 1}, "pack",
                       allocations=[Allocation(1, 1, 100, "shared")],
                       datastores=[DStoreCapacity(100, Capacity(100, 10), cluster_ids=[0]),
                                   DStoreCapacity(101, Capacity(100, 0), cluster_ids=[0])],
                       allowed_storage_migrations=1)
        self.assertEqual(actual._opt_placement[1].dstore_id, 101)
        self.assertFalse(actual.benefit_decision["current_baseline_feasible"])
        self.assertEqual(actual.benefit_decision["minimum_repair_migrations"], 1)

    def test_pending_admission_can_coexist_with_zero_resident_migrations(self):
        resident = vm(1, usage=0.1)
        pending = VMRequirements(id=2, state=VMState.PENDING, memory=256,
                                 cpu_ratio=0.2, cpu_usage=0.1, host_ids={1, 2})
        actual = solve([resident, pending], {1: 1}, "pack")
        self.assertEqual(actual._opt_placement[1].host_id, 1)
        self.assertIsNotNone(actual._opt_placement[2])
        self.assertEqual(actual.benefit_decision["native_admitted_pending_vm_ids"], [2])
        self.assertTrue(actual.benefit_decision["current_baseline_feasible"])

    def test_pending_capacity_repair_cannot_carry_unrelated_pack_move(self):
        residents = [VMRequirements(id=1, state=VMState.RUNNING, memory=256,
                                   cpu_ratio=0.6, cpu_usage=0.1, host_ids={1, 2}),
                     VMRequirements(id=2, state=VMState.RUNNING, memory=256,
                                   cpu_ratio=0.4, cpu_usage=0.1, host_ids={1, 2}),
                     vm(4, (1, 2, 3), 0.1)]
        pending = VMRequirements(id=3, state=VMState.PENDING, memory=256,
                                 cpu_ratio=0.7, cpu_usage=0.1, host_ids={2})
        current = {1: 1, 2: 2, 4: 3}
        actual = solve(residents + [pending], current, "pack", pack=10)
        self.assertEqual(migrations(actual, current), {2})
        self.assertIsNotNone(actual._opt_placement[3])
        self.assertEqual(actual.benefit_decision["native_admitted_pending_vm_ids"], [3])
        self.assertTrue(actual.benefit_decision["repair_preserves_native_pending_admission"])
        self.assertFalse(actual.benefit_decision["physical_fault_claimed"])

    def test_unadmitted_pending_identity_is_not_substituted(self):
        pending = VMRequirements(id=2, state=VMState.PENDING, memory=8192,
                                 cpu_ratio=4, cpu_usage=0.1, host_ids={1, 2})
        actual = solve([vm(1), pending], {1: 1}, "pack")
        self.assertIsNone(actual._opt_placement[2])
        self.assertEqual(actual.benefit_decision["native_admitted_pending_vm_ids"], [])

    def test_missing_current_identity_refuses_quality_baseline(self):
        with self.assertRaisesRegex(ValueError, "exact resident placement identities"):
            solve([vm(1)], {}, "pack")

    def test_decision_is_detached_and_never_grants_acceptance(self):
        actual = solve([vm(1), vm(2)], {1: 1, 2: 1}, "pack")
        exposed = actual.benefit_decision
        exposed["policy"]["PACK_MIN_HOST_REDUCTION"] = 0
        self.assertEqual(actual.benefit_decision["policy"]["PACK_MIN_HOST_REDUCTION"], 2)
        self.assertIs(actual.benefit_decision["native_acceptance_claimed"], False)
        self.assertIs(actual.benefit_decision["production_qualification_claimed"], False)

    def test_enabled_policy_requires_explicit_valid_thresholds(self):
        valid = {"BENEFIT_GATE_ENABLED": "YES", "BALANCE_MIN_IMPROVEMENT": "0.05",
                 "PACK_MIN_HOST_REDUCTION": 1, "METRICS_MAX_AGE_SECONDS": 300}
        for field in list(valid)[1:]:
            with self.subTest(missing=field):
                wrong = dict(valid); del wrong[field]
                with self.assertRaises(ValueError):
                    parse_policy(wrong)
        for field, values in (("BALANCE_MIN_IMPROVEMENT", (0, -1, 2, "NaN", "Infinity", True)),
                              ("PACK_MIN_HOST_REDUCTION", (0, -1, 1.0, "01", 2147483648, True)),
                              ("METRICS_MAX_AGE_SECONDS", (0, -1, "1.1", 2147483648, True))):
            for value_ in values:
                with self.subTest(field=field, value=value_):
                    wrong = dict(valid); wrong[field] = value_
                    with self.assertRaises(ValueError):
                        parse_policy(wrong)
        self.assertIsNone(parse_policy({"BENEFIT_GATE_ENABLED": "NO"}))
        with self.assertRaises(ValueError):
            parse_policy({"BENEFIT_GATE_ENABLED": "NO", "PACK_MIN_HOST_REDUCTION": 0})
        for field in list(valid)[1:]:
            with self.subTest(disabled_null=field), self.assertRaises(ValueError):
                parse_policy({"BENEFIT_GATE_ENABLED": "NO", field: None})


if __name__ == "__main__":
    unittest.main(verbosity=2)
