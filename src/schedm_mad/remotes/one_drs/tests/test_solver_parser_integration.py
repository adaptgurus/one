"""Parser/proof source tests; startup doubles and release IDs are synthetic.

The actual startup guard and native C++ response consumer are independently
qualified during composition. No source fixture creates release authority.
"""
import copy
import hashlib
import json
import sys
import types
import unittest
import xml.etree.ElementTree as ET
from unittest.mock import patch

from pulp import COIN_CMD
from xsdata.formats.dataclass.parsers import XmlParser
from lib.models.admission import AdmissionInput, AdmissionProof
from lib.models.plan import Plan
from lib.optimizer_parser import OptimizerParser
from lib.optimizer_serializer import OptimizerSerializer
import test_benefit_parser as benefit
import test_native_solver_binding as solver_fixture
from test_native_automation_context import context_fixture, context_element


class RetainedConfigDouble:
    def __init__(self, raw):
        self.raw = raw
        self.reads = []

    def load_config(self, path):
        self.reads.append(path)
        return self.raw


def native_wire(context=None, *, admission=True):
    root = ET.fromstring(benefit.wire(benefit.QUALITY))
    ET.SubElement(root.find("CLUSTER_POOL/CLUSTER/TEMPLATE/ONE_DRS"), "ENABLED").text = "NO"
    if admission:
        native = ET.SubElement(root, "ONE_DRS_CONTEXT")
        ET.SubElement(native, "RECOVERY_ONLY").text = "0"
        ET.SubElement(native, "BACKGROUND_VMS")
    if context is not None:
        root.append(context_element(context))
    if admission:
        native = ET.SubElement(root, "ONE_DRS_ADMISSION")
        for key, value in (("NONCE", "1" * 64), ("EPOCH", "2" * 64),
                           ("INPUT_SHA256", "3" * 64), ("INSTANCE", "4" * 64),
                           ("MODE", "OPTIMIZE"), ("RESOURCE_ID", 0)):
            ET.SubElement(native, key).text = str(value)
    return ET.tostring(root)


class StartupGuardDouble:
    def __init__(self, context, raw):
        self.context = copy.deepcopy(context)
        self.raw = raw
        self.proof = {"qualification_sha256": context["qualification_sha256"],
                      "runtime_manifest_sha256": context["runtime_manifest_sha256"],
                      "input_sha256": "3" * 64}
        self.calls = 0

    def matches_context(self, context, raw):
        return context == self.context and raw == self.raw

    def verify_imports(self):
        self.calls += 1
        return copy.deepcopy(self.proof)


