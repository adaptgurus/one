"""Observe the fixed native production Python process and import closure.

This guard grants no authority. Native input custody, the pending admission
binding and the independently released runtime manifest remain authoritative.
The observed files do not attest historical Python code objects.
"""
import ctypes
import _imp
import hashlib
import importlib.machinery as machinery
import json
import os
import re
import stat
import sys
import types
import xml.etree.ElementTree as ET
import zipimport

from native_automation_context import parse_context


OPTIMIZER_ROOT = "/var/lib/one/remotes/scheduler/one_drs"
DEPENDENCY_ROOT = "/usr/lib/one/python"
STDLIB_ROOT = "/usr/lib64/python3.12"
SEARCH_PATH = (STDLIB_ROOT, STDLIB_ROOT + "/lib-dynload", OPTIMIZER_ROOT, DEPENDENCY_ROOT)
ENTRYPOINT = OPTIMIZER_ROOT + "/optimize"
INTERPRETER = "/usr/bin/python3.12"
PYTHON_LIBRARY = "/usr/lib64/libpython3.12.so.1.0"
ENVIRONMENT = {"PATH": "/usr/bin:/bin", "LANG": "C", "LC_ALL": "C"}
MAX_MODULES = 1024
MAX_FILES = 2048
MAX_FILE = 16 * 1024 * 1024
MAX_TOTAL = 128 * 1024 * 1024
MAX_MAPS = 2 * 1024 * 1024


class NativeStartupError(ValueError):
    pass


def _need(condition):
    if not condition:
        raise NativeStartupError("Native production startup or import binding is unavailable")


def _canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":")).encode()


def _parts(path):
    _need(type(path) is str and path.startswith("/") and len(path) <= 4096)
    parts = path[1:].split("/")
    _need(parts and all(p not in ("", ".", "..") and all(32 <= ord(c) < 127 for c in p) for p in parts))
    return parts


def _custody(value, directory):
    _need((stat.S_ISDIR(value.st_mode) if directory else stat.S_ISREG(value.st_mode))
          and value.st_uid in (0, os.geteuid()) and not value.st_mode & 0o022)
    if not directory:
        _need(1 <= value.st_nlink <= 32768 and 0 <= value.st_size <= MAX_FILE)


def _directory_stamp(value):
    return (value.st_dev, value.st_ino, value.st_uid, value.st_gid, stat.S_IMODE(value.st_mode))


def _stamp(value):
    return _directory_stamp(value) + (value.st_nlink, value.st_size, value.st_mtime_ns, value.st_ctime_ns)


def _open(path, directory=False):
    """No symlinks, unsafe ancestors, blocking special files or path override."""
    parts = _parts(path)
    fd = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    ancestors = {}
    current = ""
    try:
        for index, part in enumerate(parts):
            before = os.fstat(fd)
            _custody(before, True)
            ancestors[current or "/"] = _directory_stamp(before)
            flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK
            if index < len(parts) - 1 or directory:
                flags |= os.O_DIRECTORY
            child = os.open(part, flags, dir_fd=fd)
            try:
                _need(_directory_stamp(os.fstat(fd)) == _directory_stamp(before))
            except BaseException:
                os.close(child)
                raise
            os.close(fd)
            fd = child
            current += "/" + part
        _custody(os.fstat(fd), directory)
        return fd, ancestors
    except BaseException:
        os.close(fd)
        raise


def _file(path):
    fd, ancestors = _open(path)
    try:
        before = os.fstat(fd)
        digest = hashlib.sha256()
        total = 0
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            total += len(chunk)
            _need(total <= MAX_FILE)
            digest.update(chunk)
        after = os.fstat(fd)
        _custody(after, False)
        _need(_stamp(before) == _stamp(after) and total == before.st_size)
        value = {"path": path, "type": "FILE", "sha256": digest.hexdigest(),
                 "mode": stat.S_IMODE(before.st_mode), "uid": before.st_uid,
                 "gid": before.st_gid, "links": before.st_nlink,
                 "device": before.st_dev, "inode": before.st_ino, "bytes": total,
                 "mtime_ns": before.st_mtime_ns, "ctime_ns": before.st_ctime_ns}
    finally:
        os.close(fd)
    # Reopen the named file after hashing. A renamed/replaced path must not
    # silently acquire the identity of the old descriptor.
    fd, again = _open(path)
    try:
        _need(_stamp(os.fstat(fd)) == _stamp(before) and again == ancestors)
    finally:
        os.close(fd)
    return value, ancestors


def _under(path, root):
    return path == root or path.startswith(root + "/")


