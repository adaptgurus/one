"""Synthetic fixtures instantiate the actual generated native wire classes."""
from decimal import Decimal
import os
import pathlib
import sys
import unittest
from dataclasses import replace
from types import SimpleNamespace as N

ROOT = pathlib.Path(os.environ.get("ONEDRS_BENEFIT_SOURCE_ROOT", str(pathlib.Path(__file__).resolve().parents[1])))
sys.path.insert(0, str(ROOT))

from lib.benefit_inputs import observe
from lib.mapper.benefit import parse_policy
from lib.mapper.model import Allocation, Capacity, HostCapacity, VMRequirements, VMState, DStoreRequirement
from lib.models.vm import Vm
from lib.models.host import Host
from lib.models.host_pool import HostPool
from lib.models.vm_pool_extended import VmPool
from lib.models.scheduler_driver_action import SchedulerDriverAction
from lib.models.datastore import Datastore
from lib.models.datastore_pool import DatastorePool


POLICY = parse_policy({"BENEFIT_GATE_ENABLED": "YES", "BALANCE_MIN_IMPROVEMENT": "0.05",
                       "PACK_MIN_HOST_REDUCTION": 1, "METRICS_MAX_AGE_SECONDS": 300})


def fixture():
    vm = Vm(id=1, state=3, lcm_state=3, last_poll=999,
            monitoring=Vm.Monitoring(cpu=Decimal("20"), timestamp=990,
                nettx_bw=Decimal("2"), netrx_bw=Decimal("3"),
                diskrdbytes_bw=Decimal("4"), diskwrbytes_bw=Decimal("5")),
            history_records=Vm.HistoryRecords(history=[Vm.HistoryRecords.History(
                oid=1, seq=0, hid=1, ds_id=100, stime=900, etime=0)]))
    host = Host(id=1, state=2, host_share=Host.HostShare(cpu_usage=0),
                monitoring=Host.Monitoring(timestamp=990,
                    capacity=Host.Monitoring.Capacity(used_memory=0)))
    request = SchedulerDriverAction(vm_pool=VmPool(vm=[vm]), host_pool=HostPool(host=[host]))
    requirement = VMRequirements(id=1, state=VMState.RUNNING, memory=256,
                                cpu_ratio=0.1, cpu_usage=0.2, host_ids={1, 2})
    capacity = HostCapacity(id=1, memory=Capacity(4096, 256), cpu=Capacity(1, 0.1),
                            net=Capacity(100, 0))
    return request, requirement, capacity


def inspect(request, requirement, capacity, *, now=1000, cooldown=300,
            criteria=None, current=None):
    return observe(request, [requirement], [Allocation(1, 1)] if current is None else current,
                   [capacity], {"cpu_usage_balance": 1} if criteria is None else criteria,
                   POLICY, now, cooldown)


