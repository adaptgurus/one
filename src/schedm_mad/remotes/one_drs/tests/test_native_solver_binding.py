"""Source regressions only; fabricated admission/qualification IDs grant no credit.

The positive replay uses retained installed YAML and the actual captured PuLP
class/CBC file. These tests do not solve an LP or execute the CBC binary. The
future parser trace and native expectation are explicitly synthetic fixtures.
"""
import copy
from dataclasses import FrozenInstanceError
import hashlib
import json
import os
from pathlib import Path
import stat
import sys
import tempfile
import types
import unittest
from unittest.mock import patch

import yaml
from pulp import COIN_CMD, COINMP_DLL, PULP_CBC_CMD
from lib import decision_evidence as recorder
from lib.models.admission import AdmissionInput
from lib.optimizer_parser import OptimizerParser
from lib import native_solver_binding as binding


def digest(data):
    return hashlib.sha256(data).hexdigest()


def admission():
    return AdmissionInput("1" * 64, "2" * 64, "3" * 64, "4" * 64, "OPTIMIZE", 100)


def fixture_config(path=None):
    path = binding._CBC_TEMPLATE if path is None else path
    return ('DEFAULT_SCHED:\n  SOLVER: "CBC"\n  SOLVER_PATH: ' + json.dumps(path) + '\n').encode()


def selection(config, **changes):
    parsed = yaml.safe_load(config)
    row = parsed.get("DEFAULT_SCHED", {}) if type(parsed) is dict else {}
    if type(row) is not dict:
        row = {}
    value = {"config_sha256": digest(config), "configured_name": row.get("SOLVER"),
             "configured_path": row.get("SOLVER_PATH"), "effective_name": "CBC",
             "resolved_path": binding._CBC_PATH, "architecture": "x86_64", "fallback_used": False}
    value.update(changes)
    return {"mode": "OPTIMIZE", "solver_selection": value}


def expected(config):
    path = Path(binding._CBC_PATH)
    value = path.stat()
    return {"version": 1, "profile": "EL9_PY312_V1", "qualification_sha256": "5" * 64,
            "runtime_manifest_sha256": "6" * 64, "config_sha256": digest(config),
            "solver": {"path": str(path), "type": "FILE", "sha256": digest(path.read_bytes()),
                       "mode": stat.S_IMODE(value.st_mode), "uid": value.st_uid,
                       "gid": value.st_gid, "links": value.st_nlink}}