def _input_digest(data):
    root = ET.fromstring(data, parser=ET.XMLParser(target=ET.TreeBuilder(insert_comments=True, insert_pis=True)))
    tokens = root.findall("ONE_DRS_ADMISSION")
    names = {"NONCE", "EPOCH", "INPUT_SHA256", "INSTANCE", "MODE", "RESOURCE_ID"}
    _need(len(tokens) == 1 and not tokens[0].attrib and len(tokens[0]) == 6)
    _need(tokens[0].text is None or not tokens[0].text.strip())
    values = {}
    for child in tokens[0]:
        _need(child.tag in names and child.tag not in values and not child.attrib and not len(child))
        _need(child.tail is None or not child.tail.strip())
        values[child.tag] = child.text or ""
    _need(set(values) == names and values["MODE"] == "OPTIMIZE")
    _need(all(re.fullmatch(r"[0-9a-f]{64}", values[n]) for n in ("NONCE", "EPOCH", "INPUT_SHA256", "INSTANCE")))
    _need(re.fullmatch(r"0|[1-9][0-9]{0,9}", values["RESOURCE_ID"]) is not None
          and int(values["RESOURCE_ID"]) <= 2147483647)
    return values["INPUT_SHA256"]


def _standard_hooks():
    _need(tuple(sys.meta_path) == (machinery.BuiltinImporter, machinery.FrozenImporter, machinery.PathFinder))
    wanted = machinery.FileFinder.path_hook(
        (machinery.ExtensionFileLoader, machinery.EXTENSION_SUFFIXES),
        (machinery.SourceFileLoader, machinery.SOURCE_SUFFIXES),
        (machinery.SourcelessFileLoader, machinery.BYTECODE_SUFFIXES))
    _need(len(sys.path_hooks) == 2 and sys.path_hooks[0] is zipimport.zipimporter)
    actual = sys.path_hooks[1]
    _need(type(actual) is types.FunctionType and actual.__code__ is wanted.__code__
          and tuple(c.cell_contents for c in actual.__closure__) ==
          tuple(c.cell_contents for c in wanted.__closure__))