class BenefitInputTests(unittest.TestCase):
    def test_real_monitoring_field_is_fresh_at_age_boundary(self):
        for stamp, fresh in ((700, True), (699, False), (1000, True), (1001, False),
                             (None, False), (0, False)):
            with self.subTest(timestamp=stamp):
                request, requirement, capacity = fixture()
                request.vm_pool.vm[0].monitoring.timestamp = stamp
                observed, unused = inspect(request, requirement, capacity)
                self.assertIs(observed["objective_available"], fresh)
                self.assertTrue(observed["hard_input_available"])
                self.assertEqual(observed["vm_monitoring_timestamps"]["1"], stamp)

    def test_last_poll_does_not_replace_missing_metric_timestamp(self):
        request, requirement, capacity = fixture()
        request.vm_pool.vm[0].monitoring.timestamp = None
        request.vm_pool.vm[0].last_poll = 1000
        observed, unused = inspect(request, requirement, capacity)
        self.assertFalse(observed["objective_available"])

    def test_missing_zero_and_malformed_measurements_are_distinct(self):
        for measured, available in ((None, False), (Decimal("0"), True),
                                    (Decimal("NaN"), False), (Decimal("Infinity"), False),
                                    (Decimal("-1"), False)):
            with self.subTest(measured=str(measured)):
                request, requirement, capacity = fixture()
                request.vm_pool.vm[0].monitoring.cpu = measured
                observed, unused = inspect(request, requirement, capacity)
                self.assertIs(observed["objective_available"], available)

    def test_stale_or_missing_target_monitoring_is_not_hard_fault_proof(self):
        for stamp in (None, 0, 699, 1001):
            with self.subTest(timestamp=stamp):
                request, requirement, capacity = fixture()
                request.host_pool.host[0].monitoring.timestamp = stamp
                observed, unused = inspect(request, requirement, capacity)
                self.assertFalse(observed["hard_input_available"])

    def test_pack_does_not_fabricate_a_cpu_usage_score(self):
        request, requirement, capacity = fixture()
        request.vm_pool.vm[0].monitoring = None
        observed, unused = inspect(request, requirement, capacity, criteria="pack")
        self.assertTrue(observed["objective_available"])
        self.assertEqual(observed["required_measured_metrics"], [])
        self.assertEqual(observed["vm_monitoring_timestamps"], {})

    def test_network_metric_requires_actual_normalization_capacity(self):
        request, requirement, capacity = fixture()
        for net in (None, Capacity(0, 0), Capacity(float("nan"), 0)):
            with self.subTest(net=net):
                observed, unused = inspect(request, requirement, replace(capacity, net=net),
                                           criteria={"net_usage_balance": 1})
                self.assertFalse(observed["objective_available"])

    def test_cooldown_boundary_and_current_placement_time(self):
        for started, held in ((701, True), (700, False), (699, False)):
            with self.subTest(started=started):
                request, requirement, capacity = fixture()
                request.vm_pool.vm[0].history_records.history[0].stime = started
                observed, holds = inspect(request, requirement, capacity)
                self.assertEqual(holds, {1} if held else set())
                self.assertTrue(observed["cooldown_available"])

    def test_missing_or_future_history_time_holds_without_inventing_expiry(self):
        for started in (None, 0, 1001):
            with self.subTest(started=started):
                request, requirement, capacity = fixture()
                request.vm_pool.vm[0].history_records.history[0].stime = started
                observed, holds = inspect(request, requirement, capacity)
                self.assertFalse(observed["cooldown_available"])
                self.assertEqual(holds, {1})
                self.assertEqual(observed["current_histories"]["1"]["stime"], started)

    def test_new_native_host_constraint_is_not_erased_by_cooldown(self):
        request, requirement, capacity = fixture()
        observed, holds = inspect(request, replace(requirement, host_ids={2}), capacity)
        self.assertEqual(holds, set())
        self.assertTrue(observed["hard_input_available"])

    def test_failed_source_is_not_a_target_telemetry_requirement(self):
        request, requirement, capacity = fixture()
        request.host_pool.host[0].monitoring.timestamp = 1
        observed, holds = inspect(request, requirement, replace(capacity, healthy=False))
        self.assertEqual(holds, set())
        self.assertTrue(observed["hard_input_available"])

    def test_unknown_host_state_cannot_become_a_fault_or_constraint_repair(self):
        for state in (None, True, "3", 1, 5, 6, 7, 999, -1):
            with self.subTest(state=state):
                request, requirement, capacity = fixture()
                request.host_pool.host[0].state = state
                observed, unused = inspect(request, requirement, replace(capacity, healthy=False))
                self.assertFalse(observed["hard_input_available"])
                self.assertEqual(observed["host_states"]["1"], state)

    def test_known_native_excluded_states_remain_constraint_inputs(self):
        for state in (0, 3, 4, 8):
            with self.subTest(state=state):
                request, requirement, capacity = fixture()
                request.host_pool.host[0].state = state
                request.host_pool.host[0].monitoring.timestamp = None
                observed, unused = inspect(request, requirement, replace(capacity, healthy=False))
                self.assertTrue(observed["hard_input_available"])

    def test_absent_source_host_cannot_supply_a_repair_cause(self):
        request, requirement, capacity = fixture()
        request.host_pool.host = []
        observed, unused = inspect(request, requirement, replace(capacity, healthy=False))
        self.assertFalse(observed["hard_input_available"])

    def test_local_storage_missing_generic_fields_are_not_numeric_zero(self):
        for used, free, expected in ((None, None, False), (None, 0, False),
                                     (0, None, False), (0, 0, True), (100, 0, True)):
            with self.subTest(used=used, free=free):
                request, requirement, capacity = fixture()
                request.host_pool.host[0].host_share = Host.HostShare(
                    datastores=Host.HostShare.Datastores(used_disk=used, free_disk=free))
                request.datastore_pool = DatastorePool(datastore=[Datastore(id=100, template=N(children=[]))])
                requirement.storage[0] = DStoreRequirement(0, 1, 10, local_dstore_ids={1: [100]})
                observed, unused = inspect(request, requirement, capacity,
                    current=[Allocation(1, 1, 100, "local")])
                self.assertIs(observed["hard_input_available"], expected)
                source = observed["storage_capacity_sources"][0]
                self.assertEqual(source["source"], "HOST_SHARE_GENERIC")
                self.assertEqual(source["fields"]["USED_DISK"], None if used is None else str(used))

    def test_explicit_local_limit_does_not_invent_missing_used_disk(self):
        request, requirement, capacity = fixture()
        request.host_pool.host[0].host_share = Host.HostShare(
            datastores=Host.HostShare.Datastores(used_disk=0, free_disk=None))
        request.datastore_pool = DatastorePool(datastore=[Datastore(id=100,
            template=N(children=[N(qname="LIMIT_MB", text="100")]))])
        requirement.storage[0] = DStoreRequirement(0, 1, 10, local_dstore_ids={1: [100]})
        current = [Allocation(1, 1, 100, "local")]
        observed, unused = inspect(request, requirement, capacity, current=current)
        self.assertTrue(observed["hard_input_available"])
        request.host_pool.host[0].host_share.datastores.used_disk = None
        observed, unused = inspect(request, requirement, capacity, current=current)
        self.assertFalse(observed["hard_input_available"])

    def test_actual_local_entry_and_shared_capacity_need_present_used_values(self):
        for shared in (False, True):
            with self.subTest(shared=shared):
                request, requirement, capacity = fixture()
                request.datastore_pool = DatastorePool(datastore=[Datastore(id=100,
                    total_mb=100, used_mb=None, template=N(children=[]))])
                request.host_pool.host[0].host_share = Host.HostShare(datastores=Host.HostShare.Datastores(
                    used_disk=0, free_disk=100, ds=[Host.HostShare.Datastores.Ds(
                        id=100, total_mb=100, used_mb=None)]))
                requirement.storage[0] = DStoreRequirement(0, 1, 10,
                    local_dstore_ids={} if shared else {1: [100]},
                    shared_dstore_ids=[100] if shared else [])
                observed, unused = inspect(request, requirement, capacity,
                    current=[Allocation(1, 1, 100, "shared" if shared else "local")])
                self.assertFalse(observed["hard_input_available"])

    def test_duplicate_or_changed_history_cannot_create_baseline_identity(self):
        for changed in ("duplicate", "host", "vm"):
            with self.subTest(changed=changed):
                request, requirement, capacity = fixture()
                records = request.vm_pool.vm[0].history_records.history
                if changed == "duplicate":
                    records.append(records[0])
                elif changed == "host":
                    records[0].hid = 2
                else:
                    records[0].oid = 2
                observed, unused = inspect(request, requirement, capacity)
                self.assertFalse(observed["hard_input_available"])

    def test_recreated_pending_history_is_not_current_resident_placement(self):
        request, requirement, capacity = fixture()
        requirement = replace(requirement, state=VMState.PENDING)
        observed, holds = inspect(request, requirement, capacity, current=[])
        self.assertTrue(observed["hard_input_available"])
        self.assertEqual(holds, set())
        self.assertEqual(observed["current_histories"], {})

    def test_invalid_actual_clock_is_unavailable(self):
        request, requirement, capacity = fixture()
        for clock in (None, 0, -1, 1.0, True):
            with self.subTest(clock=clock):
                with self.assertRaises(ValueError):
                    inspect(request, requirement, capacity, now=clock)


if __name__ == "__main__":
    unittest.main(verbosity=2)
