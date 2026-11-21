"""Private, once-only completion of the native scheduler's retained input.

These files are observations, never placement authority. Only the native
producer creates input custody; an interrupted optimizer is never restarted or
replayed from this store. The public PLAN and MAD protocol are unchanged.
"""
from __future__ import annotations

import dataclasses
import ctypes
import fcntl
import hashlib
import importlib
import importlib.metadata
import json
import os
import platform
import re
import stat
import sys
import time
import xml.etree.ElementTree as ET
from contextlib import contextmanager


ROOT = "/var/lib/one/onedrs-quality"
MIB = 1024 * 1024
MAX_INPUT = 16 * MIB
MAX_META = MIB
MAX_RECORDS = 4096
MAX_STORE = 512 * MIB
MIN_FREE = 64 * MIB
MAX_MODULES = 256
MAX_MODULE_BYTES = 64 * MIB
MODULE_PREFIXES = ("lib", "pulp", "xsdata", "yaml", "typing_extensions")
LIMITS = {
    "input.bin": MAX_INPUT, "input.json": MAX_META, "input.complete": 65,
    "optimizer.claim": MAX_META, "config.bin": MIB, "decision.json": MAX_META,
    "solver-report.txt": 16 * MIB, "placements.json": 16 * MIB,
    "result.xml": 16 * MIB, "failure.json": MAX_META, "complete.json": MAX_META,
}
INPUT_FIELDS = {
    "schema", "nonce", "epoch", "instance", "input_sha256", "mode", "resource_id",
    "request_nonce", "template_sha256", "member_machine_id", "member_boot_id",
    "native_build", "native_pid", "native_uid", "captured_unix_ns",
}


class EvidenceError(RuntimeError):
    """Public-safe failure. Original optimizer exceptions stay private."""


def _refuse():
    raise EvidenceError("Native decision evidence custody is unavailable")


def _digest(data):
    return hashlib.sha256(data).hexdigest()


def _json(data):
    return (json.dumps(data, sort_keys=True, separators=(",", ":"),
                       ensure_ascii=True, allow_nan=False) + "\n").encode()


def _decode(data):
    def pairs(values):
        result = {}
        for key, value in values:
            if key in result:
                _refuse()
            result[key] = value
        return result
    def constant(_):
        _refuse()
    return json.loads(data, object_pairs_hook=pairs, parse_constant=constant)


def _hex(value, count=64):
    return isinstance(value, str) and re.fullmatch("[0-9a-f]{" + str(count) + "}", value) is not None


def _directory(fd, leaf=True):
    value = os.fstat(fd)
    if not stat.S_ISDIR(value.st_mode):
        _refuse()
    if leaf:
        if value.st_uid != os.geteuid() or stat.S_IMODE(value.st_mode) != 0o700:
            _refuse()
    elif value.st_uid not in (0, os.geteuid()) or value.st_mode & 0o022:
        _refuse()
    return value


def _open_root(path):
    if not isinstance(path, str) or not path.startswith("/") or path != os.path.normpath(path) or path == "/":
        _refuse()
    fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        _directory(fd, False)
        parts = path[1:].split("/")
        for number, part in enumerate(parts):
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=fd)
            try:
                _directory(child, number == len(parts) - 1)
            except BaseException:
                os.close(child)
                raise
            os.close(fd)
            fd = child
        return fd
    except BaseException:
        os.close(fd)
        raise


def _private_file(fd, limit):
    value = os.fstat(fd)
    if (not stat.S_ISREG(value.st_mode) or value.st_uid != os.geteuid()
            or stat.S_IMODE(value.st_mode) != 0o600 or value.st_nlink != 1
            or not 0 <= value.st_size <= limit):
        _refuse()
    return value


def _stamp(value):
    return (value.st_dev, value.st_ino, value.st_size, value.st_mtime_ns, value.st_ctime_ns)


