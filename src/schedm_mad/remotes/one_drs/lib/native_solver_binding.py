"""Bind the actual CBC invocation to a native-owned v2 runtime expectation.

This helper does not load a qualification record, create authority, dispatch a
solver, or certify an optimization. Its caller must obtain ``expected`` from
the native input before admission hashing and retain the original config bytes.
Native response correlation and the closed runtime/startup witness remain
mandatory. Legacy lab calls do not invoke this production-profile helper.
"""
from dataclasses import dataclass, field
import hashlib
import json
import os
import platform
import re
import stat
import sys

_PROFILE = "EL9_PY312_V1"
_CBC_PATH = "/usr/lib/one/python/pulp/solverdir/cbc/linux/i64/cbc"
_CBC_TEMPLATE = "/usr/lib/one/python/pulp/solverdir/cbc/linux/$arch/cbc"
_CLASS = "pulp.apis.coin_api.COIN_CMD"
_MODULE_PATHS = {
    "pulp.apis.coin_api": "/usr/lib/one/python/pulp/apis/coin_api.py",
    "yaml": "/usr/lib/one/python/yaml/__init__.py",
}
_SELECTION_FIELDS = {
    "config_sha256", "configured_name", "configured_path", "effective_name",
    "resolved_path", "architecture", "fallback_used",
}
_EXPECTED_FIELDS = {
    "version", "profile", "qualification_sha256", "runtime_manifest_sha256",
    "config_sha256", "solver",
}
_ENTRY_FIELDS = {"path", "type", "sha256", "mode", "uid", "gid", "links"}
_INPUT_FIELDS = ("nonce", "epoch", "input_sha256", "instance", "mode", "resource_id")


class SolverBindingError(ValueError):
    pass


def _need(value, code):
    if not value:
        raise SolverBindingError(code)


def _hash(value):
    return hashlib.sha256(value).hexdigest()


def _hex(value):
    return type(value) is str and re.fullmatch(r"[0-9a-f]{64}", value) is not None


def _integer(value, lower, upper):
    return type(value) is int and lower <= value <= upper


def _json(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False).encode()


def _expected_snapshot(expected):
    _need(type(expected) is dict and set(expected) == _EXPECTED_FIELDS, "EXPECTED_BINDING_SHAPE")
    _need(type(expected["version"]) is int and expected["version"] == 1 and
          expected["profile"] == _PROFILE, "EXPECTED_PROFILE")
    _need(all(_hex(expected[key]) for key in
              ("qualification_sha256", "runtime_manifest_sha256", "config_sha256")), "EXPECTED_DIGEST")
    entry = expected["solver"]
    _need(type(entry) is dict and set(entry) == _ENTRY_FIELDS, "EXPECTED_SOLVER_ENTRY")
    _need(entry["path"] == _CBC_PATH and entry["type"] == "FILE" and _hex(entry["sha256"]),
          "EXPECTED_FIXED_CBC")
    _need(_integer(entry["mode"], 0, 0o7777) and _integer(entry["uid"], 0, 4294967295) and
          _integer(entry["gid"], 0, 4294967295) and _integer(entry["links"], 1, 32768),
          "EXPECTED_SOLVER_METADATA")
    return _json(expected)


def _input_snapshot(native_input):
    from lib.models.admission import AdmissionInput
    _need(type(native_input) is AdmissionInput, "NATIVE_ADMISSION_INPUT_REQUIRED")
    values = {name: getattr(native_input, name) for name in _INPUT_FIELDS}
    _need(all(_hex(values[name]) for name in _INPUT_FIELDS[:4]), "NATIVE_ADMISSION_IDENTITY")
    _need(values["mode"] == "OPTIMIZE" and _integer(values["resource_id"], 0, 2147483647),
          "NATIVE_ADMISSION_SCOPE")
    return _json(values)


def _stamp(value):
    return (value.st_dev, value.st_ino, value.st_mode, value.st_uid, value.st_gid,
            value.st_nlink, value.st_size, value.st_mtime_ns, value.st_ctime_ns)


def _custody(value):
    return (value.st_dev, value.st_ino, value.st_mode, value.st_uid, value.st_gid)


