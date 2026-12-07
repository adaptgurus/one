"""One native-selected VM/destination, using the existing reserve proof engine.

This is a read-only scheduler request. It never solves a second placement,
changes protection policy, writes a native object, or executes a migration.
"""
from dataclasses import dataclass, replace
import re
import xml.etree.ElementTree as ET


@dataclass(frozen=True)
class FixedMove:
    nonce: str
    vm_id: int
    target_host_id: int
    live: bool


def fixed_request(data: bytes) -> FixedMove | None:
    if b"ONE_DRS_FIXED_MOVE" not in data:
        return None
    if len(data) > 32 * 1024 * 1024 or b"<!DOCTYPE" in data.upper() or b"<!ENTITY" in data.upper():
        raise ValueError("Invalid bounded native fixed-move input")
    root = ET.fromstring(data)
    nodes = root.findall("ONE_DRS_FIXED_MOVE")
    if root.tag != "SCHEDULER_DRIVER_ACTION" or len(nodes) != 1 or nodes[0].attrib or (nodes[0].text or "").strip():
        raise ValueError("Invalid native fixed-move envelope")
    fields = {}
    for node in nodes[0]:
        if node.tag in fields or node.attrib or len(node) or (node.tail or "").strip():
            raise ValueError("Ambiguous native fixed-move field")
        fields[node.tag] = node.text or ""
    if set(fields) != {"NONCE", "VM_ID", "TARGET_HOST_ID", "LIVE"}:
        raise ValueError("Invalid native fixed-move shape")
    if not re.fullmatch(r"[0-9a-f]{64}", fields["NONCE"]) or fields["LIVE"] not in {"0", "1"}:
        raise ValueError("Invalid native fixed-move identity")
    ids = []
    for name in ("VM_ID", "TARGET_HOST_ID"):
        value = fields[name]
        if not re.fullmatch(r"0|[1-9][0-9]{0,9}", value) or int(value) > 2**31 - 1:
            raise ValueError("Invalid native fixed-move integer")
        ids.append(int(value))
    return FixedMove(fields["NONCE"], *ids, fields["LIVE"] == "1")


def fixed_plan(parser, request: FixedMove):
    """Replace one exact native allocation; preserve every other resident."""
    from .optimizer_serializer import OptimizerSerializer

    binding = parser.checked_request
    if binding is None or binding.nonce != request.nonce or parser._reserve_input is None:
        raise ValueError("Fixed move lacks its native input correlation")
    optimizer = parser.build_optimizer()
    if parser.plan_id != binding.cluster_id or parser.plan_template_sha256 != binding.template_sha256:
        raise ValueError("Fixed move differs from native cluster policy")
    current = dict(optimizer._curr_placement)
    old = current.get(request.vm_id)
    if old is None or old.host_id == request.target_host_id or old.dstore_type != "shared" or old.dstore_id < 0:
        raise ValueError("Fixed move requires exact shared-datastore cross-host custody")
    if parser.plan_eligibility is None or (request.vm_id, request.target_host_id) not in parser.plan_eligibility:
        raise ValueError("Fixed target is outside native authorization and hard requirements")
    hosts, requirements, policy, _, background, recovery, degraded = parser._reserve_state
    if request.vm_id in background or recovery or degraded:
        raise ValueError("Fixed move cannot replace a native recovery request")
    targets = [host for host in hosts if host.id == request.target_host_id and host.healthy]
    selected = [vm for vm in requirements if vm.id == request.vm_id]
    if len(targets) != 1 or len(selected) != 1:
        raise ValueError("Fixed move lacks complete native demand and destination")
    target, vm = targets[0], selected[0]
    if vm.native_movement_restricted or vm.confidential_profile != "STANDARD":
        raise ValueError("Explicit movement of protected workload is not qualified")
    # This read-only check also applies to explicit unprotected clusters. The
    # native final test-and-reserve repeats it under the real object locks.
    committed_memory = target.committed_memory if target.committed_memory is not None else target.memory.usage
    committed_cpu = target.committed_cpu if target.committed_cpu is not None else target.cpu.usage
    if committed_memory + vm.memory > target.memory.total or committed_cpu + vm.cpu_ratio > target.cpu.total:
        raise ValueError("Fixed destination has insufficient native capacity")
    proposed = dict(current)
    proposed[request.vm_id] = replace(old, host_id=request.target_host_id)
    serializer = OptimizerSerializer(parser.plan_id, parser.plan_template_sha256,
                                    parser.plan_eligibility, binding.nonce)
    output, _ = serializer.build_optimizer_output(current, proposed)
    if len(output.action) != 1 or output.action[0].vm_id != request.vm_id:
        raise ValueError("Fixed move produced a different native action set")
    # Deliberately unchanged: exact-prefix capacity, group constraints and
    # N+K reserve remain hard. A placement waiver cannot weaken this proof.
    output.admission_proof = parser.reserve_proof(output, current, proposed)
    return serializer.render(output)


def run_fixed(data: bytes, request: FixedMove) -> str:
    from .optimizer_parser import OptimizerParser
    from .checked_request import request_binding, error_result

    class ReadOnlyParser(OptimizerParser):
        @staticmethod
        def log_vm(*args):
            pass  # Do not send a log protocol message that changes a VM row.

        @staticmethod
        def log_general(*args):
            pass

    binding = request_binding(data)
    if binding is None or binding.nonce != request.nonce:
        raise ValueError("Fixed move correlation is unavailable")
    try:
        result = fixed_plan(ReadOnlyParser(data, "optimize"), request)
    except (Exception, SystemExit):
        result = error_result(binding)
    root = ET.fromstring(result)
    ET.SubElement(root, "ONEDRS_FIXED_MOVE_NONCE").text = request.nonce
    return ET.tostring(root, encoding="unicode")
