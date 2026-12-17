"""Parse only the input identity emitted by the native scheduler snapshot.

The daemon owns the input digest and nonce correlation. The Python optimizer
never reconstructs the C++ canonical inventory and never refreshes a stale token.
"""
from dataclasses import dataclass
import math
import re
import xml.etree.ElementTree as ET
from lib.models.admission import AdmissionInput
from lib.vmgroup_recovery import reconcile_groups


class MissingReservePolicyFields(ValueError):
    """A protected cluster snapshot lacks mandatory admission fields."""


@dataclass(frozen=True)
class StrandedResident:
    vm_id: int
    host_id: int
    cpu_units: int
    memory_kib: int


@dataclass(frozen=True)
class NativeReserveInput:
    binding: AdmissionInput
    background_ids: frozenset[int]
    recovery_only: bool
    policy: dict[str, object]
    stranded: tuple[StrandedResident, ...] = ()
    unplaced_group_ids: frozenset[int] = frozenset()
    live_pinned_ids: frozenset[int] = frozenset()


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
    if len(contexts) != 1 or contexts[0].attrib:
        raise ValueError("Missing or malformed native placement context")
    context = contexts[0]
    context_fields = [node.tag for node in context]
    if context_fields.count("LIVE_PINNED_VMS") > 1:
        raise ValueError("Duplicate native live pinning context")
    if "LIVE_PINNED_VMS" in context_fields:
        if context_fields.index("LIVE_PINNED_VMS") != 2:
            raise ValueError("Reordered native live pinning context")
        context_fields.remove("LIVE_PINNED_VMS")
    if context_fields not in (
        ["RECOVERY_ONLY", "BACKGROUND_VMS"],
        ["RECOVERY_ONLY", "BACKGROUND_VMS", "STRANDED_VMS"],
        ["RECOVERY_ONLY", "BACKGROUND_VMS", "UNPLACED_GROUP_VMS"],
        ["RECOVERY_ONLY", "BACKGROUND_VMS", "STRANDED_VMS", "UNPLACED_GROUP_VMS"],
    ):
        raise ValueError("Missing or malformed native placement context")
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
    live_pinned = set()
    previous_pin = -1
    pin_node = context.find("LIVE_PINNED_VMS")
    if pin_node is not None:
        if pin_node.attrib or len(pin_node) > 65536:
            raise ValueError("Invalid native live pinning scope")
        by_id = {v.findtext("ID"): v for v in root.findall("VM_POOL/VM")}
        for node in pin_node:
            if node.tag != "ID" or node.attrib or len(node) or not re.fullmatch(r"0|[1-9][0-9]*", node.text or ""):
                raise ValueError("Invalid native live pinning identity")
            vid = int(node.text)
            vm = by_id.get(node.text)
            if vid <= previous_pin or vid > 2147483647 or node.text not in required_ids or vm is None or (vm.findtext("STATE"), vm.findtext("LCM_STATE")) != ("3", "3"):
                raise ValueError("Native live pinning does not name an exact running resident")
            live_pinned.add(vid)
            previous_pin = vid
    policy = _native_policy(root)
    stranded_node = context.find("STRANDED_VMS")
    stranded = ()
    if stranded_node is not None:
        if expected_mode != "PLACE" or recovery[0].text != "1" or not policy["ENABLED"]:
            raise ValueError("Stranded custody is valid only in protected degraded recovery")
        stranded = _stranded_residents(root, stranded_node, required_ids, set(ids))
    unplaced = _unplaced_groups(root, context, required_ids, {vm.vm_id for vm in stranded})
    return NativeReserveInput(
        AdmissionInput(fields["NONCE"], fields["EPOCH"], fields["INPUT_SHA256"], fields["INSTANCE"], expected_mode, resource_id),
        frozenset(ids), recovery[0].text == "1", policy, stranded, unplaced, frozenset(live_pinned),
    )


def _unplaced_groups(root, context, required_ids, stranded_ids):
    nodes = context.findall("UNPLACED_GROUP_VMS")
    if not nodes:
        return frozenset()
    if len(nodes) != 1 or nodes[0].attrib or not len(nodes[0]) or len(nodes[0]) > 4096:
        raise ValueError("Invalid unplaced native VMGroup inventory")
    result, previous = set(), -1
    by_id = {vm.findtext("ID"): vm for vm in root.findall("VM_POOL/VM")}
    for item in nodes[0]:
        if item.tag != "ID" or item.attrib or len(item) or not re.fullmatch(r"0|[1-9][0-9]*", item.text or ""):
            raise ValueError("Invalid unplaced native VMGroup member")
        vid = int(item.text)
        vm = by_id.get(item.text)
        if (vid <= previous or vid > 2147483647 or vid in stranded_ids or
                item.text in required_ids or vm is None or vm.find("TEMPLATE/VMGROUP") is None or
                # INIT, PENDING, HOLD, STOPPED, DONE, UNDEPLOYED,
                # CLONING, CLONING_FAILURE; POWEROFF remains placed.
                vm.findtext("STATE") not in {"0", "1", "2", "4", "6", "9", "10", "11"}):
            raise ValueError("Unplaced native VMGroup member has conflicting active demand")
        previous = vid
        histories = vm.findall("HISTORY_RECORDS/HISTORY")
        if histories:
            sequences = [int(h.findtext("SEQ") or "-1") for h in histories]
            if len(sequences) != len(set(sequences)) or min(sequences) < 0:
                raise ValueError("Ambiguous unplaced native VMGroup history")
            latest = histories[sequences.index(max(sequences))]
            if not re.fullmatch(r"[1-9][0-9]*", latest.findtext("ETIME") or ""):
                raise ValueError("Unplaced native VMGroup member still has open history")
        result.add(vid)
    reconcile_groups(root, stranded_ids)
    return frozenset(result)


