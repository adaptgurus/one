"""Native ILP resource-boundary regressions; requires the qualified CBC path.

These are isolated model tests. They do not contact a daemon, host or guest.
Authored during R26 source work; execution belongs to the qualification phase.
"""
import os
import pathlib
import sys
import unittest

ROOT = pathlib.Path(os.environ.get("ONEDRS_BENEFIT_SOURCE_ROOT", str(pathlib.Path(__file__).resolve().parents[1])))
sys.path.insert(0, str(ROOT))

from pulp import (COIN_CMD, LpSolutionIntegerFeasible, LpSolutionOptimal,
                  LpStatusInfeasible, LpStatusOptimal)
from lib.mapper.ilp_optimizer import ILPOptimizer
from lib.mapper.model import (Allocation, Capacity, DStoreRequirement, HostCapacity,
                              VMGroup, VMRequirements, VMState, VNetCapacity)


def requirement(vid=1, state=VMState.PENDING, **kwargs):
    return VMRequirements(id=vid, state=state, memory=128, cpu_ratio=0.1, **kwargs)


def build(requirements, *, current=(), groups=(), networks=(), hosts=None,
          criteria="pack", **kwargs):
    return ILPOptimizer(
        current_placement=list(current), vm_requirements=requirements,
        vm_groups=list(groups),
        host_capacities=(hosts if hosts is not None else
                         [HostCapacity(1, Capacity(4096, 0), Capacity(4, 0), cluster_id=7)]),
        dstore_capacities=[], image_dstore_capacities=[], vnet_capacities=list(networks),
        criteria=criteria, **kwargs)


def solve(requirements, **kwargs):
    optimizer = build(requirements, solver=COIN_CMD(msg=False, timeLimit=10,
                        path=os.environ["ONEDRS_BENEFIT_CBC"]), **kwargs)
    optimizer.map()
    return optimizer


class ResourceBoundaryTests(unittest.TestCase):
    def test_unmatched_allocated_resident_is_infeasible_without_preemption(self):
        optimizer = solve([requirement(state=VMState.RUNNING, host_ids=set())],
                          current=[Allocation(1, 1)])
        self.assertEqual(optimizer._model.status, LpStatusInfeasible)
        self.assertEqual(optimizer.placements(), [{}])

    def test_unmatched_new_vm_can_remain_pending(self):
        optimizer = solve([requirement(host_ids=set())])
        self.assertEqual(optimizer._model.status, LpStatusOptimal)
        self.assertIsNone(optimizer.placements()[0][1])

    def test_unmatched_allocated_affined_group_cannot_be_evicted(self):
        optimizer = solve([requirement(1, VMState.RUNNING, host_ids=set()),
                           requirement(2, VMState.RUNNING, host_ids={1})],
                          current=[Allocation(1, 1), Allocation(2, 1)],
                          groups=[VMGroup(3, True, {1, 2})])
        self.assertEqual(optimizer._model.status, LpStatusInfeasible)

    def test_one_nic_selects_one_of_two_network_alternatives(self):
        optimizer = solve([requirement(nic_matches={0: [8, 9]})],
                          networks=[VNetCapacity(8, 1, [7]), VNetCapacity(9, 1, [7])])
        self.assertEqual(optimizer._model.status, LpStatusOptimal)
        allocation = optimizer.placements()[0][1]
        self.assertIsNotNone(allocation)
        self.assertEqual(set(allocation.nics), {0})
        self.assertIn(allocation.nics[0], {8, 9})

    def test_distinct_network_policy_allocates_each_nic_once(self):
        optimizer = solve([requirement(nic_matches={0: [8, 9], 1: [8, 9]})],
                          networks=[VNetCapacity(8, 2, [7]), VNetCapacity(9, 2, [7])])
        allocation = optimizer.placements()[0][1]
        self.assertIsNotNone(allocation)
        self.assertEqual(set(allocation.nics), {0, 1})
        self.assertEqual(len(set(allocation.nics.values())), 2)

    def test_distinct_network_policy_cannot_share_one_network(self):
        optimizer = solve([requirement(nic_matches={0: [8], 1: [8]})],
                          networks=[VNetCapacity(8, 2, [7])])
        self.assertIsNone(optimizer.placements()[0][1])

    def test_explicit_network_sharing_still_accounts_for_both_addresses(self):
        for addresses in (1, 2):
            with self.subTest(addresses=addresses):
                optimizer = solve([requirement(nic_matches={0: [8], 1: [8]}, share_vnets=True)],
                                  networks=[VNetCapacity(8, addresses, [7])])
                allocation = optimizer.placements()[0][1]
                if addresses == 1:
                    self.assertIsNone(allocation)
                else:
                    self.assertEqual(allocation.nics, {0: 8, 1: 8})

    def test_missing_empty_and_cross_cluster_networks_do_not_disappear(self):
        for matches in ({0: []}, {0: [99]}, {0: [8], 1: [9]}):
            with self.subTest(matches=matches):
                optimizer = solve([requirement(nic_matches=matches)],
                                  networks=[VNetCapacity(8, 2, [7]), VNetCapacity(9, 2, [11])])
                self.assertEqual(optimizer._model.status, LpStatusOptimal)
                self.assertIsNone(optimizer.placements()[0][1])

    def test_missing_image_datastore_blocks_positive_and_zero_byte_references(self):
        for size in (0, 1024):
            with self.subTest(size=size):
                optimizer = solve([requirement(image_storage={99: size})])
                self.assertEqual(optimizer._model.status, LpStatusOptimal)
                self.assertIsNone(optimizer.placements()[0][1])

    def test_missing_local_and_shared_system_datastores_are_unavailable(self):
        for local, shared in (({1: [99]}, []), ({}, [99]), ({}, [])):
            with self.subTest(local=local, shared=shared):
                storage = {0: DStoreRequirement(0, 1, 1, local, shared)}
                optimizer = solve([requirement(storage=storage)])
                self.assertEqual(optimizer._model.status, LpStatusOptimal)
                self.assertIsNone(optimizer.placements()[0][1])

    def test_migration_count_still_places_feasible_new_workload(self):
        optimizer = solve([requirement(1), requirement(2)], criteria="migration_count")
        self.assertTrue(all(allocation is not None for allocation in optimizer.placements()[0].values()))

    def test_missing_network_candidate_does_not_hide_an_existing_alternative(self):
        optimizer = solve([requirement(nic_matches={0: [99, 8]})],
                          networks=[VNetCapacity(8, 1, [7])])
        self.assertEqual(optimizer.placements()[0][1].nics, {0: 8})

    def test_affined_pending_group_retains_both_nic_cluster_requirements(self):
        optimizer = solve([requirement(1, nic_matches={0: [8]}),
                           requirement(2, nic_matches={0: [9]})],
                          groups=[VMGroup(3, True, {1, 2})],
                          networks=[VNetCapacity(8, 1, [7]), VNetCapacity(9, 1, [11])])
        self.assertEqual(optimizer.placements()[0], {1: None, 2: None})


