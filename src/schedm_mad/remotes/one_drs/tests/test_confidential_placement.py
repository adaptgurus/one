import pathlib
import sys
import unittest
from types import SimpleNamespace

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1]))
from lib.confidential_placement import (
    STANDARD, UNKNOWN, HostEncryptionCapacity, native_placement_inventory,
    validate_solution,
)


class ConfidentialPlacementTests(unittest.TestCase):
    def record(self, profile, ledger="CONSISTENT"):
        return f"""<SCHEDULER_DRIVER_ACTION><VM_POOL><VM><ID>1</ID>
          <TEMPLATE>{profile}</TEMPLATE></VM></VM_POOL><HOST_POOL><HOST>
          <ID>2</ID><STATE>2</STATE><ENCRYPTION_LEDGER_STATUS>{ledger}</ENCRYPTION_LEDGER_STATUS>
          <ENCRYPTION_SEV_FREE_CONTEXTS>1</ENCRYPTION_SEV_FREE_CONTEXTS>
          <ENCRYPTION_SEV_ES_FREE_CONTEXTS>0</ENCRYPTION_SEV_ES_FREE_CONTEXTS>
          <ENCRYPTION_UNMANAGED_ACTIVE_DOMAINS>0</ENCRYPTION_UNMANAGED_ACTIVE_DOMAINS>
          <ENCRYPTION_UNCLASSIFIED_RESERVATIONS>0</ENCRYPTION_UNCLASSIFIED_RESERVATIONS>
          <HOST_SHARE><MAX_MEM>8192000</MAX_MEM><MEM_USAGE>4096000</MEM_USAGE></HOST_SHARE><VMS/>
          <TEMPLATE><MEMORY_ENCRYPTION_PROBE_STATUS>OK</MEMORY_ENCRYPTION_PROBE_STATUS>
          <MEMORY_ENCRYPTION_RUNTIME_CHECK>V1</MEMORY_ENCRYPTION_RUNTIME_CHECK>
          <MEMORY_ENCRYPTION_INVENTORY_STATUS>OK</MEMORY_ENCRYPTION_INVENTORY_STATUS>
          <MEMORY_ENCRYPTION_PROBED_AT>1000</MEMORY_ENCRYPTION_PROBED_AT>
          <MEMORY_ENCRYPTION_RECEIVED_AT>1001</MEMORY_ENCRYPTION_RECEIVED_AT>
          <MEMORY_ENCRYPTION_SEV>YES</MEMORY_ENCRYPTION_SEV><MEMORY_ENCRYPTION_SEV_MAX_GUESTS>5</MEMORY_ENCRYPTION_SEV_MAX_GUESTS>
          <MEMORY_ENCRYPTION_SEV_ES>YES</MEMORY_ENCRYPTION_SEV_ES><MEMORY_ENCRYPTION_SEV_ES_MAX_GUESTS>2</MEMORY_ENCRYPTION_SEV_ES_MAX_GUESTS>
          </TEMPLATE></HOST></HOST_POOL></SCHEDULER_DRIVER_ACTION>""".encode()

    def test_native_snapshot(self):
        profiles, hosts, restricted = native_placement_inventory(self.record(""), 1100)
        self.assertEqual(profiles, {1: STANDARD})
        self.assertFalse(restricted)
        self.assertEqual(hosts[2], HostEncryptionCapacity({"SEV": 1, "SEV-ES": 0}, 4000))
        profiles, _, _ = native_placement_inventory(self.record("<MEMORY_ENCRYPTION><TYPE>SEV</TYPE></MEMORY_ENCRYPTION>"), 1100)
        self.assertEqual(profiles[1], "SEV")
        profiles, _, _ = native_placement_inventory(self.record("<MEMORY_ENCRYPTION/>"), 1100)
        self.assertEqual(profiles[1], UNKNOWN)
        for ledger, now in (("RECONCILIATION_REQUIRED", 1100), ("CONSISTENT", 2000)):
            _, hosts, _ = native_placement_inventory(self.record("", ledger), now)
            self.assertFalse(hosts[2].contexts)

    def test_batch_does_not_overbook_context_or_memory(self):
        req = SimpleNamespace(state=SimpleNamespace(value="pending"), confidential_profile="SEV", native_movement_restricted=True, memory=2256, host_ids={2})
        alloc = SimpleNamespace(host_id=2, dstore_id=3)
        caps = {2: HostEncryptionCapacity({"SEV": 1}, 4000)}
        validate_solution({1: req}, {}, {1: alloc}, caps)
        with self.assertRaises(ValueError):
            validate_solution({1: req, 2: req}, {}, {1: alloc, 2: alloc}, caps)
        with self.assertRaises(ValueError):
            validate_solution({1: req}, {}, {1: alloc}, {2: HostEncryptionCapacity({"SEV": 1}, 1000)})

    def test_existing_guest_never_moves(self):
        req = SimpleNamespace(state=SimpleNamespace(value="running"), confidential_profile="SEV", native_movement_restricted=True, memory=2256, host_ids={2})
        old = SimpleNamespace(host_id=2, dstore_id=3)
        validate_solution({1: req}, {1: old}, {1: old}, {})
        with self.assertRaises(ValueError):
            validate_solution({1: req}, {1: old}, {1: None}, {})
        for host, ds in ((2, 4), (3, 3)):
            with self.assertRaises(ValueError):
                validate_solution({1: req}, {1: old}, {1: SimpleNamespace(host_id=host, dstore_id=ds)}, {})


    def test_existing_pci_movement_denied_without_blocking_ordinary_profile(self):
        profiles, _, restricted = native_placement_inventory(self.record("<PCI/>"), 1100)
        self.assertEqual(profiles[1], STANDARD)
        self.assertEqual(restricted, {1})
        req = SimpleNamespace(state=SimpleNamespace(value="running"),
            confidential_profile=STANDARD, native_movement_restricted=True,
            memory=2048, host_ids={2})
        old = SimpleNamespace(host_id=2, dstore_id=3)
        with self.assertRaises(ValueError):
            validate_solution({1: req}, {1: old}, {1: SimpleNamespace(host_id=3, dstore_id=3)}, {})


    def test_original_ilp_has_batch_context_and_committed_memory_constraints(self):
        from lib.mapper.ilp_optimizer import ILPOptimizer
        from lib.mapper.model import Capacity, HostCapacity, VMRequirements, VMState

        host = HostCapacity(id=2, memory=Capacity(8192, 0), cpu=Capacity(8, 0),
            encryption_contexts={"SEV": 1, "SEV-ES": 2}, encryption_free_memory_mib=5000)
        reqs = [
            VMRequirements(id=1, state=VMState.PENDING, memory=2256, cpu_ratio=1,
                host_ids={2}, confidential_profile="SEV", native_movement_restricted=True),
            VMRequirements(id=2, state=VMState.PENDING, memory=2256, cpu_ratio=1,
                host_ids={2}, confidential_profile="SEV", native_movement_restricted=True),
            VMRequirements(id=3, state=VMState.PENDING, memory=2256, cpu_ratio=1,
                host_ids={2}, confidential_profile="SEV-ES", native_movement_restricted=True),
        ]
        solver = ILPOptimizer(current_placement=[], vm_requirements=reqs, vm_groups=[],
            host_capacities=[host], dstore_capacities=[], image_dstore_capacities=[],
            vnet_capacities=[], criteria="pack")
        solver._add_variables()
        solver._create_expressions()
        solver._add_constraints()
        constraints = solver._model.constraints
        self.assertIn("encryption_contexts_SEV_2", constraints)
        self.assertIn("encryption_contexts_SEV_ES_2", constraints)
        for req in reqs:
            self.assertIn(f"encryption_committed_memory_2_{req.id}", constraints)

    def test_ordinary_only_solution_does_not_consume_protected_headroom(self):
        ordinary = SimpleNamespace(state=SimpleNamespace(value="pending"),
            confidential_profile=STANDARD, native_movement_restricted=False,
            memory=4096, host_ids={2})
        protected = SimpleNamespace(state=SimpleNamespace(value="pending"),
            confidential_profile="SEV", native_movement_restricted=True,
            memory=2256, host_ids={2})
        alloc = SimpleNamespace(host_id=2, dstore_id=3)
        caps = {2: HostEncryptionCapacity({"SEV": 1}, 3000)}
        validate_solution({1: ordinary, 2: protected}, {}, {1: alloc, 2: None}, caps)
        with self.assertRaises(ValueError):
            validate_solution({1: ordinary, 2: protected}, {}, {1: alloc, 2: alloc}, caps)
        with self.assertRaises(ValueError):
            validate_solution({1: ordinary}, {}, {99: alloc}, caps)

    def test_enrolled_gpu_receipt_not_portable_even_without_pci(self):
        gpu = "<LS_BFF_ACCELERATOR_EXPECTATION><VERSION>2</VERSION><MODE>GPU_PASSTHROUGH</MODE></LS_BFF_ACCELERATOR_EXPECTATION>"
        profiles, _, restricted = native_placement_inventory(self.record(gpu), 1100)
        self.assertEqual(profiles[1], STANDARD)
        self.assertEqual(restricted, {1})
        ordinary = "<LS_BFF_ACCELERATOR_EXPECTATION><VERSION>1</VERSION><MODE>NONE</MODE><TEMPLATE_ID>7</TEMPLATE_ID><GROUP_ID>9</GROUP_ID></LS_BFF_ACCELERATOR_EXPECTATION>"
        profiles, _, restricted = native_placement_inventory(self.record(ordinary), 1100)
        self.assertEqual(profiles[1], STANDARD)
        self.assertEqual(restricted, set())

    def test_inbound_ordinary_reschedule_does_not_supply_speculative_credit(self):
        req = SimpleNamespace(state=SimpleNamespace(value="pending"),
            confidential_profile="SEV", native_movement_restricted=True, memory=2256, host_ids={2})
        ordinary = SimpleNamespace(state=SimpleNamespace(value="resched"),
            confidential_profile=STANDARD, native_movement_restricted=False, memory=2048, host_ids={2})
        target = SimpleNamespace(host_id=2, dstore_id=3)
        original = SimpleNamespace(host_id=4, dstore_id=3)
        with self.assertRaises(ValueError):
            validate_solution({1: req, 2: ordinary}, {2: original}, {1: target, 2: target},
                {2: HostEncryptionCapacity({"SEV": 1}, 4000)})