class SolverBindingTests(unittest.TestCase):
    def setUp(self):
        self.config = fixture_config()
        self.trace = selection(self.config)
        self.expected = expected(self.config)
        self.native = admission()
        self.solver = COIN_CMD(msg=False, timeLimit=60, path=binding._CBC_PATH)

    def capture(self):
        return binding.capture(self.expected, self.trace, self.solver, self.config, self.native)

    def verify(self, guard):
        return guard.verify_unchanged(self.trace, self.solver, self.config, self.native)

    def test_retained_installed_yaml_selects_actual_coin_cmd(self):
        path = Path(os.environ["ONEDRS_SOLVER_CONFIG_FIXTURE"])
        original = path.read_bytes()
        self.assertEqual(digest(original), "3a304168dd0f9503344ca2e69ec98a8758ecc172d80fbf5b1f6d7d1a7d79adf3")
        with patch.object(OptimizerParser, "CONFIG_FILE_PATH", str(path)):
            actual = OptimizerParser._load_config("optimize")["SOLVER"]
        self.assertIs(type(actual), COIN_CMD)
        self.assertEqual(actual.path, binding._CBC_PATH)
        guard = binding.capture(expected(original), selection(original), actual, original, self.native)
        proof = guard.verify_unchanged(selection(original), actual, original, self.native)
        self.assertEqual(proof["solver_identity"]["binary"]["sha256"],
                         "2e17077752aa52b06385ad248c9e90bb4f1ce34038c34c94e1012ca6adea5cc7")
        self.assertTrue(proof["solver_binding_verified"])
        self.assertFalse(proof["full_runtime_verified"])
        self.assertFalse(proof["solver_execution_claimed"])
        self.assertFalse(proof["production_authorization_claimed"])

    def test_both_explicit_supported_path_spellings(self):
        for path in (binding._CBC_PATH, binding._CBC_TEMPLATE):
            with self.subTest(path=path):
                self.config = fixture_config(path)
                self.expected = expected(self.config)
                self.trace = selection(self.config)
                guard = self.capture()
                proof = self.verify(guard)
                self.assertEqual(proof, self.verify(guard))
                self.assertEqual(proof["automation_qualification_sha256"], "5" * 64)
                self.assertEqual(proof["admission_input"]["nonce"], self.native.nonce)

    def test_legacy_fallback_cannot_launder_missing_or_other_selection(self):
        cases = [b"{}", b"DEFAULT_SCHED: null", b"DEFAULT_SCHED: {}",
                 b"DEFAULT_SCHED: {SOLVER: CBC}",
                 fixture_config().replace(b'"CBC"', b'"UNKNOWN"'),
                 fixture_config().replace(b'"CBC"', b'"GLPK"'),
                 fixture_config().replace(b'"CBC"', b'"COINMP"'),
                 fixture_config().replace(b'"CBC"', b'"cbc"'),
                 fixture_config().replace(b'"CBC"', b'null')]
        for config in cases:
            with self.subTest(config=config):
                with self.assertRaises(binding.SolverBindingError):
                    binding.capture(expected(config), selection(config), self.solver, config, self.native)

    def test_missing_or_mutated_parser_selection_refuses(self):
        for field in sorted(binding._SELECTION_FIELDS):
            with self.subTest(missing=field):
                trace = copy.deepcopy(self.trace)
                del trace["solver_selection"][field]
                with self.assertRaises(binding.SolverBindingError):
                    binding.capture(self.expected, trace, self.solver, self.config, self.native)
        for field, value in [("fallback_used", True), ("fallback_used", None), ("fallback_used", 0),
                             ("effective_name", "GLPK"), ("config_sha256", "f" * 64),
                             ("architecture", "unknown"), ("resolved_path", "/bin/true")]:
            with self.subTest(field=field, value=value):
                trace = selection(self.config, **{field: value})
                with self.assertRaises(binding.SolverBindingError):
                    binding.capture(self.expected, trace, self.solver, self.config, self.native)

    def test_unknown_actual_architecture_never_uses_i64_fallback(self):
        with patch.object(binding.platform, "machine", return_value="unsupported"):
            with self.assertRaisesRegex(binding.SolverBindingError, "ARCHITECTURE"):
                self.capture()

    def test_relative_alias_and_arbitrary_configured_paths_refuse(self):
        for path in ("cbc", "/bin/true", binding._CBC_PATH + "/../cbc",
                     binding._CBC_PATH.replace("/linux/", "/linux//"), ""):
            with self.subTest(path=path):
                config = fixture_config(path)
                with self.assertRaises(binding.SolverBindingError):
                    binding.capture(expected(config), selection(config), self.solver, config, self.native)

    def test_expected_manifest_cannot_choose_another_solver(self):
        for field, value in [("path", "/bin/true"), ("sha256", "f" * 64), ("type", "DIRECTORY"),
                             ("mode", True), ("uid", None), ("links", 0), ("gid", -1)]:
            with self.subTest(field=field):
                row = copy.deepcopy(self.expected)
                row["solver"][field] = value
                with self.assertRaises(binding.SolverBindingError):
                    binding.capture(row, self.trace, self.solver, self.config, self.native)
        for field, value in [("version", True), ("profile", "OTHER"),
                             ("config_sha256", "f" * 64), ("runtime_manifest_sha256", None)]:
            with self.subTest(field=field):
                row = copy.deepcopy(self.expected)
                row[field] = value
                with self.assertRaises(binding.SolverBindingError):
                    binding.capture(row, self.trace, self.solver, self.config, self.native)

    def test_actual_class_is_coin_cmd_not_subclass_or_same_name(self):
        class Derived(COIN_CMD):
            pass
        spoof = type("COIN_CMD", (), {"__module__": "pulp.apis.coin_api"})()
        # Constructing these empty objects performs no DLL load or solver call.
        candidates = [Derived(path=binding._CBC_PATH), spoof,
                      object.__new__(PULP_CBC_CMD), object.__new__(COINMP_DLL)]
        for candidate in candidates:
            candidate.path = binding._CBC_PATH
            with self.subTest(kind=type(candidate).__name__):
                with self.assertRaisesRegex(binding.SolverBindingError, "ACTUAL_COIN_CMD"):
                    binding.capture(self.expected, self.trace, candidate, self.config, self.native)

    def test_actual_solver_path_and_object_are_bound(self):
        guard = self.capture()
        other = COIN_CMD(msg=False, timeLimit=60, path=binding._CBC_PATH)
        with self.assertRaisesRegex(binding.SolverBindingError, "OBJECT_REPLACED"):
            guard.verify_unchanged(self.trace, other, self.config, self.native)
        self.solver.path = "/bin/true"
        with self.assertRaisesRegex(binding.SolverBindingError, "ACTUAL_FIXED"):
            self.verify(guard)

    def test_missing_or_changed_existing_admission_identity_refuses(self):
        for value in (None, vars(self.native), types.SimpleNamespace(**vars(self.native))):
            with self.subTest(type=type(value).__name__):
                with self.assertRaises(binding.SolverBindingError):
                    binding.capture(self.expected, self.trace, self.solver, self.config, value)
        guard = self.capture()
        for field, value in [("nonce", "a" * 64), ("input_sha256", "b" * 64),
                             ("resource_id", 101), ("mode", "PLACE")]:
            with self.subTest(field=field):
                changed = copy.deepcopy(self.native)
                setattr(changed, field, value)
                with self.assertRaises(binding.SolverBindingError):
                    guard.verify_unchanged(self.trace, self.solver, self.config, changed)

    def test_immutable_custody_is_not_aliased_to_inputs_or_returned_proof(self):
        guard = self.capture()
        self.expected["qualification_sha256"] = "a" * 64
        self.expected["solver"]["sha256"] = "b" * 64
        proof = self.verify(guard)
        proof["admission_input"]["nonce"] = "c" * 64
        proof["solver_identity"]["binary"]["sha256"] = "d" * 64
        proof["selection"]["effective_name"] = "GLPK"
        fresh = self.verify(guard)
        self.assertEqual(fresh["automation_qualification_sha256"], "5" * 64)
        self.assertEqual(fresh["admission_input"]["nonce"], "1" * 64)
        self.assertEqual(fresh["selection"]["effective_name"], "CBC")
        with self.assertRaises(FrozenInstanceError):
            guard._expected = b"{}"

    def test_changed_original_yaml_and_trace_do_not_rebind_guard(self):
        guard = self.capture()
        changed = self.config + b"# different original bytes\n"
        with self.assertRaises(binding.SolverBindingError):
            guard.verify_unchanged(selection(changed), self.solver, changed, self.native)
        self.trace["solver_selection"]["configured_path"] = binding._CBC_PATH
        with self.assertRaises(binding.SolverBindingError):
            self.verify(guard)

    def test_shadowed_producer_import_refuses(self):
        guard = self.capture()
        for name in ("pulp.apis.coin_api", "yaml"):
            with self.subTest(module=name):
                module = sys.modules[name]
                with patch.object(module, "__file__", "/tmp/unqualified-source.py"):
                    with self.assertRaisesRegex(binding.SolverBindingError, "IMPORT_PATH"):
                        self.verify(guard)

    def test_recorder_must_observe_an_executable_solver(self):
        observed = recorder._solver_identity(self.solver)
        observed["kind"] = "loaded-library"
        with patch.object(recorder, "_solver_identity", return_value=observed):
            with self.assertRaisesRegex(binding.SolverBindingError, "COMMAND_SOLVER"):
                self.capture()


