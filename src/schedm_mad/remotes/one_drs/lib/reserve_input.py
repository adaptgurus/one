"""Parse only the input identity emitted by the native scheduler snapshot.

The daemon owns the input digest and nonce correlation. The Python optimizer
never reconstructs the C++ canonical inventory and never refreshes a stale token.
"""
from dataclasses import dataclass
import re
import xml.etree.ElementTree as ET
from lib.models.admission import AdmissionInput


@dataclass(frozen=True)
class NativeReserveInput:
    binding: AdmissionInput
    background_ids: frozenset[int]
    recovery_only: bool
    policy: dict[str, object]


def _scalar_fields(node, names):
    if node.attrib or len(node) != len(names):
        raise ValueError("Invalid native reserve input fields")
    result = {}
    for child in node:
        if child.tag not in names or child.tag in result or child.attrib or len(child):
            raise ValueError("Invalid or duplicate native reserve input field")
        result[child.tag] = child.text or ""
    if set(result) != set(names):
        raise ValueError("Incomplete native reserve input")
    return result


def reserve_input(data: bytes, mode: str) -> NativeReserveInput | None:
    if b"<!DOCTYPE" in data or b"<!ENTITY" in data:
        raise ValueError("DTD is not allowed in native scheduler input")
    root = ET.fromstring(data)
    if root.tag != "SCHEDULER_DRIVER_ACTION":
        raise ValueError("Invalid native scheduler input root")
    tokens = root.findall("ONE_DRS_ADMISSION")
    if not tokens:
        return None
    if len(tokens) != 1:
        raise ValueError("Duplicate native reserve input binding")
    fields = _scalar_fields(tokens[0], {"NONCE", "EPOCH", "INPUT_SHA256", "INSTANCE", "MODE", "RESOURCE_ID"})
    if not all(re.fullmatch(r"[0-9a-f]{64}", fields[key]) for key in ("NONCE", "EPOCH", "INPUT_SHA256", "INSTANCE")):
        raise ValueError("Invalid native reserve input identity")
    expected_mode = mode.upper()
    if expected_mode not in {"PLACE", "OPTIMIZE"} or fields["MODE"] != expected_mode:
        raise ValueError("Native reserve input mode mismatch")
    if not re.fullmatch(r"-1|0|[1-9][0-9]*", fields["RESOURCE_ID"]):
        raise ValueError("Invalid native reserve resource identity")
    resource_id = int(fields["RESOURCE_ID"])
    if resource_id > 2147483647 or (expected_mode == "PLACE" and resource_id != -1) or (expected_mode == "OPTIMIZE" and resource_id < 0):
        raise ValueError("Native reserve transport resource mismatch")
    contexts = root.findall("ONE_DRS_CONTEXT")
    if len(contexts) != 1 or contexts[0].attrib or len(contexts[0]) != 2:
        raise ValueError("Missing or malformed native placement context")
    context = contexts[0]
    recovery = context.findall("RECOVERY_ONLY")
    background = context.findall("BACKGROUND_VMS")
    if len(recovery) != 1 or len(background) != 1 or recovery[0].attrib or len(recovery[0]) or background[0].attrib:
        raise ValueError("Invalid native placement context fields")
    if recovery[0].text not in {"0", "1"} or (expected_mode != "PLACE" and recovery[0].text != "0"):
        raise ValueError("Invalid native recovery-only context")
    ids = []
    for node in background[0]:
        if node.tag != "ID" or node.attrib or len(node) or not re.fullmatch(r"0|[1-9][0-9]*", node.text or ""):
            raise ValueError("Invalid native resident context identity")
        vid = int(node.text)
        if vid > 2147483647:
            raise ValueError("Native resident context identity out of range")
        ids.append(vid)
    if len(ids) != len(set(ids)) or (expected_mode != "PLACE" and ids):
        raise ValueError("Duplicate or unexpected native resident context")
    vm_ids = {node.findtext("ID") for node in root.findall("VM_POOL/VM")}
    required_ids = {node.findtext("ID") for node in root.findall("REQUIREMENTS/VM")}
    if any(str(vid) not in vm_ids or str(vid) not in required_ids for vid in ids):
        raise ValueError("Native resident context lacks exact inventory or eligibility")
    return NativeReserveInput(
        AdmissionInput(fields["NONCE"], fields["EPOCH"], fields["INPUT_SHA256"], fields["INSTANCE"], expected_mode, resource_id),
        frozenset(ids), recovery[0].text == "1", _native_policy(root),
    )