def _stranded_residents(root, node, required_ids, background_ids):
    # The native message and its digest are issued by oned after exact fresh
    # physical-fence/history verification. Never infer a stranded VM from
    # ordinary XML inventory, host ERROR alone, or the optimizer's failure.
    if node.attrib or not len(node) or len(node) > 4096:
        raise ValueError("Invalid native stranded VM collection")
    vms = {}
    hosts = {}
    clusters = {}
    for target, xpath in ((vms, "VM_POOL/VM"), (hosts, "HOST_POOL/HOST"),
                          (clusters, "CLUSTER_POOL/CLUSTER")):
        for item in root.findall(xpath):
            ident = item.findtext("ID")
            if not re.fullmatch(r"0|[1-9][0-9]*", ident or "") or ident in target:
                raise ValueError("Ambiguous native stranded inventory identity")
            target[ident] = item

    # The existing C++ snapshot serializes the verified exact affected members
    # for each source. This index is not a replacement signature verifier.
    fences = root.findall("ONE_DRS_FENCED_RECOVERY")
    if len(fences) != 1:
        raise ValueError("Stranded resident lacks native fence custody")
    fenced = {}
    for source in fences[0].findall("SOURCE"):
        hid = source.findtext("HOST_ID")
        claim = source.findtext("CLAIM_SHA256")
        if not re.fullmatch(r"0|[1-9][0-9]*", hid or "") or hid in fenced or not re.fullmatch(r"[0-9a-f]{64}", claim or ""):
            raise ValueError("Ambiguous native fence source")
        members = [item.text for item in source.findall("VM_IDS/ID")]
        if len(members) != len(set(members)):
            raise ValueError("Ambiguous native fence membership")
        fenced[hid] = set(members)

    def bounded_integer(value, maximum):
        if not re.fullmatch(r"0|[1-9][0-9]*", value or ""):
            raise ValueError("Invalid native stranded demand")
        number = int(value)
        if number > maximum:
            raise ValueError("Native stranded demand exceeds its bound")
        return number

    result = []
    previous = -1
    for item in node:
        if item.tag != "VM":
            raise ValueError("Invalid native stranded member")
        values = _scalar_fields(item, {"ID", "HOST_ID", "CPU_UNITS", "MEM_KIB"})
        vid = bounded_integer(values["ID"], 2**31 - 1)
        hid = bounded_integer(values["HOST_ID"], 2**31 - 1)
        cpu = bounded_integer(values["CPU_UNITS"], 2**31 - 1)
        memory = bounded_integer(values["MEM_KIB"], 2**53 - 1)
        if vid <= previous or cpu <= 0 or memory <= 0 or str(vid) in required_ids or vid in background_ids:
            raise ValueError("Stranded VM overlaps admitted demand or is unordered")
        previous = vid
        vm, host = vms.get(str(vid)), hosts.get(str(hid))
        if vm is None or host is None or vm.findtext("STATE") != "3" or vm.findtext("LCM_STATE") != "16" or host.findtext("STATE") != "3":
            raise ValueError("Stranded VM is not a native UNKNOWN on a failed source")
        histories = vm.findall("HISTORY_RECORDS/HISTORY")
        if not histories:
            raise ValueError("Stranded VM lacks native history")
        sequences = [bounded_integer(h.findtext("SEQ"), 2**31 - 1) for h in histories]
        if len(sequences) != len(set(sequences)):
            raise ValueError("Ambiguous stranded VM history")
        history = histories[sequences.index(max(sequences))]
        cid = host.findtext("CLUSTER_ID")
        cluster = clusters.get(cid)
        if (history.findtext("HID") != str(hid) or history.findtext("CID") != cid or
                cluster is None or (cluster.findtext("TEMPLATE/ONE_DRS/PRODUCTION_ONLY") or "").strip().upper() != "YES" or
                str(vid) not in {entry.text for entry in host.findall("VMS/ID")} or
                str(vid) not in fenced.get(str(hid), ())):
            raise ValueError("Stranded VM source/physical fence does not match native custody")
        try:
            template_memory = bounded_integer(vm.findtext("TEMPLATE/MEMORY"), (2**53 - 1)//1024)
            template_cpu = float(vm.findtext("TEMPLATE/CPU") or "")
        except (ValueError, OverflowError) as error:
            raise ValueError("Invalid stranded VM template demand") from error
        # Native HostShare uses float CPU ratios converted to integer percent.
        # The exact emitted integer is authoritative; allow only its usual
        # conversion rounding, never an unrelated source commitment.
        if template_memory * 1024 != memory or not math.isfinite(template_cpu) or abs(template_cpu * 100 - cpu) > 1:
            raise ValueError("Stranded VM demand differs from native template")
        result.append(StrandedResident(vid, hid, cpu, memory))
    reconcile_groups(root, {vm.vm_id for vm in result})
    return tuple(result)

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
            raise MissingReservePolicyFields("Protected native policy must explicitly preserve every hard field; missing: " + ", ".join(missing))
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