class SyntheticFileCustodyTests(unittest.TestCase):
    """Mutate private test files only; no captured or installed binary is edited."""
    def setUp(self):
        # The real custody guard rejects writable ancestors, including /tmp.
        # Keep these synthetic files below the protected source-test tree.
        self.directory = tempfile.TemporaryDirectory(
            prefix="synthetic-solver-", dir=Path(__file__).resolve().parent)
        self.root = Path(self.directory.name)
        self.path = self.root / "cbc"
        self.path.write_bytes(b"SYNTHETIC_TEST_ONLY_NEVER_EXECUTED\n")
        self.path.chmod(0o750)
        self.patched = patch.object(binding, "_CBC_PATH", str(self.path))
        self.patched.start()
        self.config = fixture_config(str(self.path))
        self.trace = selection(self.config)
        self.expected = expected(self.config)
        self.native = admission()
        self.solver = COIN_CMD(msg=False, timeLimit=60, path=str(self.path))

    def tearDown(self):
        self.patched.stop()
        self.directory.cleanup()

    def capture(self):
        return binding.capture(self.expected, self.trace, self.solver, self.config, self.native)

    def verify(self, guard):
        return guard.verify_unchanged(self.trace, self.solver, self.config, self.native)

    def test_changed_bytes_refuse(self):
        guard = self.capture()
        self.path.write_bytes(b"SYNTHETIC_REPLACEMENT_NEVER_EXECUTED\n")
        with self.assertRaises(binding.SolverBindingError):
            self.verify(guard)

    def test_same_bytes_inode_replacement_refuses(self):
        guard = self.capture()
        replacement = self.root / "replacement"
        replacement.write_bytes(self.path.read_bytes())
        replacement.chmod(0o750)
        replacement.replace(self.path)
        with self.assertRaisesRegex(binding.SolverBindingError, "BINDING_CHANGED"):
            self.verify(guard)

    def test_mode_or_hardlink_membership_changes_refuse(self):
        guard = self.capture()
        self.path.chmod(0o700)
        with self.assertRaises(binding.SolverBindingError):
            self.verify(guard)
        self.path.chmod(0o750)
        os.link(self.path, self.root / "extra-alias")
        with self.assertRaises(binding.SolverBindingError):
            self.verify(guard)

    def test_symlink_and_group_writable_binary_refuse(self):
        target = self.root / "target"
        self.path.rename(target)
        self.path.symlink_to(target)
        with self.assertRaises(binding.SolverBindingError):
            self.capture()
        self.path.unlink()
        target.rename(self.path)
        self.path.chmod(0o770)
        with self.assertRaises(binding.SolverBindingError):
            self.capture()

    def test_ancestor_symlink_and_write_permission_refuse(self):
        actual = self.root / "actual"
        actual.mkdir()
        child = actual / "cbc"
        self.path.rename(child)
        alias = self.root / "alias"
        alias.symlink_to(actual, target_is_directory=True)
        for selected, writable in ((alias / "cbc", False), (child, True)):
            with self.subTest(writable=writable):
                if writable:
                    actual.chmod(0o770)
                with patch.object(binding, "_CBC_PATH", str(selected)):
                    config = fixture_config(str(selected))
                    solver = COIN_CMD(path=str(selected))
                    with self.assertRaises(binding.SolverBindingError):
                        binding.capture(expected(config), selection(config), solver, config, self.native)

    def test_change_during_recorder_read_refuses(self):
        original = recorder._solver_identity
        def changing(solver):
            value = original(solver)
            self.path.write_bytes(self.path.read_bytes() + b"changed\n")
            return value
        with patch.object(recorder, "_solver_identity", side_effect=changing):
            with self.assertRaisesRegex(binding.SolverBindingError, "CHANGED_DURING_READ"):
                self.capture()


if __name__ == "__main__":
    unittest.main()
