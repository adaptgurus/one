"""Strict native-owned production context; safe to import before native packages.

Parsing is not authorization. The daemon must generate this block before the
existing admission input hash and require its exact qualification at response
acceptance. This module uses only the standard library and performs no I/O.
"""
import re
import xml.etree.ElementTree as ET

_FIELDS = ("VERSION", "PROFILE", "QUALIFICATION_SHA256", "RUNTIME_MANIFEST_SHA256",
           "CONFIG_SHA256", "INTERPRETER", "PYTHON_LIBRARY", "ENTRYPOINT", "SOLVER")
_ENTRY_FIELDS = ("PATH", "TYPE", "SHA256", "MODE", "UID", "GID", "LINKS")
_PATHS = {
    "INTERPRETER": "/usr/bin/python3.12",
    "PYTHON_LIBRARY": "/usr/lib64/libpython3.12.so.1.0",
    "ENTRYPOINT": "/var/lib/one/remotes/scheduler/one_drs/optimize",
    "SOLVER": "/usr/lib/one/python/pulp/solverdir/cbc/linux/i64/cbc",
}


class AutomationContextError(ValueError):
    pass


def _need(value, code):
    if not value:
        raise AutomationContextError(code)


class _NativeBuilder(ET.TreeBuilder):
    def doctype(self, name, pubid, system):
        raise AutomationContextError("NATIVE_CONTEXT_DTD_REFUSED")


def _space(value):
    return value is None or not value or value.isspace()


def _children(node, names):
    _need(not node.attrib and _space(node.text) and _space(node.tail) and
          tuple(child.tag for child in node) == names, "NATIVE_CONTEXT_SHAPE")
    _need(all(_space(child.tail) for child in node), "NATIVE_CONTEXT_MIXED_CONTENT")
    return list(node)


def _scalar(node):
    _need(type(node.tag) is str and not node.attrib and not len(node) and
          type(node.text) is str and _space(node.tail), "NATIVE_CONTEXT_SCALAR")
    return node.text


def _digest(value):
    _need(re.fullmatch(r"[0-9a-f]{64}", value) is not None, "NATIVE_CONTEXT_DIGEST")
    return value


def _integer(value, lower, upper):
    _need(re.fullmatch(r"0|[1-9][0-9]*", value) is not None and len(value) <= 10,
          "NATIVE_CONTEXT_INTEGER")
    result = int(value)
    _need(lower <= result <= upper, "NATIVE_CONTEXT_INTEGER_RANGE")
    return result


def _entry(node, kind):
    fields = dict(zip(_ENTRY_FIELDS, (_scalar(child) for child in _children(node, _ENTRY_FIELDS))))
    _need(fields["PATH"] == _PATHS[kind] and fields["TYPE"] == "FILE", "NATIVE_CONTEXT_FIXED_FILE")
    return {"path": fields["PATH"], "type": "FILE", "sha256": _digest(fields["SHA256"]),
            "mode": _integer(fields["MODE"], 0, 0o7777),
            "uid": _integer(fields["UID"], 0, 4294967295),
            "gid": _integer(fields["GID"], 0, 4294967295),
            "links": _integer(fields["LINKS"], 1, 32768)}


def parse_context(original_data):
    """Return None for absent legacy context, otherwise its exact typed values."""
    _need(type(original_data) is bytes and len(original_data) > 0, "NATIVE_CONTEXT_INPUT_SIZE")
    try:
        parser = ET.XMLParser(target=_NativeBuilder(insert_comments=True, insert_pis=True))
        root = ET.fromstring(original_data, parser=parser)
    except ET.ParseError as error:
        raise AutomationContextError("NATIVE_CONTEXT_XML_INVALID") from error
    _need(root.tag == "SCHEDULER_DRIVER_ACTION", "NATIVE_CONTEXT_ROOT")
    contexts = root.findall("ONE_DRS_AUTOMATION_CONTEXT")
    if not contexts:
        return None
    # The bound follows native quality input custody plus the admission token.
    # An absent legacy context does not acquire a new request-size restriction.
    _need(len(original_data) <= 16 * 1024 * 1024 + 4096, "NATIVE_CONTEXT_INPUT_SIZE")
    _need(len(contexts) == 1 and not root.attrib, "NATIVE_CONTEXT_DUPLICATE_OR_ROOT_ATTRIBUTES")
    nodes = _children(contexts[0], _FIELDS)
    values = [_scalar(node) for node in nodes[:5]]
    _need(values[0] == "1" and values[1] == "EL9_PY312_V1", "NATIVE_CONTEXT_PROFILE")
    result = {"version": 1, "profile": values[1],
              "qualification_sha256": _digest(values[2]),
              "runtime_manifest_sha256": _digest(values[3]),
              "config_sha256": _digest(values[4])}
    for node, kind in zip(nodes[5:], _FIELDS[5:]):
        result[kind.lower()] = _entry(node, kind)
    return result