def _open_protected(path):
    """No symlink traversal, including ancestors; only code selects the path."""
    _need(type(path) is str and path.startswith("/") and
          all(part and part not in (".", "..") for part in path[1:].split("/")), "IDENTITY_PATH")
    fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    parents = []
    prefix = ""
    try:
        parts = path[1:].split("/")
        for index, part in enumerate(parts):
            parent = os.fstat(fd)
            _need(stat.S_ISDIR(parent.st_mode) and parent.st_uid in (0, os.geteuid()) and
                  not parent.st_mode & 0o022, "UNPROTECTED_RUNTIME_ANCESTOR")
            parents.append((prefix or "/", _custody(parent)))
            flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK
            if index != len(parts) - 1:
                flags |= os.O_DIRECTORY
            next_fd = os.open(part, flags, dir_fd=fd)
            os.close(fd)
            fd = next_fd
            prefix += "/" + part
        result = fd
        fd = -1
        return result, parents
    finally:
        if fd >= 0:
            os.close(fd)


def _protected_identity(path, read_identity, *, executable):
    """Bracket the recorder's actual identity with strict path/custody checks."""
    try:
        fd, parents = _open_protected(path)
        try:
            before = os.fstat(fd)
            _need(stat.S_ISREG(before.st_mode) and before.st_uid in (0, os.geteuid()) and
                  not before.st_mode & 0o022 and 0 < before.st_size <= 512 * 1024 * 1024,
                  "UNPROTECTED_RUNTIME_FILE")
            if executable:
                _need(bool(before.st_mode & 0o111) and not before.st_mode & 0o6000,
                      "SOLVER_EXECUTABLE_MODE")
            identity = read_identity()
            _need(type(identity) is dict and identity.get("path") == path and
                  identity.get("resolved_path") == path, "RECORDER_IDENTITY_PATH")
            observed = {"device": before.st_dev, "inode": before.st_ino,
                        "bytes": before.st_size, "uid": before.st_uid,
                        "mode": stat.S_IMODE(before.st_mode),
                        "mtime_ns": str(before.st_mtime_ns), "ctime_ns": str(before.st_ctime_ns)}
            _need(all(identity.get(key) == value for key, value in observed.items()) and
                  _hex(identity.get("sha256")), "RECORDER_IDENTITY_MISMATCH")
            _need(_stamp(os.fstat(fd)) == _stamp(before), "RUNTIME_FILE_CHANGED_DURING_READ")
            check_fd, check_parents = _open_protected(path)
            try:
                _need(_stamp(os.fstat(check_fd)) == _stamp(before) and check_parents == parents,
                      "RUNTIME_PATH_CHANGED_DURING_READ")
            finally:
                os.close(check_fd)
            return {"binary": dict(identity), "gid": before.st_gid, "links": before.st_nlink,
                    "parents": parents}
        finally:
            os.close(fd)
    except (OSError, TypeError, AttributeError) as error:
        raise SolverBindingError("RUNTIME_IDENTITY_UNAVAILABLE") from error


def _producer_snapshot():
    from lib.decision_evidence import _binary_identity
    identities = {}
    for name, path in _MODULE_PATHS.items():
        module = sys.modules.get(name)
        _need(module is not None and getattr(module, "__file__", None) == path and
              getattr(getattr(module, "__spec__", None), "origin", None) == path,
              "NATIVE_SOLVER_IMPORT_PATH")
        identities[name] = _protected_identity(path, lambda p=path: _binary_identity(p), executable=False)
    return identities