class SolverParserIntegrationTests(unittest.TestCase):
    def setUp(self):
        self.config = solver_fixture.fixture_config()
        self.context = context_fixture(hashlib.sha256(self.config).hexdigest(),
                                       solver_fixture.expected(self.config)["solver"])
        self.raw = native_wire(self.context)
        self.evidence = RetainedConfigDouble(self.config)
        self.actor = OptimizerParser(self.raw, "OPTIMIZE", decision_evidence=self.evidence)
        self.optimizer, unused_clock = benefit.build(self.actor)
        self.startup = StartupGuardDouble(self.context, self.raw)
        self.module_patch = patch.dict(sys.modules, {
            "native_automation_startup": types.SimpleNamespace(NativeStartupGuard=StartupGuardDouble)})
        self.module_patch.start()

    def tearDown(self):
        self.module_patch.stop()

    def proof(self, guard=None):
        current = self.optimizer._curr_placement
        return self.actor.reserve_proof(Plan(id=0), current, current, startup_guard=guard)

    def test_actual_single_read_selection_and_snapshot_reach_guard(self):
        self.assertEqual(self.evidence.reads, [OptimizerParser.CONFIG_FILE_PATH])
        self.assertIs(self.actor.config["ORIGINAL_CONFIG_BYTES"], self.config)
        self.assertIs(type(self.optimizer._solver), COIN_CMD)
        self.assertEqual(self.actor.decision_trace["solver_selection"],
                         solver_fixture.selection(self.config)["solver_selection"])
        self.actor.begin_solver_binding(self.optimizer)
        metadata = self.actor.verify_solver_binding(self.optimizer)
        self.assertTrue(metadata["solver_binding_verified"])
        self.assertFalse(metadata["production_authorization_claimed"])
        original = self.actor.automation_context
        original["solver"]["path"] = "/tmp/substitute"
        self.assertEqual(self.actor.automation_context, self.context)

    def test_legacy_fallback_is_observed_then_production_guard_refuses(self):
        bad = self.config.replace(b'"CBC"', b'"MISSING_SOLVER"')
        context = context_fixture(hashlib.sha256(bad).hexdigest(),
                                  solver_fixture.expected(bad)["solver"])
        actor = OptimizerParser(native_wire(context), "OPTIMIZE", decision_evidence=RetainedConfigDouble(bad))
        optimizer, unused = benefit.build(actor)
        self.assertIs(type(optimizer._solver), COIN_CMD)
        self.assertTrue(actor.decision_trace["solver_selection"]["fallback_used"])
        self.assertEqual(actor.decision_trace["solver_selection"]["configured_name"], "MISSING_SOLVER")
        with self.assertRaisesRegex(ValueError, "FALLBACK"):
            actor.begin_solver_binding(optimizer)

    def test_missing_native_admission_or_original_config_never_gets_binding(self):
        with self.assertRaisesRegex(ValueError, "original OPTIMIZE admission"):
            OptimizerParser(native_wire(self.context, admission=False), "OPTIMIZE", decision_evidence=self.evidence)
        self.actor.config["ORIGINAL_CONFIG_BYTES"] = None
        with self.assertRaisesRegex(ValueError, "ORIGINAL_CONFIG_REQUIRED"):
            self.actor.begin_solver_binding(self.optimizer)

    def test_neither_one_guard_nor_unverified_begin_can_emit_fifth_field(self):
        with self.assertRaisesRegex(ValueError, "completed solver"):
            self.proof(self.startup)
        self.actor.begin_solver_binding(self.optimizer)
        with self.assertRaisesRegex(ValueError, "completed solver"):
            self.proof(self.startup)
        self.actor.verify_solver_binding(self.optimizer)
        with self.assertRaisesRegex(ValueError, "exact original startup"):
            self.proof()
        with self.assertRaisesRegex(ValueError, "exact original startup"):
            self.proof(types.SimpleNamespace(matches_context=lambda *args: True,
                                              verify_imports=lambda: self.startup.proof))

    def test_both_guard_checks_emit_exact_fifth_field_and_roundtrip(self):
        self.actor.begin_solver_binding(self.optimizer)
        self.actor.verify_solver_binding(self.optimizer)
        proof = self.proof(self.startup)
        self.assertEqual(self.startup.calls, 1)
        self.assertEqual(proof.automation_qualification_sha256, self.context["qualification_sha256"])
        plan = Plan(id=0, admission_proof=proof)
        xml = OptimizerSerializer(0).render(plan)
        node = ET.fromstring(xml).find("ADMISSION_PROOF")
        self.assertEqual([child.tag for child in node],
                         ["INPUT", "PROTECTION", "OUTCOME_SHA256", "STEPS", "AUTOMATION_QUALIFICATION_SHA256"])
        self.assertEqual(XmlParser().from_string(xml, Plan).admission_proof, proof)

    def test_startup_scope_substitution_refuses(self):
        self.actor.begin_solver_binding(self.optimizer)
        self.actor.verify_solver_binding(self.optimizer)
        for key in ("qualification_sha256", "runtime_manifest_sha256", "input_sha256"):
            with self.subTest(key=key):
                altered = StartupGuardDouble(self.context, self.raw)
                altered.proof[key] = "f" * 64
                with self.assertRaisesRegex(ValueError, "startup proof differs"):
                    self.proof(altered)
        altered = StartupGuardDouble(self.context, self.raw + b" ")
        with self.assertRaisesRegex(ValueError, "exact original startup"):
            self.proof(altered)

    def test_successful_old_solver_check_is_rechecked_at_proof_boundary(self):
        self.actor.begin_solver_binding(self.optimizer)
        self.actor.verify_solver_binding(self.optimizer)
        self.optimizer._solver.path = "/bin/true"
        with self.assertRaisesRegex(ValueError, "ACTUAL_FIXED"):
            self.proof(self.startup)

    def test_legacy_four_child_proof_and_absent_context_behavior_are_preserved(self):
        actor = OptimizerParser(native_wire(), "OPTIMIZE", decision_evidence=RetainedConfigDouble(self.config))
        optimizer, unused = benefit.build(actor)
        self.assertIsNone(actor.automation_context)
        self.assertIsNone(actor.begin_solver_binding(optimizer))
        self.assertIsNone(actor.verify_solver_binding(optimizer))
        current = optimizer._curr_placement
        proof = actor.reserve_proof(Plan(id=0), current, current)
        self.assertIsNone(proof.automation_qualification_sha256)
        xml = OptimizerSerializer(0).render(Plan(id=0, admission_proof=proof))
        self.assertEqual([child.tag for child in ET.fromstring(xml).find("ADMISSION_PROOF")],
                         ["INPUT", "PROTECTION", "OUTCOME_SHA256", "STEPS"])
        self.assertEqual(XmlParser().from_string(xml, Plan).admission_proof, proof)
        with self.assertRaisesRegex(ValueError, "Unexpected production startup"):
            actor.reserve_proof(Plan(id=0), current, current, startup_guard=self.startup)

    def test_repeated_begin_and_replaced_optimizer_do_not_reset_original_guard(self):
        self.actor.begin_solver_binding(self.optimizer)
        with self.assertRaisesRegex(ValueError, "already started"):
            self.actor.begin_solver_binding(self.optimizer)
        with self.assertRaisesRegex(ValueError, "another optimizer"):
            self.actor.verify_solver_binding(types.SimpleNamespace(_solver=self.optimizer._solver))


if __name__ == "__main__":
    unittest.main()