class NativeStartupGuard:
    """One original input, fixed runtime and monotonically retained file set."""
    __slots__ = ("_context", "_raw_digest", "_input", "_files", "_ancestors", "_missing_caches",
                 "_hooks", "_image", "_entrypoint", "_initialized")

    def __init__(self, context, original_data, entrypoint):
        _need(type(original_data) is bytes and 0 < len(original_data) <= 16 * 1024 * 1024 + 4096)
        parsed = parse_context(original_data)
        _need(parsed is not None and _canonical(parsed) == _canonical(context))
        _need(entrypoint == ENTRYPOINT)
        self._context = _canonical(parsed)
        self._raw_digest = hashlib.sha256(original_data).digest()
        self._input = _input_digest(original_data)
        self._files, self._ancestors, self._missing_caches = {}, {}, set()
        self._hooks = tuple(sys.path_hooks)
        self._entrypoint = entrypoint
        self._initialized = False
        self._environment()
        # This check occurs before the first native/third-party import. Loading
        # them earlier cannot be retroactively qualified by creating a guard.
        _need(not any(name == prefix or name.startswith(prefix + ".")
                      for name in sys.modules for prefix in ("lib", "pulp", "xsdata", "yaml", "typing_extensions")))
        for field, path in (("interpreter", INTERPRETER), ("python_library", PYTHON_LIBRARY), ("entrypoint", ENTRYPOINT)):
            identity = self._observe(path)
            _need(all(identity[key] == value for key, value in parsed[field].items()))
        _need(os.path.samefile("/proc/self/exe", INTERPRETER) and sys.executable == INTERPRETER)
        self._image = self._loaded_python_image()
        self._initialized = True
        self.verify_imports()

    def _environment(self):
        _need(sys.flags.isolated == 1 and sys.flags.no_site == 1 and sys.flags.no_user_site == 1
              and sys.flags.ignore_environment == 1 and sys.flags.dont_write_bytecode == 1
              and sys.flags.safe_path and sys.dont_write_bytecode is True and sys.pycache_prefix is None)
        _need(sys.version_info[:2] == (3, 12) and sys.prefix == sys.base_prefix == "/usr"
              and sys.exec_prefix == sys.base_exec_prefix == "/usr" and sys.platlibdir == "lib64")
        _need(tuple(sys.path) == SEARCH_PATH and dict(os.environ) == ENVIRONMENT)
        _need("site" not in sys.modules and "sitecustomize" not in sys.modules and "usercustomize" not in sys.modules)
        _standard_hooks()
        _need(tuple(sys.path_hooks) == self._hooks)
        _need(type(sys.path_importer_cache) is dict and len(sys.path_importer_cache) <= 4096)
        loaders = [(suffix, loader) for loader, suffixes in
                   ((machinery.ExtensionFileLoader, machinery.EXTENSION_SUFFIXES),
                    (machinery.SourceFileLoader, machinery.SOURCE_SUFFIXES),
                    (machinery.SourcelessFileLoader, machinery.BYTECODE_SUFFIXES)) for suffix in suffixes]
        for path, finder in tuple(sys.path_importer_cache.items()):
            _need(type(path) is str)
            if path == "/usr/lib64/python312.zip":
                _need(finder is None and not os.path.lexists(path))
                continue
            if path == ENTRYPOINT:
                # CPython checks whether the script is an importable archive
                # and caches the ordinary script's negative finder result.
                # This exact file is bound to the native entry identity below.
                _need(finder is None)
                self._observe(path)
                continue
            _need(any(_under(path, root) for root in SEARCH_PATH))
            _parts(path)
            if finder is None:
                _need(not os.path.lexists(path))
                continue
            _need(type(finder) is machinery.FileFinder and finder.path == path
                  and finder._loaders == loaders
                  and getattr(finder.find_spec, "__func__", None) is machinery.FileFinder.find_spec
                  and getattr(finder.find_spec, "__self__", None) is finder)
            fd, ancestors = _open(path, directory=True)
            os.close(fd)
            self._remember_ancestors(ancestors)
        for root in SEARCH_PATH:
            finder = sys.path_importer_cache.get(root)
            if root in sys.path_importer_cache:
                _need(type(finder) is machinery.FileFinder and finder.path == root)
            fd, ancestors = _open(root, directory=True)
            try:
                observed = _directory_stamp(os.fstat(fd))
                if root in self._ancestors:
                    _need(self._ancestors[root] == observed)
                self._ancestors[root] = observed
                self._remember_ancestors(ancestors)
            finally:
                os.close(fd)
        # Native pre-spawn/current verification also binds this absence. It is
        # removed from sys.path before imports, so no later zip can enter it.
        try:
            os.lstat("/usr/lib64/python312.zip")
        except FileNotFoundError:
            pass
        else:
            _need(False)

    def _remember_ancestors(self, ancestors):
        for path, stamp in ancestors.items():
            if path in self._ancestors:
                _need(self._ancestors[path] == stamp)
            self._ancestors[path] = stamp

    def _observe(self, path):
        value, ancestors = _file(path)
        self._remember_ancestors(ancestors)
        if path in self._files:
            _need(self._files[path] == value)
        self._files[path] = value
        _need(len(self._files) <= MAX_FILES and sum(v["bytes"] for v in self._files.values()) <= MAX_TOTAL)
        return value

    def _loaded_python_image(self):
        address = ctypes.cast(ctypes.pythonapi.Py_GetVersion, ctypes.c_void_p).value
        _need(address is not None)
        with open("/proc/self/maps", "rb") as stream:
            raw = stream.read(MAX_MAPS + 1)
        _need(len(raw) <= MAX_MAPS)
        matches = []
        for line in raw.decode("utf-8").splitlines():
            fields = line.split(None, 5)
            if len(fields) != 6:
                continue
            low, high = (int(value, 16) for value in fields[0].split("-", 1))
            if low <= address < high:
                matches.append((low, fields))
        _need(len(matches) == 1)
        low, fields = matches[0]
        _need("x" in fields[1] and fields[5] == PYTHON_LIBRARY)
        value = self._observe(PYTHON_LIBRARY)
        major, minor = (int(x, 16) for x in fields[3].split(":"))
        _need(value["device"] == os.makedev(major, minor) and value["inode"] == int(fields[4]))
        return {"sha256": value["sha256"], "device": value["device"], "inode": value["inode"],
                "symbol_file_offset": address - low + int(fields[2], 16)}

    def matches_context(self, context, original_data):
        try:
            return (type(original_data) is bytes and self._initialized and _canonical(context) == self._context
                    and hashlib.sha256(original_data).digest() == self._raw_digest)
        except (TypeError, ValueError):
            return False

    def verify_imports(self):
        _need(self._initialized)
        self._environment()
        _need(os.path.samefile("/proc/self/exe", INTERPRETER) and sys.executable == INTERPRETER)
        _need(self._loaded_python_image() == self._image)
        for path in tuple(self._files):
            self._observe(path)
        for path in self._missing_caches:
            _need(not os.path.lexists(path))
        modules = tuple(sys.modules.items())
        _need(len(modules) <= MAX_MODULES)
        observed, virtual = {}, []
        for name, module in sorted(modules):
            if module is None:
                continue
            path = getattr(module, "__file__", None)
            spec = getattr(module, "__spec__", None)
            origin = getattr(spec, "origin", None)
            if type(path) is str:
                _need(any(_under(path, root) for root in SEARCH_PATH))
                if name == "__main__":
                    _need(path == ENTRYPOINT and spec is None)
                elif origin == "frozen":
                    _need(getattr(spec, "loader", None) is machinery.FrozenImporter
                          and _imp.is_frozen(spec.name) and sys.modules.get(spec.name) is module)
                else:
                    loader = getattr(spec, "loader", None)
                    _need(origin == path and type(loader) in
                          (machinery.SourceFileLoader, machinery.SourcelessFileLoader, machinery.ExtensionFileLoader)
                          and loader.path == path and loader.name == spec.name == name
                          and getattr(module, "__loader__", None) is loader)
                observed[name] = self._observe(path)["sha256"]
                cached = getattr(module, "__cached__", None)
                if cached is not None:
                    _need(type(cached) is str and any(_under(cached, root) for root in SEARCH_PATH))
                    if os.path.lexists(cached):
                        self._observe(cached)
                    else:
                        self._missing_caches.add(cached)
            elif origin == "built-in":
                _need(type(module) is types.ModuleType and spec.name == name
                      and getattr(spec, "loader", None) is machinery.BuiltinImporter
                      and getattr(module, "__loader__", None) is machinery.BuiltinImporter
                      and name in sys.builtin_module_names and _imp.is_builtin(name))
                observed[name] = origin
            elif origin == "frozen":
                _need(type(module) is types.ModuleType and getattr(spec, "loader", None) is machinery.FrozenImporter
                      and getattr(module, "__loader__", None) is machinery.FrozenImporter
                      and _imp.is_frozen(spec.name) and sys.modules.get(spec.name) is module)
                observed[name] = origin
            elif name in ("typing.io", "typing.re"):
                _need(getattr(sys.modules["typing"], name.rsplit(".", 1)[1]) is module)
                observed[name] = "stdlib typing virtual alias"
            elif name in ("pyexpat.errors", "pyexpat.model", "xml.parsers.expat.errors", "xml.parsers.expat.model"):
                # CPython's bound pyexpat extension exports these exact module
                # objects, and xml.parsers.expat registers aliases for them.
                # The extension file is measured separately in this inventory.
                _need(getattr(sys.modules.get("pyexpat"), name.rsplit(".", 1)[1], None) is module)
                observed[name] = "stdlib pyexpat virtual alias"
            elif name == "cython_runtime":
                # The released PyYAML extension creates this fileless module.
                # Its presence is an observation, not an invented file digest.
                _need(type(module) is types.ModuleType and spec is None and
                      getattr(sys.modules.get("yaml._yaml"), "__file__", None) ==
                      DEPENDENCY_ROOT + "/yaml/_yaml.cpython-312-x86_64-linux-gnu.so")
                virtual.append(name)
            else:
                locations = list(getattr(spec, "submodule_search_locations", ()) or ())
                loader = getattr(spec, "loader", None)
                _need(locations and origin is None and type(module) is types.ModuleType
                      and type(loader) is machinery.NamespaceLoader and spec.name == name
                      and getattr(module, "__loader__", None) is loader
                      and list(getattr(module, "__path__", ())) == locations)
                for location in locations:
                    _need(type(location) is str and any(_under(location, root) for root in SEARCH_PATH))
                    fd, ancestors = _open(location, directory=True)
                    os.close(fd)
                    self._remember_ancestors(ancestors)
                parent_name = name.rpartition(".")[0]
                parent_paths = getattr(sys.modules.get(parent_name), "__path__", None) if parent_name else SEARCH_PATH
                _need(parent_paths is not None)
                expected = machinery.PathFinder.find_spec(name, parent_paths)
                _need(expected is not None and expected.loader is None and expected.origin is None
                      and list(expected.submodule_search_locations or ()) == locations)
                observed[name] = "protected namespace"
        # No file may change after its first observation, including one whose
        # module was subsequently removed from sys.modules.
        for path in tuple(self._files):
            self._observe(path)
        context = json.loads(self._context)
        return {"qualification_sha256": context["qualification_sha256"],
                "runtime_manifest_sha256": context["runtime_manifest_sha256"],
                "input_sha256": self._input,
                "import_inventory_sha256": hashlib.sha256(_canonical(self._files)).hexdigest(),
                "observed_modules": len(observed), "observed_files": len(self._files),
                "fileless_runtime_observations": virtual,
                "scope": "Observed protected file identities; native release and admission retain authority"}
