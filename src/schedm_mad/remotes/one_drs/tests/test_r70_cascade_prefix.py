"""Isolated recovery scenario and exact assignment regression."""
import itertools
import time
import unittest
from unittest.mock import patch

from lib.mapper.model import VMGroup
from lib.resilience import ResiliencePolicy, validate_resilience
from test_cascade_admission import host, vm

class CascadePrefix(unittest.TestCase):
    def test_n2_intermediate_loss(self):
        hosts = [host(i,20,"rack-"+str(i)) for i in (1,2,3)]
        groups = [VMGroup(id=7,affined=True,vm_ids={41,42})]
        with self.assertRaisesRegex(ValueError,"resilience admission failed"):
            validate_resilience(hosts,[vm(41,2),vm(42,2)],
                ResiliencePolicy(enabled=True,host_failure_tolerance=2),
                vm_groups=groups,current_placement={41:1,42:2})

    def test_all_loss_cardinalities(self):
        hosts = [host(i,20,"rack-"+str(i)) for i in (1,2,3,4)]
        report = validate_resilience(hosts,[vm(41,2)],
            ResiliencePolicy(enabled=True,host_failure_tolerance=2),
            current_placement={41:1})
        self.assertEqual(report.scenarios_checked,10)
        report = validate_resilience(hosts,[vm(41,2)],
            ResiliencePolicy(enabled=True,host_failure_tolerance=1,
                failure_domain_tolerance=2,combined_failure_modes=True),
            current_placement={41:1})
        self.assertEqual(report.scenarios_checked,38)

    def test_scenario_limit_precedes_enumeration(self):
        hosts = [host(i,20,"rack-"+str(i)) for i in range(64)]
        with patch("lib.resilience.combinations",side_effect=AssertionError("over-limit enumeration")):
            with self.assertRaisesRegex(ValueError,"exceeding safety limit"):
                validate_resilience(hosts,[],ResiliencePolicy(enabled=True,
                    host_failure_tolerance=1,failure_domain_tolerance=4,
                    combined_failure_modes=True,max_failure_scenarios=1024))

    def test_matching_exact_small_cases(self):
        from lib.resilience import _has_distinct_assignment
        hosts=(1,2,3)
        sets=[set(v) for n in range(4) for v in itertools.combinations(hosts,n)]
        for choices in itertools.product(sets,repeat=3):
            candidates=dict(enumerate(choices))
            expected=any(all(h in candidates[v] for v,h in enumerate(p))
                         for p in itertools.permutations(hosts))
            self.assertEqual(_has_distinct_assignment([0,1,2],candidates,
                        lambda h:h,time.monotonic()+5),expected)

    def test_hall_deficit_and_domain_aliases(self):
        from lib.resilience import _has_distinct_assignment
        candidates={i:set(range(19)) for i in range(20)}
        candidates[20]={20,21}
        self.assertFalse(_has_distinct_assignment(list(candidates),candidates,
                            lambda h:h,time.monotonic()+5))
        self.assertTrue(_has_distinct_assignment([1,2],{1:{1,2},2:{2,3}},
                         lambda h:"rack-a" if h in {1,2} else "rack-b",time.monotonic()+5))
        self.assertFalse(_has_distinct_assignment([1,2],{1:{1},2:{2}},
                         lambda h:"same-rack",time.monotonic()+5))

    def test_matching_deadline(self):
        from lib.resilience import _has_distinct_assignment
        with self.assertRaisesRegex(ValueError,"time budget exhausted"):
            _has_distinct_assignment([1],{1:{1}},lambda h:h,time.monotonic()-1)

if __name__=="__main__":unittest.main()
