"""Private source-only native/optimizer custody qualification; no provider I/O."""
from __future__ import annotations

import contextlib
import base64
import ctypes
import functools
import hashlib
import importlib.machinery
import importlib.util
import io
import json
import os
from pathlib import Path
import signal
import stat
import subprocess
import sys
import tempfile
import time
from types import ModuleType, SimpleNamespace
import unittest
from unittest.mock import patch
import xml.etree.ElementTree as ET

from lib import decision_evidence as evidence
from lib.optimizer_parser import OptimizerParser
from pulp import PULP_CBC_CMD


SOURCE = Path(__file__).resolve().parents[1]
REPO = Path(__file__).resolve().parents[5]
NATIVE_FIXTURE = REPO / "evidence/onedrs-native-reserve-admission-20261120/before-drift-native-input.xml"
REQUEST = "a" * 64
POLICY = "b" * 64


def digest(value):
    return hashlib.sha256(value).hexdigest()


def private_write(path, data):
    with open(path, "xb") as file:
        os.fchmod(file.fileno(), 0o600)
        file.write(data)


def original_input(native=False, no_migrations=False):
    if native:
        root = ET.fromstring(NATIVE_FIXTURE.read_bytes())
        cluster = root.find("CLUSTER_POOL/CLUSTER")
        cid = int(cluster.findtext("ID"))
        # Explicit synthetic unprotected source-test policy. This record never
        # enters a daemon or receives native publication/production credit.
        vector = cluster.find("TEMPLATE/ONE_DRS")
        if vector is None:
            vector = ET.SubElement(cluster.find("TEMPLATE"), "ONE_DRS")
        for child in list(vector):
            if child.tag in {"ENABLED", "MIGRATION_THRESHOLD", "HOST_MIGRATION_THRESHOLD", "DS_MIGRATION_THRESHOLD"}:
                vector.remove(child)
        ET.SubElement(vector, "ENABLED").text = "NO"
        if no_migrations:
            for name in ("MIGRATION_THRESHOLD", "HOST_MIGRATION_THRESHOLD", "DS_MIGRATION_THRESHOLD"):
                ET.SubElement(vector, name).text = "0"
    else:
        root = ET.Element("SCHEDULER_DRIVER_ACTION")
        cluster = ET.SubElement(ET.SubElement(root, "CLUSTER_POOL"), "CLUSTER")
        ET.SubElement(cluster, "ID").text = "7"
        cid = 7
        ET.SubElement(ET.SubElement(cluster, "TEMPLATE"), "ONE_DRS")
    for name in ("ONE_DRS_ADMISSION", "ONE_DRS_REQUEST", "ONE_DRS_CONTEXT"):
        for node in list(root.findall(name)):
            root.remove(node)
    node = cluster.find("TEMPLATE_SHA256")
    if node is None:
        node = ET.SubElement(cluster, "TEMPLATE_SHA256")
    node.text = POLICY
    context = ET.SubElement(root, "ONE_DRS_CONTEXT")
    ET.SubElement(context, "RECOVERY_ONLY").text = "0"
    ET.SubElement(context, "BACKGROUND_VMS")
    request = ET.SubElement(root, "ONE_DRS_REQUEST")
    for name, value in (("NONCE", REQUEST), ("CLUSTER_ID", str(cid)), ("TEMPLATE_SHA256", POLICY)):
        ET.SubElement(request, name).text = value
    return ET.tostring(root), cid


def wire(original, nonce, cid):
    fields = (("NONCE", nonce), ("EPOCH", "2" * 64), ("INPUT_SHA256", digest(original)),
              ("INSTANCE", "4" * 64), ("MODE", "OPTIMIZE"), ("RESOURCE_ID", str(cid)))
    # Match native InputBinding::to_xml / one_util::escape_xml exactly.
    token = "<ONE_DRS_ADMISSION>" + "".join("<" + k + "><![CDATA[" + v + "]]></" + k + ">" for k, v in fields) + "</ONE_DRS_ADMISSION>"
    position = original.rfind(b"</SCHEDULER_DRIVER_ACTION>")
    return original[:position] + token.encode() + original[position:]