def _member_identity():
    result = {}
    for key, path, pattern in (
        ("machine_id", "/etc/machine-id", r"[0-9a-f]{32}"),
        ("boot_id", "/proc/sys/kernel/random/boot_id", r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}"),
    ):
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
        try:
            before = os.fstat(fd)
            if not stat.S_ISREG(before.st_mode) or before.st_uid != 0 or before.st_mode & 0o022:
                _refuse()
            raw = os.read(fd, 65)
            if len(raw) > 64 or _stamp(before) != _stamp(os.fstat(fd)):
                _refuse()
            value = raw.decode("ascii").removesuffix("\n")
            if re.fullmatch(pattern, value) is None:
                _refuse()
            result[key] = value
        finally:
            os.close(fd)
    return result


def _process_start():
    # Field 22 follows the parenthesized comm; do not split a process name on
    # whitespace or assume a PID alone identifies an invocation after reuse.
    with open("/proc/self/stat", "rb") as file:
        raw = file.read(4097)
    end = raw.rfind(b")")
    if len(raw) > 4096 or end < 0:
        _refuse()
    fields = raw[end + 1:].split()
    if len(fields) < 20 or re.fullmatch(rb"[0-9]+", fields[19]) is None:
        _refuse()
    return fields[19].decode("ascii")


def _read(fd, limit):
    before = _private_file(fd, limit)
    result = bytearray()
    while len(result) <= limit:
        chunk = os.read(fd, min(65536, limit + 1 - len(result)))
        if not chunk:
            break
        result.extend(chunk)
    if len(result) != before.st_size or len(result) > limit or _stamp(before) != _stamp(_private_file(fd, limit)):
        _refuse()
    return bytes(result)


def _entries(fd, limit=MAX_RECORDS + 1):
    # A fresh open description avoids sharing/reusing the directory offset.
    scan = os.open(".", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC, dir_fd=fd)
    try:
        with os.scandir(scan) as iterator:
            result = []
            for entry in iterator:
                result.append(entry.name)
                if len(result) > limit:
                    _refuse()
            return result
    finally:
        os.close(scan)