# These hard fields must come from the fenced native cluster snapshot. Soft
# optimizer weights may still use its local configuration. A global YAML
# setting must never silently replace or weaken approved native protection.
_POLICY_BOOL = {"ENABLED", "FAILURE_DOMAIN_SPREAD", "REQUIRE_FAILURE_DOMAIN_LABELS", "COMBINED_FAILURE_MODES"}
_POLICY_NONNEGATIVE = {"HOST_FAILURE_TOLERANCE", "FAILURE_DOMAIN_TOLERANCE"}
_POLICY_POSITIVE = {"MIN_HEALTHY_HOSTS", "MAX_FAILURE_SCENARIOS"}
_POLICY_PERCENT = {"CPU_RESERVE_PERCENT", "MEMORY_RESERVE_PERCENT"}
_POLICY_FIELDS = _POLICY_BOOL | _POLICY_NONNEGATIVE | _POLICY_POSITIVE | _POLICY_PERCENT | {"MAX_GROUP_MIGRATIONS"}


def _native_policy(root) -> dict[str, object]:
    clusters = root.findall("CLUSTER_POOL/CLUSTER")
    if not clusters:
        raise ValueError("Native reserve input has no authoritative cluster policy")
    policies = []
    seen = set()
    for cluster in clusters:
        cid = cluster.findtext("ID")
        if cid is None or not re.fullmatch(r"0|[1-9][0-9]*", cid) or cid in seen:
            raise ValueError("Native reserve input has ambiguous cluster policy identity")
        seen.add(cid)
        vectors = cluster.findall("TEMPLATE/ONE_DRS")
        if len(vectors) != 1:
            raise ValueError("Explicit native cluster ONE_DRS/ENABLED=YES or NO is required")
        values = {}
        for child in vectors[0]:
            if child.tag not in _POLICY_FIELDS:
                continue
            if child.tag in values or child.attrib or len(child):
                raise ValueError("Duplicate or malformed native resilience policy field")
            # Native templates retain caller case; their YES/NO boolean
            # semantics are case insensitive. Preserve the exact input digest
            # while interpreting these values exactly as the native authority.
            value = (child.text or "").strip()
            values[child.tag] = value.upper() if child.tag in _POLICY_BOOL else value
        if values.get("ENABLED") not in {"YES", "NO"}:
            raise ValueError("Explicit native cluster ONE_DRS/ENABLED=YES or NO is required")
        if values["ENABLED"] == "NO":
            policies.append({"ENABLED": False})
            continue
        if set(values) != _POLICY_FIELDS:
            missing = sorted(_POLICY_FIELDS - set(values))
            raise ValueError("Protected native policy must explicitly preserve every hard field; missing: " + ", ".join(missing))
        result = {}
        for name, value in values.items():
            if name in _POLICY_BOOL:
                if value not in {"YES", "NO"}:
                    raise ValueError("Invalid native resilience boolean: " + name)
                result[name] = value == "YES"
            elif name in _POLICY_PERCENT:
                if not re.fullmatch(r"(?:[0-9]|[1-9][0-9])(?:\.[0-9]+)?", value):
                    raise ValueError("Invalid native reserve percentage: " + name)
                result[name] = float(value)
                if not 0 <= result[name] < 100:
                    raise ValueError("Invalid native reserve percentage: " + name)
            else:
                pattern = r"-1|0|[1-9][0-9]*" if name == "MAX_GROUP_MIGRATIONS" else r"0|[1-9][0-9]*"
                if not re.fullmatch(pattern, value) or int(value) > 2147483647:
                    raise ValueError("Invalid native resilience integer: " + name)
                result[name] = int(value)
                if name in _POLICY_POSITIVE and result[name] < 1:
                    raise ValueError("Invalid native resilience positive field: " + name)
        policies.append(result)
    if any(policy != policies[0] for policy in policies[1:]):
        raise ValueError("Native reserve input spans inconsistent protected cluster policies")
    return policies[0]