def _selection_snapshot(trace, solver, config_bytes, expected):
    _need(type(config_bytes) is bytes and 0 < len(config_bytes) <= 1024 * 1024, "ORIGINAL_CONFIG_REQUIRED")
    digest = _hash(config_bytes)
    _need(digest == expected["config_sha256"], "QUALIFIED_CONFIG_MISMATCH")
    _need(type(trace) is dict and trace.get("mode") == "OPTIMIZE", "NATIVE_OPTIMIZE_TRACE_REQUIRED")
    selected = trace.get("solver_selection")
    _need(type(selected) is dict and set(selected) == _SELECTION_FIELDS, "ACTUAL_SOLVER_SELECTION_REQUIRED")
    _need(selected["fallback_used"] is False, "SOLVER_FALLBACK_UNQUALIFIED")
    _need(platform.machine() == "x86_64" and selected["architecture"] == "x86_64",
          "SOLVER_ARCHITECTURE_UNQUALIFIED")
    yaml = sys.modules.get("yaml")
    _need(yaml is not None, "ACTUAL_YAML_PARSER_UNAVAILABLE")
    try:
        config = yaml.safe_load(config_bytes)
    except Exception as error:
        raise SolverBindingError("ORIGINAL_YAML_INVALID") from error
    _need(type(config) is dict and type(config.get("DEFAULT_SCHED")) is dict, "EXPLICIT_DEFAULT_SCHED_REQUIRED")
    configured = config["DEFAULT_SCHED"]
    _need(type(configured.get("SOLVER")) is str and configured["SOLVER"] == "CBC",
          "EXPLICIT_CBC_REQUIRED")
    path = configured.get("SOLVER_PATH")
    _need(type(path) is str and path in (_CBC_PATH, _CBC_TEMPLATE), "EXPLICIT_BUNDLED_CBC_PATH_REQUIRED")
    wanted = {"config_sha256": digest, "configured_name": "CBC", "configured_path": path,
              "effective_name": "CBC", "resolved_path": _CBC_PATH, "architecture": "x86_64",
              "fallback_used": False}
    _need(selected == wanted, "ACTUAL_SOLVER_SELECTION_MISMATCH")
    coin = sys.modules.get("pulp.apis.coin_api")
    cls = getattr(coin, "COIN_CMD", None)
    _need(cls is not None and type(solver) is cls and
          type(solver).__module__ + "." + type(solver).__name__ == _CLASS,
          "ACTUAL_COIN_CMD_REQUIRED")
    _need(type(getattr(solver, "path", None)) is str and solver.path == _CBC_PATH,
          "ACTUAL_FIXED_CBC_PATH_REQUIRED")
    return _json(wanted)


def _observe(expected, trace, solver, config_bytes):
    from lib.decision_evidence import _solver_identity
    producers = _producer_snapshot()
    selection = _selection_snapshot(trace, solver, config_bytes, expected)
    def actual_binary():
        observed = _solver_identity(solver)
        _need(type(observed) is dict and set(observed) == {"kind", "binary"} and
              observed["kind"] == "executable", "ACTUAL_COMMAND_SOLVER_REQUIRED")
        return observed["binary"]
    identity = _protected_identity(_CBC_PATH, actual_binary, executable=True)
    entry = expected["solver"]
    observed = identity["binary"]
    _need(observed["sha256"] == entry["sha256"] and observed["mode"] == entry["mode"] and
          observed["uid"] == entry["uid"] and identity["gid"] == entry["gid"] and
          identity["links"] == entry["links"], "QUALIFIED_SOLVER_ENTRY_MISMATCH")
    return selection, _json(identity), _json(producers)


@dataclass(frozen=True)
class _Guard:
    _expected: bytes
    _native_input: bytes
    _selection: bytes
    _identity: bytes
    _producers: bytes
    _solver: object = field(compare=False, repr=False)

    def verify_unchanged(self, decision_trace, solver, config_bytes, native_input):
        """Call after the original solve and again immediately before output."""
        _need(solver is self._solver, "SOLVER_OBJECT_REPLACED")
        _need(_input_snapshot(native_input) == self._native_input, "ADMISSION_INPUT_CHANGED")
        expected = json.loads(self._expected)
        selection, identity, producers = _observe(expected, decision_trace, solver, config_bytes)
        _need(selection == self._selection and identity == self._identity and producers == self._producers,
              "RUNTIME_SOLVER_BINDING_CHANGED")
        return {"schema": "one-drs-runtime-solver-proof/v1",
                "automation_qualification_sha256": expected["qualification_sha256"],
                "runtime_manifest_sha256": expected["runtime_manifest_sha256"],
                "config_sha256": expected["config_sha256"],
                "python_expected_binding_sha256": _hash(self._expected),
                "admission_input": json.loads(self._native_input),
                "solver_class": _CLASS, "selection": json.loads(self._selection),
                "solver_identity": json.loads(self._identity),
                "producer_file_identities": json.loads(self._producers),
                "solver_binding_verified": True, "full_runtime_verified": False,
                "solver_execution_claimed": False, "production_authorization_claimed": False}


def capture(expected, decision_trace, solver, config_bytes, native_input):
    """Capture the actual pre-solve binding; none of the paths is caller chosen."""
    expected_bytes = _expected_snapshot(expected)
    admission = _input_snapshot(native_input)
    selection, identity, producers = _observe(json.loads(expected_bytes), decision_trace, solver, config_bytes)
    return _Guard(expected_bytes, admission, selection, identity, producers, solver)