class ResultBoundaryTests(unittest.TestCase):
    def unsolved(self, requirements=None):
        optimizer = build(requirements or [requirement()])
        optimizer._add_variables()
        optimizer._model.status = LpStatusOptimal
        optimizer._model.sol_status = LpSolutionOptimal
        return optimizer

    def test_weighted_objective_requires_finite_positive_total(self):
        for criteria in ({}, {"memory_balance": 0}, {"memory_balance": -1},
                         {"memory_balance": float("nan")}, {"memory_balance": float("inf")},
                         {"memory_balance": True}, "unknown", []):
            with self.subTest(criteria=criteria), self.assertRaises(ValueError):
                build([requirement()], criteria=criteria)
        optimizer = build([requirement()], criteria={"memory_balance": 1, "net_usage_balance": 0})
        self.assertEqual(optimizer._criteria, {"memory": 1})

    def test_integer_feasible_timeout_is_not_a_proven_optimum(self):
        optimizer = self.unsolved()
        optimizer._model.sol_status = LpSolutionIntegerFeasible
        with self.assertRaisesRegex(ValueError, "not proven"):
            optimizer._set_opt_placement()
        self.assertEqual(optimizer.placements(), [{}])

    def test_fractional_assignment_cannot_be_rounded_into_placement(self):
        optimizer = self.unsolved()
        optimizer._x_next[1, 1].varValue = 0.5
        optimizer._x_pend[1, -1].varValue = 0.5
        with self.assertRaisesRegex(ValueError, "not binary"):
            optimizer._set_opt_placement()
        self.assertEqual(optimizer.placements(), [{}])

    def test_missing_host_does_not_publish_a_partial_result(self):
        optimizer = self.unsolved([requirement(1), requirement(2)])
        optimizer._x_next[1, 1].varValue = 1
        optimizer._x_pend[1, -1].varValue = 0
        optimizer._x_next[2, 1].varValue = 0
        optimizer._x_pend[2, -1].varValue = 0
        with self.assertRaisesRegex(ValueError, "exactly one host"):
            optimizer._set_opt_placement()
        self.assertEqual(optimizer.placements(), [{}])

    def test_required_datastore_cannot_disappear_from_result(self):
        optimizer = self.unsolved([requirement(storage={0: DStoreRequirement(0, 1, 1, {}, [])})])
        optimizer._x_next[1, 1].varValue = 1
        optimizer._x_pend[1, -1].varValue = 0
        with self.assertRaisesRegex(ValueError, "system datastore"):
            optimizer._set_opt_placement()
        self.assertEqual(optimizer.placements(), [{}])

    def test_unknown_disk_usage_is_not_a_balance_coefficient(self):
        optimizer = build([requirement()], criteria="disk_usage_balance")
        optimizer._add_variables()
        optimizer._create_expressions()
        optimizer._add_constraints()
        with self.assertRaisesRegex(ValueError, "finite nonnegative usage"):
            optimizer._set_objective()

    def test_native_profile_rejects_eviction_and_multiple_system_stores(self):
        with self.assertRaisesRegex(ValueError, "eviction"):
            build([requirement()], preemptive=True)
        with self.assertRaisesRegex(ValueError, "single system datastore"):
            build([requirement(storage={1: DStoreRequirement(1, 1, 1, {}, [])})])
        with self.assertRaisesRegex(ValueError, "exactly one"):
            build([requirement()]).placements(2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