CHILD = r'''
import functools,importlib.machinery,importlib.util,json,pathlib,sys
from unittest.mock import patch
source,store,input_file,config_file = sys.argv[1:]
sys.path.insert(0,source)
loader=importlib.machinery.SourceFileLoader("quality_actual_optimize",str(pathlib.Path(source)/"optimize"))
spec=importlib.util.spec_from_loader(loader.name,loader)
entry=importlib.util.module_from_spec(spec);loader.exec_module(entry)
if "lib.reserve_outcome" in sys.modules:
    raise RuntimeError("fresh process unexpectedly preloaded reserve_outcome")
from lib.optimizer_parser import OptimizerParser
OptimizerParser.CONFIG_FILE_PATH=config_file
try:
    from lib import decision_evidence
except ImportError:
    # The baseline has no recorder. This preserves its actual producer path.
    raise SystemExit(entry.run(pathlib.Path(input_file).read_bytes()))
real=decision_evidence.DecisionEvidence
with patch.object(decision_evidence,"DecisionEvidence",functools.partial(real,root=store)):
    raise SystemExit(entry.run(pathlib.Path(input_file).read_bytes()))
'''


class NativeDecisionEvidenceTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="quality-test-", dir=Path(__file__).resolve().parent)
        self.base = Path(self.temporary.name)
        self.root = self.base / "store"
        self.root.mkdir(mode=0o700)
        self.helper = os.environ.get("ONEDRS_QUALITY_TEST_HELPER", "")
        if not self.helper or not Path(self.helper).is_file():
            self.fail("real native quality fixture binary is required; this is not a skipped gate")
        self.count = 0

    def tearDown(self):
        self.temporary.cleanup()

    def prepare(self, original=None, cid=7, nonce=None):
        self.count += 1
        nonce = nonce or format(self.count, "064x")
        if original is None:
            original, cid = original_input()
        path = self.base / ("original-" + str(self.count))
        private_write(path, original)
        command = [self.helper, str(self.root), str(path), nonce, REQUEST, POLICY, str(cid)]
        result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertEqual(result.stdout.decode().strip(), digest(original))
        return wire(original, nonce, cid), self.root / nonce, command

    def open(self, data):
        return evidence.DecisionEvidence(data, root=str(self.root))

    def config(self):
        solver = PULP_CBC_CMD(msg=False).path
        config = ("DEFAULT_SCHED:\n  SOLVER: CBC\n  SOLVER_PATH: " + json.dumps(solver) +
                  "\nOPTIMIZE:\n  POLICY: BALANCE\n  MIGRATION_THRESHOLD: 2\n"
                  "  HOST_MIGRATION_THRESHOLD: 2\n  DS_MIGRATION_THRESHOLD: 0\n"
                  "  MIGRATION_COOLDOWN_SECONDS: 0\n  WEIGHTS:\n    CPU_USAGE: 1\n").encode()
        path = self.base / "one_drs.conf"
        private_write(path, config)
        return path, config

    def test_native_prebinding_bytes_and_identity_are_retained(self):
        data, record, _ = self.prepare()
        original = (record / "input.bin").read_bytes()
        meta = json.loads((record / "input.json").read_bytes())
        self.assertEqual(meta["input_sha256"], digest(original))
        self.assertEqual(meta["request_nonce"], REQUEST)
        self.assertEqual(meta["template_sha256"], POLICY)
        self.assertEqual(meta["instance"], "4" * 64)
        self.assertEqual(meta["member_machine_id"], evidence._member_identity()["machine_id"])
        self.assertEqual((record / "input.complete").read_text().strip(), digest((record / "input.json").read_bytes()))
        before = {p.name: digest(p.read_bytes()) for p in record.iterdir()}
        actor = self.open(data)
        try:
            self.assertTrue(actor.claimed)
        finally:
            actor.close()
        for name, sha in before.items():
            self.assertEqual(digest((record / name).read_bytes()), sha)
        for path in record.iterdir():
            self.assertEqual(stat.S_IMODE(path.stat().st_mode), 0o600)

    def test_native_duplicate_nonce_never_overwrites_original(self):
        _, record, command = self.prepare()
        before = {p.name: digest(p.read_bytes()) for p in record.iterdir()}
        repeated = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
        self.assertEqual(repeated.returncode, 1)
        self.assertEqual(before, {p.name: digest(p.read_bytes()) for p in record.iterdir()})

    def test_claim_is_once_only_even_after_clean_process_exit(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        actor.close()
        with self.assertRaises((OSError, evidence.EvidenceError)):
            self.open(data)
        self.assertFalse((record / "complete.json").exists())

    def test_native_rejects_unsafe_root_and_symlink(self):
        original, cid = original_input()
        path = self.base / "unsafe-original"
        private_write(path, original)
        for mode in (0o750, 0o770, 0o777):
            self.root.chmod(mode)
            result = subprocess.run([self.helper, str(self.root), str(path), "c"*64, REQUEST, POLICY, str(cid)],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
            self.assertEqual(result.returncode, 1)
        self.root.chmod(0o700)
        alias = self.base / "alias"
        alias.symlink_to(self.root, target_is_directory=True)
        result = subprocess.run([self.helper, str(alias), str(path), "c"*64, REQUEST, POLICY, str(cid)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
        self.assertEqual(result.returncode, 1)

    def test_native_member_disk_budget_uses_retained_bytes(self):
        # Sparse owned fixtures exercise accounting without consuming 512 MiB.
        for number in range(33):
            folder = self.root / format(number + 100, "064x")
            folder.mkdir(mode=0o700)
            path = folder / "input.bin"
            private_write(path, b"")
            with path.open("r+b") as file:
                file.truncate(16 * 1024 * 1024)
        original, cid = original_input()
        path = self.base / "full-original"
        private_write(path, original)
        result = subprocess.run([self.helper, str(self.root), str(path), "c"*64, REQUEST, POLICY, str(cid)],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10)
        self.assertEqual(result.returncode, 1)
        self.assertFalse((self.root / ("c"*64)).exists())

    def test_mutated_wire_cannot_borrow_native_input(self):
        data, record, _ = self.prepare()
        for mutation in (data + b"\n", data.replace(b"<ID>7</ID>", b"<ID>8</ID>"),
                         data.replace(b"<EPOCH><![CDATA[" + b"2"*64, b"<EPOCH><![CDATA[" + b"3"*64)):
            self.assertNotEqual(mutation, data, "each mutation must change the received wire")
            with self.subTest(digest=digest(mutation)), self.assertRaises(evidence.EvidenceError):
                self.open(mutation)
        self.assertFalse((record / "optimizer.claim").exists())

    def test_foreign_member_and_reboot_records_are_refused(self):
        for field, value in (("member_machine_id", "f"*32),
                             ("member_boot_id", "ffffffff-ffff-ffff-ffff-ffffffffffff")):
            data, record, _ = self.prepare()
            meta = json.loads((record / "input.json").read_bytes())
            meta[field] = value
            raw = evidence._json(meta)
            (record / "input.json").write_bytes(raw)
            (record / "input.complete").write_text(digest(raw) + "\n")
            with self.subTest(field=field), self.assertRaises(evidence.EvidenceError):
                self.open(data)
            self.assertFalse((record / "optimizer.claim").exists())

    def test_hardlinked_input_and_symlinked_record_are_refused(self):
        data, record, _ = self.prepare()
        os.link(record / "input.bin", self.base / "foreign-link")
        with self.assertRaises(evidence.EvidenceError):
            self.open(data)
        (self.base / "foreign-link").unlink()
        moved = self.base / "moved"
        record.rename(moved)
        record.symlink_to(moved, target_is_directory=True)
        with self.assertRaises((OSError, evidence.EvidenceError)):
            self.open(data)

    def test_same_config_bytes_are_retained_and_parsed_once(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        path, raw = self.config()
        read = actor.load_config
        def replace_after_exact_read(name):
            retained = read(name)
            path.write_text("OPTIMIZE: {POLICY: PACK}\n")
            return retained
        try:
            with patch.object(OptimizerParser, "CONFIG_FILE_PATH", str(path)), \
                    patch.object(actor, "load_config", side_effect=replace_after_exact_read):
                config = OptimizerParser._load_config("optimize", actor)
            self.assertEqual(config["MODE"]["POLICY"], "BALANCE")
            self.assertEqual(digest((record / "config.bin").read_bytes()), digest(raw))
            actor.fail(ValueError("controlled clean solver failure"))
            final = json.loads((record / "complete.json").read_bytes())
            self.assertEqual(final["state"], "FAILED")
            self.assertFalse(final["native_acceptance_claimed"])
        finally:
            actor.close()

    def test_concurrent_optimizer_claim_has_exactly_one_winner(self):
        data, record, _ = self.prepare()
        path = self.base / "concurrent-wire"
        private_write(path, data)
        barrier = self.base / "go"
        script = r'''
import pathlib,sys,time
sys.path.insert(0,sys.argv[1])
from lib.decision_evidence import DecisionEvidence
deadline=time.monotonic()+5
while not pathlib.Path(sys.argv[4]).exists():
    if time.monotonic()>deadline: raise SystemExit(2)
    time.sleep(.005)
try:
    actor=DecisionEvidence(pathlib.Path(sys.argv[3]).read_bytes(),root=sys.argv[2])
except Exception:
    print("REFUSED",flush=True)
else:
    print("CLAIMED",flush=True);actor.close()
'''
        children = [subprocess.Popen([sys.executable, "-B", "-c", script, str(SOURCE), str(self.root), str(path), str(barrier)],
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for _ in range(2)]
        try:
            private_write(barrier, b"go")
            values = []
            for child in children:
                out, err = child.communicate(timeout=10)
                self.assertEqual(child.returncode, 0, err)
                values.append(out.strip())
            self.assertEqual(sorted(values), ["CLAIMED", "REFUSED"])
            self.assertTrue((record / "optimizer.claim").is_file())
            self.assertFalse((record / "complete.json").exists())
        finally:
            for child in children:
                if child.poll() is None:
                    child.kill(); child.communicate(timeout=10)

    def test_member_change_after_claim_cannot_complete(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        changed = dict(actor.optimizer_member, boot_id="ffffffff-ffff-ffff-ffff-ffffffffffff")
        try:
            with patch.object(evidence, "_member_identity", return_value=changed):
                with self.assertRaises(evidence.EvidenceError):
                    actor.fail(ValueError("controlled failure after member change"))
            self.assertFalse((record / "complete.json").exists())
        finally:
            actor.close()

    def test_loaded_solver_library_is_bound_to_actual_mapping(self):
        source = self.base / "coinmp.c"
        source.write_text('const char* CoinGetVersionStr(void) { return "source fixture"; }\n')
        library = self.base / "libquality-coinmp.so"
        build = subprocess.run(["gcc", "-shared", "-fPIC", str(source), "-o", str(library)],
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=20)
        self.assertEqual(build.returncode, 0, build.stderr.decode())
        solver = SimpleNamespace(lib=ctypes.CDLL(str(library)))
        identity = evidence._solver_identity(solver)
        self.assertEqual(identity["kind"], "loaded-library")
        self.assertEqual(identity["binary"]["sha256"], digest(library.read_bytes()))
        self.assertEqual(identity["binary"]["inode"], library.stat().st_ino)
        self.assertEqual(identity["symbol"], "CoinGetVersionStr")
        library.unlink()
        with self.assertRaises(evidence.EvidenceError):
            evidence._solver_identity(solver)

    def test_changed_imported_module_cannot_publish_result(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        config_path, _ = self.config()
        observed_path = self.base / "observed-module.py"
        private_write(observed_path, b"VALUE = 1\n")
        observed = ModuleType("lib.quality_test_observed")
        observed.__file__ = str(observed_path)
        try:
            with patch.dict(sys.modules, {observed.__name__: observed}):
                actor.load_config(str(config_path))
                actor.before_solve(SimpleNamespace(_solver=PULP_CBC_CMD(msg=False)),
                                   {"decision_unix_seconds": int(time.time())}, str(SOURCE / "optimize"))
                recorded = json.loads((record / "decision.json").read_bytes())
                self.assertIn("pulp.apis.coin_api", recorded["runtime"]["modules"])
                self.assertIn(observed.__name__, recorded["runtime"]["modules"])
                observed_path.write_text("VALUE = 2\n")
                with self.assertRaises(evidence.EvidenceError):
                    actor.after_solve("controlled solver report", {}, {})
                self.assertFalse((record / "result.xml").exists())
                self.assertFalse((record / "complete.json").exists())
        finally:
            actor.close()

    def test_imported_module_inventory_refuses_missing_files_and_overflow(self):
        missing = ModuleType("lib.quality_test_missing")
        with patch.dict(sys.modules, {missing.__name__: missing}), self.assertRaises(evidence.EvidenceError):
            evidence._module_identities()
        excess = {"lib.quality_test_overflow_" + str(index): missing for index in range(evidence.MAX_MODULES + 1)}
        with patch.dict(sys.modules, excess), self.assertRaises(evidence.EvidenceError):
            evidence._module_identities()

    def test_changed_loaded_python_image_cannot_publish_result(self):
        for phase in ("after_solve", "complete"):
            with self.subTest(phase=phase):
                data, record, _ = self.prepare()
                actor = self.open(data)
                path = self.base / ("runtime-config-" + phase)
                private_write(path, b"OPTIMIZE: {}\n")
                try:
                    actor.load_config(str(path))
                    actor.before_solve(SimpleNamespace(_solver=PULP_CBC_CMD(msg=False)),
                                       {"decision_unix_seconds": int(time.time())}, str(SOURCE / "optimize"))
                    if phase == "complete":
                        actor.after_solve("controlled private report", {}, {})
                    changed = dict(actor.python_runtime_image,
                                   binary=dict(actor.python_runtime_image["binary"], sha256="0" * 64))
                    with patch.object(evidence, "_python_runtime_identity", return_value=changed), \
                            self.assertRaises(evidence.EvidenceError):
                        if phase == "after_solve":
                            actor.after_solve("controlled private report", {}, {})
                        else:
                            actor.complete("<RESULT/>")
                    self.assertFalse((record / "result.xml").exists())
                    self.assertFalse((record / "complete.json").exists())
                finally:
                    actor.close()

    def test_missing_loaded_python_symbol_refuses_before_solve(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        path, _ = self.config()
        try:
            actor.load_config(str(path))
            with patch.object(evidence.ctypes, "pythonapi", SimpleNamespace(Py_GetVersion=None)), \
                    self.assertRaises(evidence.EvidenceError):
                actor.before_solve(SimpleNamespace(_solver=PULP_CBC_CMD(msg=False)),
                                   {"decision_unix_seconds": int(time.time())}, str(SOURCE / "optimize"))
            self.assertFalse((record / "decision.json").exists())
            self.assertFalse((record / "result.xml").exists())
            self.assertFalse((record / "complete.json").exists())
        finally:
            actor.close()

    def test_entrypoint_disables_import_cache_writes_without_launcher_flags(self):
        import pulp
        import xsdata
        import yaml
        code_roots = (SOURCE, Path(pulp.__file__).parent, Path(xsdata.__file__).parent, Path(yaml.__file__).parent)
        def tree():
            return {str(path): digest(path.read_bytes()) for root in code_roots for path in root.rglob("*")
                    if path.is_file() and not path.is_relative_to(self.base)}
        before = tree()
        # Redirect interpreter-startup cache attempts into the owned fixture;
        # no flag or environment setting disables bytecode. Without the new
        # entrypoint policy, its native/dependency imports create files here.
        cache = self.base / "startup-cache"
        env = dict(os.environ)
        env.pop("PYTHONDONTWRITEBYTECODE", None)
        env.pop("PYTHONPYCACHEPREFIX", None)
        original, _ = original_input()
        result = subprocess.run([sys.executable, "-X", "pycache_prefix=" + str(cache), str(SOURCE / "optimize")],
                                input=base64.b64encode(original), env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr.decode())
        self.assertIsNotNone(ET.fromstring(result.stdout).find("REQUEST_ERROR"))
        for root in code_roots:
            imported_cache = cache / str(root).lstrip("/")
            self.assertEqual(list(imported_cache.rglob("*.pyc")), [], "entrypoint imports wrote code caches")
        self.assertEqual(tree(), before)

    def test_unbound_failure_never_exposes_original_private_reason(self):
        loader = importlib.machinery.SourceFileLoader("quality_unbound_test_entry", str(SOURCE / "optimize"))
        spec = importlib.util.spec_from_loader(loader.name, loader)
        entry = importlib.util.module_from_spec(spec)
        loader.exec_module(entry)
        out = io.StringIO()
        with patch.object(evidence, "DecisionEvidence", side_effect=RuntimeError("PRIVATE-CONTEXT-SENTINEL")):
            with contextlib.redirect_stdout(out), self.assertRaises(evidence.EvidenceError) as failure:
                entry.run(b"<SCHEDULER_DRIVER_ACTION/>")
        self.assertNotIn("PRIVATE-CONTEXT-SENTINEL", str(failure.exception))
        self.assertEqual(out.getvalue(), "")

    def test_completion_write_failure_never_publishes_recommendation(self):
        original, cid = original_input(True)
        data, record, _ = self.prepare(original, cid)
        config_path, _ = self.config()
        loader = importlib.machinery.SourceFileLoader("quality_publication_failure_entry", str(SOURCE / "optimize"))
        spec = importlib.util.spec_from_loader(loader.name, loader)
        entry = importlib.util.module_from_spec(spec)
        loader.exec_module(entry)
        real = evidence.DecisionEvidence
        out = io.StringIO()
        with patch.object(evidence, "DecisionEvidence", functools.partial(real, root=str(self.root))), \
                patch.object(real, "complete", side_effect=OSError("PRIVATE-COMPLETION-SENTINEL")), \
                patch.object(OptimizerParser, "CONFIG_FILE_PATH", str(config_path)), \
                contextlib.redirect_stdout(out):
            self.assertEqual(entry.run(data), 0)
        result = ET.fromstring(out.getvalue())
        self.assertIsNotNone(result.find("REQUEST_ERROR"))
        self.assertEqual(result.findall("ACTION"), [])
        self.assertNotIn("PRIVATE-COMPLETION-SENTINEL", out.getvalue())
        self.assertNotEqual(json.loads((record / "complete.json").read_bytes())["state"], "RESULT_PREPARED")

    def test_actual_invalid_config_retains_private_error_and_bound_failure(self):
        original, cid = original_input(True)
        data, record, _ = self.prepare(original, cid)
        path = self.base / "invalid-config-wire"
        private_write(path, data)
        config_path = self.base / "invalid-one-drs.conf"
        raw = b"PRIVATE-YAML-CONTEXT-SENTINEL: [unterminated\n"
        private_write(config_path, raw)
        run = subprocess.run([sys.executable, "-B", "-c", CHILD, str(SOURCE), str(self.root), str(path), str(config_path)],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
        self.assertEqual(run.returncode, 0, run.stderr.decode())
        result = ET.fromstring(run.stdout)
        self.assertIsNotNone(result.find("REQUEST_ERROR"))
        self.assertEqual(result.findall("ACTION"), [])
        self.assertNotIn(b"PRIVATE-YAML-CONTEXT-SENTINEL", run.stdout + run.stderr)
        self.assertEqual((record / "config.bin").read_bytes(), raw)
        final = json.loads((record / "complete.json").read_bytes())
        self.assertEqual(final["state"], "FAILED")
        self.assertFalse(final["native_acceptance_claimed"])
        self.assertIn("yaml.", json.loads((record / "failure.json").read_bytes())["exception_type"])

    def test_torn_config_write_preserves_unknown_without_completion(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        path, _ = self.config()
        real_write = os.write
        count = 0
        def torn(fd, value):
            nonlocal count
            count += 1
            if count == 1:
                return real_write(fd, value[:3])
            raise OSError("controlled private write failure")
        try:
            with patch.object(evidence.os, "write", side_effect=torn):
                with self.assertRaises(OSError):
                    actor.load_config(str(path))
            with self.assertRaises(evidence.EvidenceError):
                actor.fail(RuntimeError("original failure retained privately"))
            self.assertTrue((record / "failure.json").is_file())
            self.assertFalse((record / "complete.json").exists())
            self.assertEqual((record / "config.bin").stat().st_size, 3)
        finally:
            actor.close()

    def test_failed_fsync_is_not_a_completed_failed_decision(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        path, _ = self.config()
        try:
            with patch.object(evidence.os, "fsync", side_effect=OSError("controlled fsync failure")):
                with self.assertRaises(OSError):
                    actor.load_config(str(path))
            with self.assertRaises(evidence.EvidenceError):
                actor.fail(RuntimeError("fsync failed"))
            self.assertFalse((record / "complete.json").exists())
        finally:
            actor.close()

    def test_changed_recorded_config_cannot_be_rebound_on_failure(self):
        data, record, _ = self.prepare()
        actor = self.open(data)
        path, _ = self.config()
        try:
            actor.load_config(str(path))
            (record / "config.bin").write_text("changed\n")
            with self.assertRaises(evidence.EvidenceError):
                actor.fail(ValueError("a later failure"))
            self.assertFalse((record / "complete.json").exists())
        finally:
            actor.close()

    def test_sigkill_retains_input_claim_and_never_replays(self):
        data, record, _ = self.prepare()
        path = self.base / "wire"
        private_write(path, data)
        script = ("import sys,time,pathlib;sys.path.insert(0,sys.argv[1]);"
                  "from lib.decision_evidence import DecisionEvidence;"
                  "actor=DecisionEvidence(pathlib.Path(sys.argv[3]).read_bytes(),root=sys.argv[2]);"
                  "print('CLAIMED',flush=True);time.sleep(30)")
        child = subprocess.Popen([sys.executable, "-B", "-c", script, str(SOURCE), str(self.root), str(path)],
                                 stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            import selectors
            with selectors.DefaultSelector() as selector:
                selector.register(child.stdout, selectors.EVENT_READ)
                self.assertTrue(selector.select(10), "child did not reach the bounded claim boundary")
                self.assertEqual(child.stdout.readline().strip(), "CLAIMED")
            child.kill()
            child.communicate(timeout=10)
            self.assertEqual(child.returncode, -signal.SIGKILL)
        finally:
            if child.poll() is None:
                child.kill(); child.communicate(timeout=10)
        self.assertTrue((record / "input.complete").is_file())
        self.assertTrue((record / "optimizer.claim").is_file())
        self.assertFalse((record / "complete.json").exists())
        with self.assertRaises((OSError, evidence.EvidenceError)):
            self.open(data)

    def child_optimize(self, native, no_migrations=False, missing=False, source=SOURCE):
        original, cid = original_input(native, no_migrations)
        if missing:
            data = wire(original, "1"*64, cid)
            record = self.root / ("1"*64)
        else:
            data, record, _ = self.prepare(original, cid)
        path = self.base / "child-wire"
        private_write(path, data)
        config_path, _ = self.config()
        run = subprocess.run([sys.executable, "-B", "-c", CHILD, str(source), str(self.root), str(path), str(config_path)],
                             stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
        self.assertEqual(run.returncode, 0, run.stderr.decode())
        return ET.fromstring(run.stdout), record

    def test_fresh_actual_optimizer_solver_completes_private_record(self):
        result, record = self.child_optimize(True)
        self.assertIsNone(result.find("REQUEST_ERROR"))
        complete = json.loads((record / "complete.json").read_bytes())
        decision = json.loads((record / "decision.json").read_bytes())
        self.assertEqual(complete["state"], "RESULT_PREPARED")
        self.assertFalse(complete["native_acceptance_claimed"])
        self.assertGreater(decision["effective"]["decision_unix_seconds"], 0)
        self.assertIn("lib.reserve_outcome", decision["runtime"]["modules"])
        self.assertIn("pulp.apis.coin_api", decision["runtime"]["modules"])
        self.assertEqual(decision["runtime"]["entrypoint"]["sha256"], digest((SOURCE / "optimize").read_bytes()))
        self.assertEqual(decision["runtime"]["binary"]["path"], "/proc/self/exe")
        self.assertEqual(decision["runtime"]["python_runtime_image"]["symbol"], "Py_GetVersion")
        self.assertEqual(decision["runtime"]["python_runtime_image"]["kind"], "loaded-image")
        self.assertEqual(decision["runtime"]["python_runtime_image"]["binary"]["sha256"],
                         evidence._python_runtime_identity()["binary"]["sha256"])
        self.assertIn("OBJECTIVE:", (record / "solver-report.txt").read_text())
        self.assertEqual(digest((record / "result.xml").read_bytes()), complete["files"]["result.xml"]["sha256"])
        self.assertEqual(result.findtext("ADMISSION_PROOF/INPUT/INPUT_SHA256"), complete["files"]["input.bin"]["sha256"])
        self.assertIsNone(json.loads((record / "placements.json").read_bytes())["native_benefit_decision"])

    def test_actual_noop_decision_has_full_record_not_empty_success(self):
        result, record = self.child_optimize(True, no_migrations=True)
        self.assertIsNone(result.find("REQUEST_ERROR"))
        self.assertEqual(result.findall("ACTION"), [])
        self.assertEqual(json.loads((record / "complete.json").read_bytes())["state"], "RESULT_PREPARED")

    def test_missing_native_custody_never_emits_recommendation(self):
        result, record = self.child_optimize(True, missing=True)
        self.assertIsNotNone(result.find("REQUEST_ERROR"))
        self.assertEqual(result.findall("ACTION"), [])
        self.assertFalse(record.exists())

    def test_package_creates_exact_private_persistent_root(self):
        unit = (REPO / "share/pkgs/services/systemd/opennebula.service").read_text()
        tmpfiles = (REPO / "share/pkgs/tmpfiles/opennebula-common.conf").read_text()
        self.assertIn("StateDirectory=one/onedrs-quality\n", unit)
        self.assertIn("StateDirectoryMode=0700\n", unit)
        self.assertIn("d /var/lib/one/onedrs-quality 0700 oneadmin oneadmin -", tmpfiles)
        self.assertEqual(evidence.ROOT, "/var/lib/one/onedrs-quality")


if __name__ == "__main__":
    unittest.main()