def _binary_identity(path, limit=512 * MIB, allow_empty=False):
    if not isinstance(path, str) or not os.path.isabs(path):
        _refuse()
    resolved = os.path.realpath(path)
    fd = os.open(resolved, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    try:
        before = os.fstat(fd)
        if (not stat.S_ISREG(before.st_mode) or before.st_uid not in (0, os.geteuid())
                or before.st_mode & 0o022 or not (0 if allow_empty else 1) <= before.st_size <= limit):
            _refuse()
        digest = hashlib.sha256()
        total = 0
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            total += len(chunk)
            if total > limit:
                _refuse()
            digest.update(chunk)
        after = os.fstat(fd)
        if total != before.st_size or _stamp(before) != _stamp(after) or os.path.realpath(path) != resolved:
            _refuse()
        return {"path": path, "resolved_path": resolved, "sha256": digest.hexdigest(),
                "bytes": total, "device": before.st_dev, "inode": before.st_ino,
                "mtime_ns": str(before.st_mtime_ns), "ctime_ns": str(before.st_ctime_ns),
                "uid": before.st_uid, "mode": stat.S_IMODE(before.st_mode)}
    finally:
        os.close(fd)


def _module_identities():
    selected = {name: module for name, module in tuple(sys.modules.items())
                if any(name == prefix or name.startswith(prefix + ".") for prefix in MODULE_PREFIXES)}
    if not selected or len(selected) > MAX_MODULES:
        _refuse()
    result = {}
    total = 0
    for name, module in sorted(selected.items()):
        path = getattr(module, "__file__", None)
        if not isinstance(path, str):
            _refuse()
        identity = _binary_identity(os.path.abspath(path), 16 * MIB, allow_empty=True)
        total += identity["bytes"]
        if total > MAX_MODULE_BYTES:
            _refuse()
        result[name] = identity
    return result


def _plain(value):
    if dataclasses.is_dataclass(value):
        return _plain(dataclasses.asdict(value))
    if isinstance(value, dict):
        return {str(key): _plain(item) for key, item in value.items()}
    if isinstance(value, (list, tuple)):
        return [_plain(item) for item in value]
    if isinstance(value, (set, frozenset)):
        return sorted(_plain(item) for item in value)
    if value is None or type(value) in (str, int, float, bool):
        return value
    _refuse()


def _mapped_symbol_identity(symbol, name):
    # Observe an already-resolved symbol. Never search for a soname again,
    # load another library or execute a version command.
    address = ctypes.cast(symbol, ctypes.c_void_p).value if symbol is not None else None
    if not address:
        _refuse()
    with open("/proc/self/maps", "rb") as file:
        data = file.read(2 * MIB + 1)
    if len(data) > 2 * MIB:
        _refuse()
    matches = []
    for raw in data.decode("utf-8", errors="strict").splitlines():
        fields = raw.split(None, 5)
        if len(fields) != 6:
            continue
        low, high = (int(item, 16) for item in fields[0].split("-", 1))
        if low <= address < high:
            matches.append((low, fields))
    if len(matches) != 1:
        _refuse()
    low, fields = matches[0]
    if "x" not in fields[1] or not fields[5].startswith("/") or fields[5].endswith(" (deleted)"):
        _refuse()
    binary = _binary_identity(fields[5])
    major, minor = (int(item, 16) for item in fields[3].split(":"))
    if (binary["inode"] != int(fields[4]) or os.major(binary["device"]) != major
            or os.minor(binary["device"]) != minor):
        _refuse()
    return {"kind": "loaded-image", "binary": binary, "symbol": name,
            "symbol_file_offset": address - low + int(fields[2], 16)}


def _solver_identity(solver):
    path = getattr(solver, "path", None)
    if isinstance(path, str):
        return {"kind": "executable", "binary": _binary_identity(path)}
    library = getattr(solver, "lib", None)
    if library is None:
        _refuse()
    identity = _mapped_symbol_identity(getattr(library, "CoinGetVersionStr", None), "CoinGetVersionStr")
    identity["kind"] = "loaded-library"
    return identity


def _python_runtime_identity():
    # ctypes.pythonapi refers to the current process's Python API. Symbol
    # resolution does not call Py_GetVersion or load another runtime. It also
    # covers a statically linked interpreter by identifying its mapped image.
    return _mapped_symbol_identity(getattr(ctypes.pythonapi, "Py_GetVersion", None), "Py_GetVersion")


class DecisionEvidence:
    def __init__(self, data, root=ROOT):
        # No CLI, environment, template or wire field changes the default root.
        # Direct constructor injection is used only by source qualification.
        self.root_fd = self.record_fd = self.lock_fd = -1
        self.claimed = self.completed = False
        self.stage = "OPEN_NATIVE_INPUT"
        self.solver = self.runtime = None
        self.python_runtime_image = None
        self.entrypoint = None
        self.solver_object = None
        self.sources = {}
        self.expected_files = {}
        self.optimizer_member = _member_identity()
        try:
            if not isinstance(data, bytes) or not 0 < len(data) <= MAX_INPUT + MAX_META:
                _refuse()
            if b"<!DOCTYPE" in data or b"<!ENTITY" in data:
                _refuse()
            envelope = ET.fromstring(data)
            tokens = envelope.findall("ONE_DRS_ADMISSION")
            if envelope.tag != "SCHEDULER_DRIVER_ACTION" or len(tokens) != 1:
                _refuse()
            nonces = tokens[0].findall("NONCE")
            if len(nonces) != 1 or not _hex(nonces[0].text):
                _refuse()
            self.nonce = nonces[0].text
            self.root_fd = _open_root(root)
            self.lock_fd = os.open("store.lock", os.O_RDWR | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK,
                                   dir_fd=self.root_fd)
            _private_file(self.lock_fd, MAX_META)
            self.record_fd = os.open(self.nonce, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                                     dir_fd=self.root_fd)
            _directory(self.record_fd)
            self.input_bytes = self._read_file("input.bin")
            self.input_meta = self._read_file("input.json")
            self.metadata = _decode(self.input_meta)
            self._validate_input(data)
            for name, value in (("input.bin", self.input_bytes), ("input.json", self.input_meta),
                                ("input.complete", (_digest(self.input_meta) + "\n").encode())):
                self.expected_files[name] = {"bytes": len(value), "sha256": _digest(value)}
            self._write("optimizer.claim", _json({"schema": "one-drs-quality-claim/v1",
                        "instance": self.metadata["instance"], "nonce": self.nonce,
                        "optimizer_pid": os.getpid(), "optimizer_start_ticks": _process_start(),
                        "optimizer_member": self.optimizer_member, "claimed_unix_ns": str(time.time_ns())}))
            self.claimed = True
        except BaseException:
            self.close()
            raise

    def _validate_input(self, received=None):
        value = self.metadata
        if not isinstance(value, dict) or set(value) != INPUT_FIELDS:
            _refuse()
        if (value["schema"] != "one-drs-quality-input/v1" or value["mode"] != "OPTIMIZE"
                or value["nonce"] != self.nonce or type(value["resource_id"]) is not int
                or not 0 <= value["resource_id"] <= 2147483647
                or type(value["native_pid"]) is not int or value["native_pid"] <= 0
                or type(value["native_uid"]) is not int or value["native_uid"] != os.geteuid()
                or not isinstance(value["native_build"], str) or not 0 < len(value["native_build"]) <= 256
                or not isinstance(value["captured_unix_ns"], str)
                or re.fullmatch(r"[1-9][0-9]{0,19}", value["captured_unix_ns"]) is None):
            _refuse()
        if not all(_hex(value[key]) for key in ("nonce", "epoch", "instance", "input_sha256", "template_sha256")):
            _refuse()
        if value["request_nonce"] != "" and not _hex(value["request_nonce"]):
            _refuse()
        if not _hex(value["member_machine_id"], 32) or not isinstance(value["member_boot_id"], str) or re.fullmatch(
                r"[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}", value["member_boot_id"]) is None:
            _refuse()
        actual_member = _member_identity()
        if (actual_member != self.optimizer_member
                or actual_member["machine_id"] != value["member_machine_id"]
                or actual_member["boot_id"] != value["member_boot_id"]):
            _refuse()
        if (self._read_file("input.complete") != (_digest(self.input_meta) + "\n").encode()
                or _digest(self.input_bytes) != value["input_sha256"]
                or self._read_file("input.json") != self.input_meta
                or self._read_file("input.bin") != self.input_bytes):
            _refuse()
        if received is not None:
            # Reproduce exactly the native insertion; never re-serialize XML.
            close = b"</SCHEDULER_DRIVER_ACTION>"
            offset = self.input_bytes.rfind(close)
            if offset < 0:
                _refuse()
            fields = (("NONCE", "nonce"), ("EPOCH", "epoch"), ("INPUT_SHA256", "input_sha256"),
                      ("INSTANCE", "instance"), ("MODE", "mode"), ("RESOURCE_ID", "resource_id"))
            # InputBinding::to_xml uses one_util::escape_xml for every scalar.
            # These values have already passed the exact metadata grammar;
            # reproduce its CDATA bytes instead of normalizing received XML.
            token = "<ONE_DRS_ADMISSION>" + "".join(
                "<" + name + "><![CDATA[" + str(value[key]) + "]]></" + name + ">" for name, key in fields
            ) + "</ONE_DRS_ADMISSION>"
            if received != self.input_bytes[:offset] + token.encode() + self.input_bytes[offset:]:
                _refuse()
            original = ET.fromstring(self.input_bytes)
            clusters = original.findall("CLUSTER_POOL/CLUSTER")
            if (len(clusters) != 1 or clusters[0].findtext("ID") != str(value["resource_id"])
                    or clusters[0].findtext("TEMPLATE_SHA256") != value["template_sha256"]):
                _refuse()
            from lib.checked_request import request_binding
            request = request_binding(self.input_bytes)
            if value["request_nonce"]:
                if request is None or request.nonce != value["request_nonce"]:
                    _refuse()
            elif request is not None:
                _refuse()

    def _read_file(self, name):
        fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK, dir_fd=self.record_fd)
        try:
            data = _read(fd, LIMITS[name])
            expected = self.expected_files.get(name)
            if expected is not None and expected != {"bytes": len(data), "sha256": _digest(data)}:
                _refuse()
            return data
        finally:
            os.close(fd)

    @contextmanager
    def _locked(self):
        _private_file(self.lock_fd, MAX_META)
        fcntl.flock(self.lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        try:
            yield
        finally:
            fcntl.flock(self.lock_fd, fcntl.LOCK_UN)

    def _capacity(self, extra):
        total = records = 0
        for name in _entries(self.root_fd):
            if name == "store.lock":
                continue
            records += 1
            if not _hex(name) or records > MAX_RECORDS:
                _refuse()
            fd = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC, dir_fd=self.root_fd)
            try:
                _directory(fd)
                names = _entries(fd, 12)
                if len(names) > 12 or any(item not in LIMITS for item in names):
                    _refuse()
                for item in names:
                    child = os.open(item, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=fd)
                    try:
                        total += _private_file(child, MAX_INPUT).st_size
                    finally:
                        os.close(child)
                    if total > MAX_STORE:
                        _refuse()
            finally:
                os.close(fd)
        fs = os.fstatvfs(self.root_fd)
        budget = min(MAX_STORE, fs.f_blocks * fs.f_frsize // 20)
        floor = max(MIN_FREE, fs.f_blocks * fs.f_frsize // 100)
        if total + extra > budget or fs.f_bavail * fs.f_frsize - extra < floor:
            _refuse()

    def _write(self, name, data):
        if self.completed or name not in LIMITS or not isinstance(data, bytes) or len(data) > LIMITS[name]:
            _refuse()
        with self._locked():
            _directory(self.root_fd)
            _directory(self.record_fd)
            self._capacity(len(data))
            fd = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                         0o600, dir_fd=self.record_fd)
            try:
                _private_file(fd, LIMITS[name])
                offset = 0
                while offset < len(data):
                    written = os.write(fd, data[offset:])
                    if written <= 0:
                        _refuse()
                    offset += written
                os.fsync(fd)
                _private_file(fd, LIMITS[name])
            finally:
                os.close(fd)
            os.fsync(self.record_fd)
            os.fsync(self.root_fd)
            self.expected_files[name] = {"bytes": len(data), "sha256": _digest(data)}

    def load_config(self, path):
        self.stage = "LOAD_CONFIG"
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
        try:
            before = os.fstat(fd)
            if (not stat.S_ISREG(before.st_mode) or before.st_uid not in (0, os.geteuid())
                    or before.st_mode & 0o022 or not 0 < before.st_size <= MIB):
                _refuse()
            data = bytearray()
            while len(data) <= MIB:
                chunk = os.read(fd, min(65536, MIB + 1 - len(data)))
                if not chunk:
                    break
                data.extend(chunk)
            if len(data) != before.st_size or len(data) > MIB or _stamp(before) != _stamp(os.fstat(fd)):
                _refuse()
        finally:
            os.close(fd)
        self._write("config.bin", bytes(data))
        # The caller parses these very bytes; it does not reopen the path.
        return bytes(data)

    def before_solve(self, optimizer, trace, entrypoint_path):
        self.stage = "BUILD_OPTIMIZER"
        if type(trace.get("decision_unix_seconds")) is not int or trace["decision_unix_seconds"] <= 0:
            _refuse()
        solver = optimizer._solver
        self.solver_object = solver
        self.solver = _solver_identity(solver)
        # Hash the executable actually running, not a pathname that an upgrade
        # might already have replaced while this process is still alive.
        self.runtime = _binary_identity("/proc/self/exe")
        self.python_runtime_image = _python_runtime_identity()
        self.entrypoint = _binary_identity(os.path.abspath(entrypoint_path), 16 * MIB)
        for name in ("lib.optimizer_parser", "lib.mapper.ilp_optimizer", "lib.optimizer_serializer",
                     "lib.reserve_input", "lib.reserve_outcome", "lib.checked_request", __name__):
            # reserve_outcome is normally imported lazily by reserve_proof.
            # Import it explicitly here; test import order must not grant proof.
            importlib.import_module(name)
        self.sources = _module_identities()
        versions = {}
        for name in ("PuLP", "xsdata", "PyYAML"):
            versions[name] = importlib.metadata.version(name)
        self._write("decision.json", _json({
            "schema": "one-drs-quality-decision/v1", "native_input_sha256": self.metadata["input_sha256"],
            "config_sha256": _digest(self._read_file("config.bin")), "effective": _plain(trace),
            "solver": {"identity": self.solver, "class": type(solver).__module__ + "." + type(solver).__name__,
                       "options": _plain(getattr(solver, "options", [])),
                       "options_dict": _plain(getattr(solver, "optionsDict", {})),
                       "time_limit_seconds": _plain(getattr(solver, "timeLimit", None))},
            "runtime": {"binary": self.runtime, "entrypoint": self.entrypoint,
                        "python_runtime_image": self.python_runtime_image,
                        "interpreter_path": sys.executable, "python_version": sys.version,
                        "implementation": platform.python_implementation(), "machine": platform.machine(),
                        "member": self.optimizer_member, "optimizer_pid": os.getpid(),
                        "optimizer_start_ticks": _process_start(),
                        "packages": versions, "modules": self.sources,
                        "module_identity_scope": "Protected imported module files observed before solve and rechecked after solve and before completion; historical loaded Python code objects are not attested",
                        "numeric_environment": {key: os.environ.get(key) for key in
                            ("LANG", "LC_ALL", "OMP_NUM_THREADS", "OPENBLAS_NUM_THREADS")}},
            "historical_native_process_identity_only": True,
        }))
        self.stage = "SOLVE"

    def _identities_unchanged(self):
        if (self.solver is None or self.runtime is None or self.entrypoint is None
                or self.python_runtime_image is None):
            _refuse()
        if _solver_identity(self.solver_object) != self.solver:
            _refuse()
        if _python_runtime_identity() != self.python_runtime_image:
            _refuse()
        for identity in (self.runtime, self.entrypoint):
            if _binary_identity(identity["path"]) != identity:
                _refuse()
        if _module_identities() != self.sources:
            _refuse()

    def _completion_verification(self, value):
        if value is None:
            # Legacy callers keep their exact completion shape. A retained
            # production-context input cannot silently omit its final guards.
            if ET.fromstring(self.input_bytes).find("ONE_DRS_AUTOMATION_CONTEXT") is not None:
                _refuse()
            return None
        # A private observation is not an execution capability or a substitute
        # for the daemon's authority. Detach only bounded ordinary JSON values.
        nodes = [0]
        def detach(item, depth=0):
            nodes[0] += 1
            if depth > 12 or nodes[0] > 4096:
                _refuse()
            if item is None or type(item) is bool:
                return item
            if type(item) is int and -(1 << 63) <= item < (1 << 64):
                return item
            if type(item) is str and len(item) <= 4096:
                return item
            if type(item) is list and len(item) <= 1024:
                return [detach(child, depth + 1) for child in item]
            if type(item) is dict and len(item) <= 256 and all(
                    type(key) is str and 0 < len(key) <= 256 for key in item):
                return {key: detach(child, depth + 1) for key, child in item.items()}
            _refuse()
        result = detach(value)
        if type(result) is not dict or set(result) != {"startup", "solver"}:
            _refuse()
        startup, solver = result["startup"], result["solver"]
        if type(startup) is not dict or type(solver) is not dict:
            _refuse()
        if (set(startup) != {"qualification_sha256", "runtime_manifest_sha256", "input_sha256",
                            "import_inventory_sha256", "observed_modules", "observed_files",
                            "fileless_runtime_observations", "scope"}
                or set(solver) != {"schema", "automation_qualification_sha256", "runtime_manifest_sha256",
                                  "config_sha256", "python_expected_binding_sha256", "admission_input",
                                  "solver_class", "selection", "solver_identity", "producer_file_identities",
                                  "solver_binding_verified", "full_runtime_verified", "solver_execution_claimed",
                                  "production_authorization_claimed"}
                or not _hex(startup["import_inventory_sha256"])
                or not _hex(solver["python_expected_binding_sha256"])
                or type(startup["observed_modules"]) is not int or not 1 <= startup["observed_modules"] <= 1024
                or type(startup["observed_files"]) is not int or not 1 <= startup["observed_files"] <= 2048
                or startup["fileless_runtime_observations"] not in ([], ["cython_runtime"])):
            _refuse()
        from native_automation_context import parse_context
        context = parse_context(self.input_bytes)
        if context is None:
            _refuse()
        if (startup.get("qualification_sha256") != context["qualification_sha256"]
                or solver.get("automation_qualification_sha256") != context["qualification_sha256"]
                or startup.get("runtime_manifest_sha256") != context["runtime_manifest_sha256"]
                or solver.get("runtime_manifest_sha256") != context["runtime_manifest_sha256"]
                or startup.get("input_sha256") != self.metadata["input_sha256"]
                or solver.get("config_sha256") != context["config_sha256"]
                or solver.get("schema") != "one-drs-runtime-solver-proof/v1"
                or solver.get("solver_binding_verified") is not True
                or solver.get("full_runtime_verified") is not False
                or solver.get("solver_execution_claimed") is not False
                or solver.get("production_authorization_claimed") is not False):
            _refuse()
        native = {name: self.metadata[name] for name in
                  ("nonce", "epoch", "input_sha256", "instance", "mode", "resource_id")}
        if solver.get("admission_input") != native:
            _refuse()
        result.update(schema="one-drs-private-final-verification/v1",
                      measurement_stage="AFTER_SOLVE_BEFORE_RESULT_PREPARED",
                      stdout_publication_claimed=False, native_acceptance_claimed=False,
                      production_authorization_claimed=False)
        if len(_json(result)) > 64 * 1024:
            _refuse()
        return result

    def _finish(self, state, native_automation_verification=None):
        self._validate_input()
        files = {}
        for name in _entries(self.record_fd, 12):
            if name == "complete.json" or name not in LIMITS:
                _refuse()
            data = self._read_file(name)
            files[name] = {"bytes": len(data), "sha256": _digest(data)}
            if self.expected_files.get(name) != files[name]:
                _refuse()
        required = {"input.bin", "input.json", "input.complete", "optimizer.claim"}
        if state == "RESULT_PREPARED":
            required |= {"config.bin", "decision.json", "solver-report.txt", "placements.json", "result.xml"}
            if "failure.json" in files:
                _refuse()
        elif state == "FAILED":
            required.add("failure.json")
        else:
            _refuse()
        if not required <= set(files):
            _refuse()
        completion = {"schema": "one-drs-quality-completion/v1", "state": state,
                    "nonce": self.nonce, "instance": self.metadata["instance"],
                    "request_nonce": self.metadata["request_nonce"], "resource_id": self.metadata["resource_id"],
                    "template_sha256": self.metadata["template_sha256"], "files": files,
                    "completed_unix_ns": str(time.time_ns()), "native_acceptance_claimed": False,
                    "production_qualification_claimed": False}
        if native_automation_verification is not None:
            if state != "RESULT_PREPARED":
                _refuse()
            completion["native_automation_verification"] = native_automation_verification
        self._write("complete.json", _json(completion))
        self.completed = True

    def after_solve(self, report, current, proposed, native_benefit_decision=None):
        self.stage = "RETAIN_SOLVER_RESULT"
        self._identities_unchanged()
        self._write("solver-report.txt", report.encode("utf-8"))
        self._write("placements.json", _json({"current": _plain(current), "proposed": _plain(proposed),
                    "native_benefit_decision": _plain(native_benefit_decision)}))

    def complete(self, output, native_automation_verification=None):
        self.stage = "RETAIN_RESULT"
        verification = self._completion_verification(native_automation_verification)
        self._identities_unchanged()
        self._write("result.xml", output.encode("utf-8"))
        self._finish("RESULT_PREPARED", verification)

    def fail(self, error, trace=None):
        if not self.claimed or self.completed:
            return
        self._write("failure.json", _json({"schema": "one-drs-quality-failure/v1", "stage": self.stage,
                    "exception_type": type(error).__module__ + "." + type(error).__name__,
                    "private_reason": str(error)[:8192], "partial_decision_trace": _plain(trace),
                    "failed_unix_ns": str(time.time_ns())}))
        self._finish("FAILED")

    def close(self):
        for name in ("record_fd", "lock_fd", "root_fd"):
            fd = getattr(self, name, -1)
            if fd >= 0:
                os.close(fd)
                setattr(self, name, -1)
