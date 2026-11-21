"""Private completion and publication ordering source regressions.

Native Store and recorder are real; proof values and entry control-flow doubles
are explicitly synthetic. Actual guard/CBC composition is qualified separately.
"""
import contextlib
import copy
import importlib.machinery
import importlib.util
import io
import json
import sys
import time
import types
import unittest
import xml.etree.ElementTree as ET
from unittest.mock import patch

from pulp import PULP_CBC_CMD
from lib import decision_evidence as evidence
import test_decision_evidence as fixture
from test_native_automation_context import context_fixture, context_element


class NativeFinalVerificationTests(unittest.TestCase):
    setUp = fixture.NativeDecisionEvidenceTests.setUp
    tearDown = fixture.NativeDecisionEvidenceTests.tearDown
    prepare = fixture.NativeDecisionEvidenceTests.prepare
    open = fixture.NativeDecisionEvidenceTests.open

    def native(self, context=True):
        config = b"OPTIMIZE: {}\n"
        path = self.base / ("config-" + str(self.count + 1))
        fixture.private_write(path, config)
        raw, cid = fixture.original_input()
        if context:
            root = ET.fromstring(raw)
            root.append(context_element(context_fixture(fixture.digest(config))))
            raw = ET.tostring(root)
        data, record, _ = self.prepare(raw, cid)
        return data, record, path

    def prepared(self, context=True):
        data, record, path = self.native(context)
        actor = self.open(data)
        actor.load_config(str(path))
        actor.before_solve(types.SimpleNamespace(_solver=PULP_CBC_CMD(msg=False)),
                           {"decision_unix_seconds": int(time.time())}, str(fixture.SOURCE / "optimize"))
        actor.after_solve("\nOPTIMAL\nSynthetic source report", {}, {})
        return actor, record

    def metadata(self, actor):
        # Deliberate source-only values; this method grants no release identity.
        context = context_fixture(fixture.digest(b"OPTIMIZE: {}\n"))
        native = {key: actor.metadata[key] for key in
                  ("nonce", "epoch", "input_sha256", "instance", "mode", "resource_id")}
        return {"startup": {"qualification_sha256": context["qualification_sha256"],
                "runtime_manifest_sha256": context["runtime_manifest_sha256"],
                "input_sha256": native["input_sha256"], "import_inventory_sha256": "7" * 64,
                "observed_modules": 10, "observed_files": 10, "fileless_runtime_observations": [],
                "scope": "Synthetic source-only completion fixture"},
                "solver": {"schema": "one-drs-runtime-solver-proof/v1",
                "automation_qualification_sha256": context["qualification_sha256"],
                "runtime_manifest_sha256": context["runtime_manifest_sha256"],
                "config_sha256": context["config_sha256"], "python_expected_binding_sha256": "8" * 64,
                "admission_input": native, "solver_class": "source.fixture",
                "selection": {"fixture_values": ["original"]}, "solver_identity": {"fixture": True},
                "producer_file_identities": {}, "solver_binding_verified": True,
                "full_runtime_verified": False, "solver_execution_claimed": False,
                "production_authorization_claimed": False}}

    def test_completion_detaches_nested_observations_before_write(self):
        actor, record = self.prepared()
        metadata = self.metadata(actor)
        expected = copy.deepcopy(metadata)
        original_write = actor._write
        def change_caller_after_validation(name, data):
            if name == "result.xml":
                metadata["solver"]["selection"]["fixture_values"][0] = "MUTATED"
                metadata["startup"]["input_sha256"] = "0" * 64
            original_write(name, data)
        try:
            with patch.object(actor, "_write", side_effect=change_caller_after_validation):
                actor.complete("<PLAN/>", native_automation_verification=metadata)
            retained = json.loads((record / "complete.json").read_bytes())
            proof = retained["native_automation_verification"]
            self.assertEqual(proof["startup"], expected["startup"])
            self.assertEqual(proof["solver"], expected["solver"])
            self.assertEqual(proof["measurement_stage"], "AFTER_SOLVE_BEFORE_RESULT_PREPARED")
            for key in ("stdout_publication_claimed", "native_acceptance_claimed", "production_authorization_claimed"):
                self.assertIs(proof[key], False)
            before = {p.name: fixture.digest(p.read_bytes()) for p in record.iterdir()}
            actor.fail(RuntimeError("late private failure must not rewrite sealed observation"))
            self.assertEqual(before, {p.name: fixture.digest(p.read_bytes()) for p in record.iterdir()})
        finally:
            actor.close()

    def test_legacy_completion_retains_exact_absent_optional_shape(self):
        actor, record = self.prepared(context=False)
        try:
            actor.complete("<PLAN/>")
            value = json.loads((record / "complete.json").read_bytes())
            self.assertNotIn("native_automation_verification", value)
            self.assertEqual(value["state"], "RESULT_PREPARED")
        finally:
            actor.close()

    def test_missing_final_verification_refuses_production_context(self):
        actor, record = self.prepared()
        try:
            with self.assertRaises(evidence.EvidenceError):
                actor.complete("<PLAN/>")
            self.assertFalse((record / "result.xml").exists())
            self.assertFalse((record / "complete.json").exists())
        finally:
            actor.close()

    def test_failed_context_decision_never_claims_final_verification(self):
        data, record, _ = self.native()
        actor = self.open(data)
        try:
            actor.fail(RuntimeError("controlled source fixture failure"))
            value = json.loads((record / "complete.json").read_bytes())
            self.assertEqual(value["state"], "FAILED")
            self.assertNotIn("native_automation_verification", value)
        finally:
            actor.close()

    def test_wrong_scope_and_authority_claims_refuse_before_result_write(self):
        changes = (lambda x: x["startup"].update(input_sha256="0"*64),
                   lambda x: x["solver"]["admission_input"].update(instance="0"*64),
                   lambda x: x["solver"].update(config_sha256="0"*64),
                   lambda x: x["solver"].update(production_authorization_claimed=True),
                   lambda x: x["startup"].update(unapproved="extra"))
        for index, change in enumerate(changes):
            with self.subTest(index=index):
                actor, record = self.prepared()
                try:
                    metadata = self.metadata(actor)
                    change(metadata)
                    with self.assertRaises(evidence.EvidenceError):
                        actor.complete("<PLAN/>", native_automation_verification=metadata)
                    self.assertFalse((record / "result.xml").exists())
                    self.assertFalse((record / "complete.json").exists())
                finally:
                    actor.close()

    def test_capability_objects_and_excessive_metadata_are_refused(self):
        deep = "leaf"
        for _ in range(13):
            deep = [deep]
        for name, value in (("capability", lambda: None), ("string", "x"*4097),
                            ("depth", deep), ("integer", 1 << 100), ("array", [0]*1025)):
            with self.subTest(name=name):
                actor, record = self.prepared()
                try:
                    metadata = self.metadata(actor)
                    metadata["solver"]["selection"] = value
                    with self.assertRaises(evidence.EvidenceError):
                        actor.complete("<PLAN/>", native_automation_verification=metadata)
                    self.assertFalse((record / "result.xml").exists())
                    self.assertFalse((record / "complete.json").exists())
                finally:
                    actor.close()

    def test_optional_metadata_cannot_be_attached_to_legacy_original_input(self):
        actor, record = self.prepared(context=False)
        try:
            with self.assertRaises(evidence.EvidenceError):
                actor.complete("<PLAN/>", native_automation_verification=self.metadata(actor))
            self.assertFalse((record / "result.xml").exists())
        finally:
            actor.close()

    def test_final_refusal_emits_only_correlated_error_and_keeps_prepared_custody(self):
        for boundary in ("startup_exception", "solver_changed_observation"):
            with self.subTest(boundary=boundary):
                data, record, path = self.native()
                real_actor = evidence.DecisionEvidence
                actors = []
                owner = self
                def create_actor(raw):
                    actor = real_actor(raw, root=str(self.root))
                    actors.append(actor)
                    return actor
                class GuardDouble:
                    def __init__(self, *unused):
                        pass
                    def verify_imports(self):
                        if actors[0].completed and boundary == "startup_exception":
                            raise ValueError("PRIVATE-FINAL-STARTUP-SENTINEL")
                        return owner.metadata(actors[0])["startup"]
                class ParserDouble:
                    def __init__(self, stdin_data, mode, decision_evidence):
                        decision_evidence.load_config(str(path))
                        self.plan_id, self.plan_template_sha256, self.plan_eligibility = 7, fixture.POLICY, None
                        self.decision_trace = {"decision_unix_seconds": int(time.time())}
                    def build_optimizer(self):
                        return types.SimpleNamespace(_solver=PULP_CBC_CMD(msg=False), _curr_placement={},
                            _opt_placement={}, map=lambda: None, report=lambda: "\nOPTIMAL\nsource fixture")
                    def begin_solver_binding(self, optimizer):
                        pass
                    def verify_solver_binding(self, optimizer):
                        value = owner.metadata(actors[0])["solver"]
                        if actors[0].completed and boundary == "solver_changed_observation":
                            value["python_expected_binding_sha256"] = "0" * 64
                        return value
                    def reserve_proof(self, *args, **kwargs):
                        return None
                    def log_general(self, *args):
                        pass
                class SerializerDouble:
                    def __init__(self, *args):
                        pass
                    def build_optimizer_output(self, **kwargs):
                        return types.SimpleNamespace(admission_proof=None), []
                    def render(self, output):
                        return "<PLAN><ID>7</ID></PLAN>"
                loader = importlib.machinery.SourceFileLoader("source_final_boundary_entry", str(fixture.SOURCE/"optimize"))
                spec = importlib.util.spec_from_loader(loader.name, loader)
                entry = importlib.util.module_from_spec(spec)
                loader.exec_module(entry)
                output = io.StringIO()
                with patch.dict(sys.modules, {"native_automation_startup": types.SimpleNamespace(NativeStartupGuard=GuardDouble)}), \
                        patch.object(entry, "OptimizerParser", ParserDouble), \
                        patch.object(entry, "OptimizerSerializer", SerializerDouble), \
                        patch.object(evidence, "DecisionEvidence", side_effect=create_actor), \
                        contextlib.redirect_stdout(output):
                    self.assertEqual(entry.run(data), 0)
                result = ET.fromstring(output.getvalue())
                self.assertEqual(result.findtext("REQUEST_NONCE"), fixture.REQUEST)
                self.assertEqual(result.findtext("REQUEST_ERROR"), "Native optimizer failed")
                self.assertIsNone(result.find("ADMISSION_PROOF"))
                self.assertEqual(result.findall("ACTION"), [])
                self.assertNotIn("PRIVATE-FINAL", output.getvalue())
                completion = json.loads((record/"complete.json").read_bytes())
                self.assertEqual(completion["state"], "RESULT_PREPARED")
                proof = completion["native_automation_verification"]
                self.assertFalse(proof["stdout_publication_claimed"])
                self.assertFalse(proof["native_acceptance_claimed"])
                self.assertFalse((record/"failure.json").exists())
                self.assertEqual((record/"result.xml").read_text(), "<PLAN><ID>7</ID></PLAN>")


if __name__ == "__main__":
    unittest.main()
