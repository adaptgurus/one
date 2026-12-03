"""Directly test the common feasibility witness; no live scheduler or VM."""
import time
import unittest
from unittest.mock import patch

from lib.mapper.model import VMGroup
from lib.recovery_fit import validate_joint_recovery_fit
from test_cascade_admission import host, vm


class R61RecoveryWitness(unittest.TestCase):
    def verify(self, hosts, workloads, groups, candidates, spread=True, **kw):
        return validate_joint_recovery_fit(
            hosts, workloads, groups, candidates,
            memory_reserve_percent=0, cpu_reserve_percent=0,
            failure_domain_spread=spread, label="fixture exact prefix", **kw)

    def test_fixed_prefix_with_groups_does_not_start_solver(self):
        hosts = [host(1, 10, "rack-a"), host(2, 10, "rack-b")]
        workloads = [vm(1, 2), vm(2, 2), vm(3, 2)]
        groups = [VMGroup(id=1, affined=True, vm_ids={1, 2}),
                  VMGroup(id=2, affined=False, vm_ids={2, 3})]
        with patch("lib.recovery_fit.PULP_CBC_CMD", side_effect=AssertionError("fixed witness started CBC")):
            self.verify(hosts, workloads, groups, {1: {1}, 2: {1}, 3: {2}})

    def test_fixed_witness_rejects_conflicting_capacity_and_group_rules(self):
        hosts = [host(1, 10, "rack-a"), host(2, 10, "rack-a"), host(3, 10, "rack-b")]
        for name, workloads, groups, candidates in (
            ("capacity", [vm(1, 6), vm(2, 6)], [], {1:{1},2:{1}}),
            ("affinity", [vm(1, 2), vm(2, 2)], [VMGroup(id=1,affined=True,vm_ids={1,2})], {1:{1},2:{2}}),
            ("anti-affinity", [vm(1, 2), vm(2, 2)], [VMGroup(id=1,affined=False,vm_ids={1,2})], {1:{1},2:{1}}),
            ("domain spread", [vm(1, 2), vm(2, 2)], [VMGroup(id=1,affined=False,vm_ids={1,2})], {1:{1},2:{2}}),
        ):
            with self.subTest(name=name), patch("lib.recovery_fit.PULP_CBC_CMD", side_effect=AssertionError("fixed witness started CBC")):
                with self.assertRaisesRegex(ValueError, name):
                    self.verify(hosts, workloads, groups, candidates)

    def test_nonfixed_group_still_uses_actual_cbc(self):
        hosts = [host(1, 10, "rack-a"), host(2, 10, "rack-b")]
        workloads = [vm(1, 2), vm(2, 2)]
        groups = [VMGroup(id=1, affined=False, vm_ids={1,2})]
        self.verify(hosts, workloads, groups, {1:{1,2},2:{1,2}})

    def test_fixed_prefix_deadline_remains_enforced(self):
        with self.assertRaisesRegex(ValueError, "time budget exhausted"):
            self.verify([host(1,10,"rack-a")],[vm(1,2)],[],{1:{1}},deadline=time.monotonic()-1)

if __name__ == "__main__":
    unittest.main()
