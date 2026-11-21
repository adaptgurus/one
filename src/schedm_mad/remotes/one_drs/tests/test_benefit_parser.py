"""Synthetic native wire bytes exercise the real parser and actual CBC model.

Only configuration location and decision clock are substituted. No service,
provider, host, guest, acceptance ledger or custody directory is contacted.
"""
from copy import deepcopy
from contextlib import ExitStack
import os
import pathlib
import sys
import unittest
import xml.etree.ElementTree as ET
from unittest.mock import patch

ROOT = pathlib.Path(os.environ.get("ONEDRS_BENEFIT_SOURCE_ROOT", str(pathlib.Path(__file__).resolve().parents[1])))
sys.path.insert(0, str(ROOT))

from pulp import COIN_CMD
from lib.optimizer_parser import OptimizerParser


QUALITY = {"BENEFIT_GATE_ENABLED": "YES", "BALANCE_MIN_IMPROVEMENT": "0.26",
           "PACK_MIN_HOST_REDUCTION": "1", "METRICS_MAX_AGE_SECONDS": "300"}


def wire(quality=None, *, vector=True, timestamp=990, host_timestamp=990,
         started=900, cooldown=0):
    def element(parent, name, text=None):
        result = ET.SubElement(parent, name)
        if text is not None:
            result.text = str(text)
        return result

    root = ET.Element("SCHEDULER_DRIVER_ACTION")
    pool = element(root, "VM_POOL")
    for vid in (1, 2):
        vm = element(pool, "VM")
        for key, value in {"ID": vid, "STATE": 3, "LCM_STATE": 3, "LAST_POLL": 1000}.items():
            element(vm, key, value)
        template = element(vm, "TEMPLATE")
        element(template, "CPU", "0.1"); element(template, "MEMORY", 256)
        element(vm, "USER_TEMPLATE")
        monitoring = element(vm, "MONITORING")
        for key, value in {"TIMESTAMP": timestamp, "CPU": 25, "NETTX_BW": 0,
                           "NETRX_BW": 0, "DISKRDBYTES_BW": 0, "DISKWRBYTES_BW": 0}.items():
            if value is not None:
                element(monitoring, key, value)
        history = element(element(vm, "HISTORY_RECORDS"), "HISTORY")
        for key, value in {"OID": vid, "SEQ": 0, "HID": 1, "DS_ID": 100,
                           "STIME": started, "ETIME": 0}.items():
            element(history, key, value)
    pool = element(root, "HOST_POOL")
    for hid in (1, 2):
        host = element(pool, "HOST")
        for key, value in {"ID": hid, "STATE": 2, "CLUSTER_ID": 0}.items():
            element(host, key, value)
        element(host, "TEMPLATE")
        vms = element(host, "VMS")
        if hid == 1:
            element(vms, "ID", 1); element(vms, "ID", 2)
        share = element(host, "HOST_SHARE")
        for key, value in {"MAX_CPU": 100, "MAX_MEM": 4194304,
                           "CPU_USAGE": 50 if hid == 1 else 0,
                           "MEM_USAGE": 524288 if hid == 1 else 0}.items():
            element(share, key, value)
        datastores = element(share, "DATASTORES")
        element(datastores, "USED_DISK", 0); element(datastores, "FREE_DISK", 0)
        element(share, "PCI_DEVICES")
        monitoring = element(host, "MONITORING")
        if host_timestamp is not None:
            element(monitoring, "TIMESTAMP", host_timestamp)
        capacity = element(monitoring, "CAPACITY")
        element(capacity, "USED_MEMORY", 524288 if hid == 1 else 0)
    ds = element(element(root, "DATASTORE_POOL"), "DATASTORE")
    for key, value in {"ID": 100, "TYPE": 1, "TM_MAD": "shared", "TOTAL_MB": 1000,
                       "USED_MB": 0}.items():
        element(ds, key, value)
    element(element(ds, "CLUSTERS"), "ID", 0)
    element(element(ds, "TEMPLATE"), "SHARED", "YES")
    element(root, "VNET_POOL"); element(root, "VM_GROUP_POOL")
    cluster = element(element(root, "CLUSTER_POOL"), "CLUSTER")
    element(cluster, "ID", 0)
    template = element(cluster, "TEMPLATE")
    if vector:
        policy = element(template, "ONE_DRS")
        fields = {"POLICY": "BALANCE", "CPU_USAGE_WEIGHT": "1",
                  "MIGRATION_COOLDOWN_SECONDS": cooldown, **(quality or {})}
        for key, value in fields.items():
            element(policy, key, value)
    requirements = element(root, "REQUIREMENTS")
    for vid in (1, 2):
        vm = element(requirements, "VM")
        element(vm, "ID", vid)
        hosts = element(vm, "HOSTS")
        element(hosts, "ID", 1); element(hosts, "ID", 2)
        element(element(vm, "DATASTORES"), "ID", 100)
    return ET.tostring(root)


def parser(raw, *, mode="OPTIMIZE", recording=False, global_quality=None):
    config = {
        "MODE": deepcopy(OptimizerParser.DEFAULT_CONFIG[mode]),
        "SOLVER": COIN_CMD(msg=False, timeLimit=10, path=os.environ["ONEDRS_BENEFIT_CBC"]),
        "PREDICTIVE": 0, "MEMORY_SYSTEM_DS_SCALE": 0, "DIFFERENT_VNETS": True,
        "RESILIENCE": deepcopy(OptimizerParser.DEFAULT_CONFIG["RESILIENCE"]),
    }
    config["MODE"].update(global_quality or {})
    with patch.object(OptimizerParser, "_load_config", return_value=config):
        return OptimizerParser(raw, mode, decision_evidence=object() if recording else None)


