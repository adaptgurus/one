"""Fresh fixed-path source fixture; mounted as optimize only in a private namespace.

Synthetic expected identities exercise observation/refusal, never release authority.
"""
import sys
sys.dont_write_bytecode = True
sys.path[:] = ["/usr/lib64/python3.12", "/usr/lib64/python3.12/lib-dynload",
               "/var/lib/one/remotes/scheduler/one_drs", "/usr/lib/one/python"]

import base64
import json
import os
import types
import importlib.machinery as machinery
from native_automation_context import parse_context
from native_automation_startup import NativeStartupGuard, NativeStartupError


original = base64.b64decode(sys.stdin.buffer.read(), validate=True)
context = parse_context(original)
guard = NativeStartupGuard(context, original, __file__)
# The same actual native/dependency imports as the parser path, after guard claim.
from lib.optimizer_parser import OptimizerParser
before = guard.verify_imports()
case, private_source = sys.argv[1:]
context_path = private_source + "/native_automation_context.py"

if case == "stable-full-imports":
    assert guard.verify_imports() == before
elif case == "original-input-and-context-binding":
    assert guard.matches_context(context, original)
    assert not guard.matches_context(context, original + b"\n")
    changed = json.loads(json.dumps(context))
    changed["qualification_sha256"] = "0" * 64
    assert not guard.matches_context(changed, original)
    assert guard.verify_imports() == before
else:
    if case == "unexpected-fileless-module":
        sys.modules["guard_unapproved"] = types.ModuleType("guard_unapproved")
    elif case == "forged-builtin-module":
        module = types.ModuleType("guard_unapproved")
        module.__spec__ = machinery.ModuleSpec("guard_unapproved", machinery.BuiltinImporter, origin="built-in")
        sys.modules[module.__name__] = module
    elif case == "forged-frozen-loader":
        module = types.ModuleType("guard_unapproved")
        module.__spec__ = machinery.ModuleSpec("guard_unapproved", object(), origin="frozen")
        sys.modules[module.__name__] = module
    elif case == "forged-namespace-loader":
        module = types.ModuleType("guard_unapproved")
        module.__spec__ = machinery.ModuleSpec("guard_unapproved", object(), is_package=True)
        module.__spec__.submodule_search_locations = ["/var/lib/one/remotes/scheduler/one_drs"]
        sys.modules[module.__name__] = module
    elif case == "replaced-expat-alias":
        sys.modules["pyexpat.errors"] = types.ModuleType("pyexpat.errors")
    elif case == "foreign-search-path":
        sys.path.append("/tmp")
    elif case == "foreign-file-module":
        module = types.ModuleType("guard_unapproved")
        module.__file__ = "/tmp/guard-unapproved.py"
        sys.modules[module.__name__] = module
    elif case == "changed-meta-importer":
        sys.meta_path.append(object())
    elif case == "changed-path-loader":
        sys.path_hooks[1] = lambda value: None
    elif case == "nested-custom-finder":
        sys.path_importer_cache["/var/lib/one/remotes/scheduler/one_drs/lib"] = object()
    elif case in ("changed-observed-source", "removed-module-source-still-bound"):
        if case == "removed-module-source-still-bound":
            del sys.modules["native_automation_context"]
        with open(context_path, "ab") as file:
            file.write(b"\n# owned source mutation fixture\n")
    elif case == "replaced-source-symlink":
        os.unlink(context_path)
        os.symlink(private_source + "/native_automation_startup.py", context_path)
    elif case == "new-bytecode-cache":
        cache = sys.modules["native_automation_context"].__cached__
        relative = cache.removeprefix("/var/lib/one/remotes/scheduler/one_drs/")
        assert relative != cache
        local_cache = private_source + "/" + relative
        os.makedirs(os.path.dirname(local_cache), exist_ok=True)
        with open(local_cache, "xb") as file:
            file.write(b"unapproved cache fixture")
    elif case == "changed-environment":
        os.environ["PYTHONPATH"] = "/tmp"
    elif case == "changed-runtime-prefix":
        sys.prefix = "/tmp"
    else:
        raise AssertionError(case)
    try:
        guard.verify_imports()
    except (NativeStartupError, OSError):
        pass
    else:
        raise AssertionError("unsupported state was accepted: " + case)
print(json.dumps({"case": case, "passed": True, "before": before,
                  "synthetic_expected_identity": True, "authority_claimed": False}, sort_keys=True))