def build(actor, now=1000):
    with patch("lib.optimizer_parser.time.time", return_value=now) as clock:
        optimizer = actor.build_optimizer()
    return optimizer, clock


class BenefitParserTests(unittest.TestCase):
    def test_real_xml_forwarding_uses_one_actual_clock_and_preserves_eligibility(self):
        actor = parser(wire(QUALITY, cooldown=300), recording=True)
        optimizer, clock = build(actor)
        clock.assert_called_once_with()
        self.assertEqual(optimizer._cooldown_vm_ids, {1, 2})
        self.assertEqual({vid: req.host_ids for vid, req in optimizer._vm_reqs.items()},
                         {1: {1, 2}, 2: {1, 2}})
        self.assertEqual(actor.decision_trace["decision_unix_seconds"], 1000)
        self.assertEqual(optimizer._benefit_inputs["decision_unix_seconds"], 1000)
        self.assertEqual(actor.decision_trace["benefit_inputs"], optimizer._benefit_inputs)
        optimizer.map()
        self.assertEqual({a.host_id for a in optimizer._opt_placement.values()}, {1})

    def test_default_off_preserves_original_no_recording_clock_behavior(self):
        actor = parser(wire())
        optimizer, clock = build(actor)
        clock.assert_not_called()
        self.assertIsNone(optimizer._benefit_policy)
        optimizer.map()
        self.assertIsNone(optimizer.benefit_decision)
        self.assertEqual({a.host_id for a in optimizer._opt_placement.values()}, {1, 2})

    def test_cluster_omission_cannot_inherit_an_unobserved_global_enable(self):
        optimizer, unused = build(parser(wire(), global_quality=QUALITY))
        self.assertIsNone(optimizer._benefit_policy)

    def test_absent_cluster_vector_uses_complete_global_optimize_policy(self):
        optimizer, clock = build(parser(wire(vector=False), global_quality=QUALITY))
        self.assertEqual(optimizer._benefit_policy["BALANCE_MIN_IMPROVEMENT"], "0.26")
        clock.assert_called_once_with()

    def test_enabled_cluster_must_supply_all_own_thresholds(self):
        for field in list(QUALITY)[1:]:
            quality = dict(QUALITY); del quality[field]
            with self.subTest(field=field), self.assertRaises(ValueError):
                build(parser(wire(quality), global_quality=QUALITY))

    def test_duplicate_or_empty_native_quality_fields_are_not_absent(self):
        for field in QUALITY:
            with self.subTest(field=field):
                wrong = {"BENEFIT_GATE_ENABLED": "NO", field: None}
                with self.assertRaises(ValueError):
                    build(parser(wire(wrong)))
        raw = wire(QUALITY).replace(b"</ONE_DRS>", b"<BENEFIT_GATE_ENABLED>NO</BENEFIT_GATE_ENABLED></ONE_DRS>")
        with self.assertRaisesRegex(ValueError, "Duplicate native benefit"):
            build(parser(raw))

    def test_place_does_not_acquire_optimize_gate_or_clock(self):
        optimizer, clock = build(parser(wire(QUALITY), mode="PLACE"))
        clock.assert_not_called()
        self.assertIsNone(optimizer._benefit_policy)
        self.assertEqual(optimizer._cooldown_vm_ids, set())

    def test_missing_and_stale_vm_metric_proof_hold_native_baseline(self):
        for stamp in (None, 699, 1001):
            with self.subTest(timestamp=stamp):
                optimizer, unused = build(parser(wire(QUALITY, timestamp=stamp)))
                optimizer.map()
                self.assertEqual(optimizer.benefit_decision["reason"], "HOLD_QUALITY_INPUT_UNAVAILABLE")
                self.assertEqual({a.host_id for a in optimizer._opt_placement.values()}, {1})
                self.assertIsNone(optimizer.benefit_decision["expected_benefit"])

    def test_stale_host_proof_cannot_be_a_repair_exception(self):
        optimizer, unused = build(parser(wire(QUALITY, host_timestamp=699)))
        with self.assertRaisesRegex(ValueError, "hard capacity/host observations"):
            optimizer.map()

    def test_actual_native_xml_threshold_boundary_uses_primary_score(self):
        for threshold, targets in (("0.26", {1}), ("0.25", {1, 2}), ("0.24", {1, 2})):
            with self.subTest(threshold=threshold):
                optimizer, unused = build(parser(wire({**QUALITY, "BALANCE_MIN_IMPROVEMENT": threshold})))
                optimizer.map()
                self.assertEqual({a.host_id for a in optimizer._opt_placement.values()}, targets)
                self.assertEqual(optimizer.benefit_decision["expected_benefit"]["decimal"], "0.25")

    def test_disabled_path_retains_existing_cooldown_host_pin(self):
        optimizer, clock = build(parser(wire(cooldown=300)))
        clock.assert_called_once_with()
        self.assertIsNone(optimizer._benefit_policy)
        self.assertEqual({vid: req.host_ids for vid, req in optimizer._vm_reqs.items()},
                         {1: {1}, 2: {1}})


if __name__ == "__main__":
    unittest.main(verbosity=2)
