"""Bind native reserve admission to exact emitted actions and completed prefixes.

The existing native resilience and joint-fit validators remain the proof engines.
This module neither selects placement nor changes configured protection policy.
"""
from __future__ import annotations

from collections.abc import Collection, Mapping
from dataclasses import asdict, replace
from hashlib import sha256
import re
from time import monotonic

from .mapper.model import Allocation, Capacity, HostCapacity, VMGroup, VMRequirements, VMState
from .models.plan import Plan
from .recovery_fit import EPSILON, JOINT_FIT_BUDGET_SECONDS, _validated_demand, validate_joint_recovery_fit
from .resilience import ResiliencePolicy, _eligible_survivors, validate_resilience
from .reserve_input import StrandedResident

_MAX_ACTIONS = 4096  # Native OneDRSAdmission.cc contract.
_INT_MAX = 2**31 - 1


def _refuse(message: str) -> None:
    raise ValueError("native reserve outcome refused: " + message)


def _integer(value, label: str, minimum: int = 0) -> int:
    if type(value) is not int or not minimum <= value <= _INT_MAX:
        _refuse("invalid " + label)
    return value


def _nics(items, label: str) -> dict[int, int]:
    result = {}
    for nic_id, network_id in items:
        _integer(nic_id, label + " NIC ID")
        _integer(network_id, label + " network ID")
        if nic_id in result:
            _refuse("duplicate " + label + " NIC ID")
        result[nic_id] = network_id
    return result


def _allocations(values, label: str) -> dict[int, Allocation | None]:
    pairs = values.items() if isinstance(values, Mapping) else (
        (allocation.vm_id, allocation) for allocation in values
    )
    result = {}
    for vm_id, allocation in pairs:
        _integer(vm_id, label + " VM ID")
        if vm_id in result:
            _refuse("duplicate " + label + " VM ID")
        if allocation is not None:
            if not isinstance(allocation, Allocation) or allocation.vm_id != vm_id:
                _refuse("mismatched " + label + " allocation identity")
            _integer(allocation.vm_id, label + " allocation VM ID")
            _integer(allocation.host_id, label + " host ID")
            _integer(allocation.dstore_id, label + " datastore ID", -1)
            if allocation.dstore_type not in (None, "shared", "local"):
                _refuse("invalid " + label + " datastore type")
            if not isinstance(allocation.nics, Mapping):
                _refuse("invalid " + label + " NIC mapping")
            _nics(allocation.nics.items(), label)
        result[vm_id] = allocation
    return result


def _location(allocation: Allocation) -> tuple:
    # Current native Allocation omits NIC inventory. Native input material
    # binds that inventory; mapper NIC metadata alone is not a native action.
    return allocation.host_id, allocation.dstore_id, allocation.dstore_type


def outcome_sha256(plan: Plan) -> str:
    """Exact native length-framed UTF-8 contract, including emitted NIC order."""
    _integer(plan.id, "plan ID", -1)
    if len(plan.action) > _MAX_ACTIONS:
        _refuse("native action limit exceeded")
    fields = ["one-drs-native-outcome-v1", str(plan.id), str(len(plan.action))]
    for action in plan.action:
        _integer(action.vm_id, "action VM ID")
        _integer(action.host_id, "action host ID")
        _integer(action.ds_id, "action datastore ID", -1)
        if action.operation not in ("deploy", "migrate"):
            _refuse("unsupported native operation")
        token = "" if action.eligibility_sha256 is None else action.eligibility_sha256
        if not isinstance(token, str) or (token and not re.fullmatch(r"[0-9a-f]{64}", token)):
            _refuse("invalid native eligibility token")
        nics = _nics(((nic.nic_id, nic.network_id) for nic in action.nic), "action")
        fields.extend([str(action.vm_id), action.operation, str(action.host_id),
                       str(action.ds_id), token, str(len(nics))])
        for nic_id, network_id in nics.items():
            fields.extend([str(nic_id), str(network_id)])
    framed = b"".join(
        str(len(value.encode("utf-8"))).encode("ascii") + b":"
        + value.encode("utf-8") + b";" for value in fields
    )
    return sha256(framed).hexdigest()


def _storage_target(vm: VMRequirements, allocation: Allocation) -> None:
    for requirement in vm.storage.values():
        if allocation.dstore_type == "shared":
            valid = allocation.dstore_id in requirement.shared_dstore_ids
        elif allocation.dstore_type == "local":
            valid = (requirement.local_dstore_ids is None
                     or allocation.dstore_id in requirement.local_dstore_ids.get(allocation.host_id, ()))
        else:
            valid = False
        if not valid:
            _refuse(f"VM {vm.id} target datastore is outside native requirements")


def validate_outcome(
    plan: Plan,
    current_placement,
    proposed_placement,
    hosts: Collection[HostCapacity],
    requirements: Collection[VMRequirements],
    policy: ResiliencePolicy,
    groups: Collection[VMGroup] = (),
    *,
    background_ids=frozenset(),
    recovery_ids=frozenset(),
    live_pinned_ids=frozenset(),
    degraded_recovery: bool = False,
    stranded: Collection[StrandedResident] = (),
) -> tuple[str, str]:
    """Validate output/prefixes without mutating policy or inferring custody.

    Degraded recovery retains K/reserve percentages and proves survivor fit,
    never renewed N+K protection. Uncertain facts raise ValueError.
    """
    deadline = monotonic() + JOINT_FIT_BUDGET_SECONDS
    if not isinstance(policy, ResiliencePolicy) or type(policy.enabled) is not bool:
        _refuse("invalid native resilience policy")
    policy_before = asdict(policy)

    def checkpoint():
        if asdict(policy) != policy_before:
            _refuse("configured resilience policy changed during proof")
        if monotonic() >= deadline:
            _refuse("shared proof time budget exhausted")

    hosts, requirements, groups = list(hosts), list(requirements), list(groups)
    by_host, by_vm = {}, {}
    for host in hosts:
        _integer(host.id, "host ID")
        if host.id in by_host or type(host.healthy) is not bool:
            _refuse("duplicate host or invalid health identity")
        _validated_demand(host.memory.total, f"host {host.id} memory capacity")
        _validated_demand(host.cpu.total, f"host {host.id} CPU capacity")
        by_host[host.id] = host
    for vm in requirements:
        _integer(vm.id, "requirement VM ID")
        if vm.id in by_vm or not isinstance(vm.state, VMState):
            _refuse("duplicate VM or unsupported native VM state")
        if (_validated_demand(vm.memory, f"VM {vm.id} memory") <= 0
                or _validated_demand(vm.cpu_ratio, f"VM {vm.id} CPU") <= 0):
            _refuse("nonpositive native VM demand")
        by_vm[vm.id] = vm
    for group in groups:
        if not isinstance(group, VMGroup) or type(group.affined) is not bool:
            _refuse("invalid native VMGroup")
        if not set(group.vm_ids) <= by_vm.keys():
            _refuse("VMGroup member missing from complete native requirements")

    current = _allocations(current_placement, "current")
    proposed = _allocations(proposed_placement, "proposed")
    if not current.keys() <= by_vm.keys() or proposed.keys() != by_vm.keys():
        _refuse("placement does not cover exact native requirement identities")
    for vm_id, vm in by_vm.items():
        old, new = current.get(vm_id), proposed[vm_id]
        if vm.state is VMState.PENDING:
            if old is not None:
                _refuse("PENDING VM has ambiguous current allocation")
        elif old is None:
            _refuse("resident VM lacks exact current allocation")
        for allocation in (old, new):
            if allocation is not None and allocation.host_id not in by_host:
                _refuse("allocation references host outside native inventory")
            if policy.enabled and allocation is not None and (allocation.dstore_id < 0 or allocation.dstore_type not in ("shared", "local")):
                _refuse("protected outcome requires exact resolved native datastore custody")
        if new is None and (policy.enabled or vm.state is not VMState.PENDING):
            _refuse("incomplete protected or resident proposed placement")

    background_ids, recovery_ids, live_pinned_ids = set(background_ids), set(recovery_ids), set(live_pinned_ids)
    for vm_id in background_ids | recovery_ids | live_pinned_ids:
        _integer(vm_id, "native scope VM ID")
    if not (background_ids | recovery_ids | live_pinned_ids) <= by_vm.keys() or (background_ids | live_pinned_ids) & recovery_ids:
        _refuse("invalid background/recovery identity scope")
    for vm_id in background_ids | live_pinned_ids:
        if current.get(vm_id) is None or proposed[vm_id] is None:
            _refuse("background VM lacks resident custody")
        if _location(current[vm_id]) != _location(proposed[vm_id]):
            _refuse("fixed native resident was moved")
    if degraded_recovery:
        if not policy.enabled or plan.id != -1 or not recovery_ids:
            _refuse("degraded recovery lacks explicit protected PLACE scope")
        if any(vm.state is VMState.PENDING for vm in requirements):
            _refuse("degraded recovery cannot admit new PENDING demand")
        for vm_id in recovery_ids:
            if by_vm[vm_id].state is not VMState.RESCHED or by_host[current[vm_id].host_id].healthy:
                _refuse("recovery VM is not RESCHED on an unhealthy source")
        for vm_id, allocation in current.items():
            if allocation is not None and not by_host[allocation.host_id].healthy and vm_id not in recovery_ids:
                _refuse("failed resident is outside explicit recovery batch")
    elif recovery_ids:
        _refuse("recovery identities supplied without explicit degraded mode")

    # Reconcile before projecting. Relocating modeled totals must not erase
    # an unexplained native host reservation or an omitted resident workload.
    # Stranded VMs are native-fenced UNKNOWN occupants, not destinations,
    # group members or healthy survivor demand. Preserve their original
    # failed-source commitments solely for this reconciliation.
    stranded = tuple(stranded)
    if stranded and (not degraded_recovery or len(stranded) > 4096):
        _refuse("stranded inventory is outside degraded recovery")
    seen_stranded = set()
    mem, cpu = {h: 0.0 for h in by_host}, {h: 0.0 for h in by_host}
    for vm in stranded:
        if not isinstance(vm, StrandedResident):
            _refuse("invalid stranded inventory type")
        _integer(vm.vm_id, "stranded VM ID")
        _integer(vm.host_id, "stranded source host ID")
        _integer(vm.cpu_units, "stranded source CPU", 1)
        if type(vm.memory_kib) is not int or not 0 < vm.memory_kib < 2**53:
            _refuse("invalid stranded source memory")
        if (vm.vm_id in seen_stranded or vm.vm_id in by_vm or
                vm.host_id not in by_host or by_host[vm.host_id].healthy):
            _refuse("stranded VM is duplicated, admitted or on a healthy host")
        seen_stranded.add(vm.vm_id)
        mem[vm.host_id] += vm.memory_kib / 1024
        cpu[vm.host_id] += vm.cpu_units / 100
    for vm_id, allocation in current.items():
        if allocation is not None:
            mem[allocation.host_id] += float(by_vm[vm_id].memory)
            cpu[allocation.host_id] += float(by_vm[vm_id].cpu_ratio)
    for host in hosts:
        actual_mem = _validated_demand(host.committed_memory if host.committed_memory is not None else host.memory.usage, f"host {host.id} committed memory")
        actual_cpu = _validated_demand(host.committed_cpu if host.committed_cpu is not None else host.cpu.usage, f"host {host.id} committed CPU")
        if actual_mem > mem[host.id] + EPSILON or actual_cpu > cpu[host.id] + EPSILON:
            _refuse(f"unmodeled current commitment on host {host.id}")

    digest = outcome_sha256(plan)
    actions = {}
    for action in plan.action:
        vm_id = action.vm_id
        if vm_id in actions:
            _refuse("repeated VM or multi-stage storage action")
        if vm_id not in by_vm or proposed[vm_id] is None:
            _refuse("action lacks exact proposed allocation")
        old, new = current.get(vm_id), proposed[vm_id]
        if vm_id in background_ids | live_pinned_ids or (degraded_recovery and vm_id not in recovery_ids):
            _refuse("action moves a resident outside the selected native scope")
        if (action.host_id != new.host_id or action.ds_id != new.dstore_id
                or _nics(((nic.nic_id, nic.network_id) for nic in action.nic), "action") != dict(new.nics)):
            _refuse("serialized action differs from optimizer allocation")
        if not by_host[new.host_id].healthy:
            _refuse("action target is not a healthy native host")
        if old is None:
            if action.operation != "deploy" or by_vm[vm_id].state is not VMState.PENDING:
                _refuse("deploy lacks new native PENDING identity")
        elif (action.operation != "migrate" or old.host_id == new.host_id
              or old.dstore_id != new.dstore_id or old.dstore_type != new.dstore_type):
            _refuse("only same-datastore cross-host migration is supported")
        _storage_target(by_vm[vm_id], new)
        actions[vm_id] = action
    for vm_id, new in proposed.items():
        old = current.get(vm_id)
        changed = new is not None and (old is None or _location(old) != _location(new))
        if changed != (vm_id in actions):
            _refuse("native serialized actions omit or invent a placement change")
    if degraded_recovery and set(actions) != recovery_ids:
        _refuse("complete recovery outcome omits selected failed residents")
    if policy.max_group_migrations is not None:
        for group in groups:
            if not group.affined:
                moved = sum(a.operation == "migrate" and a.vm_id in group.vm_ids for a in plan.action)
                if moved > policy.max_group_migrations:
                    _refuse("anti-affined group migration budget exceeded")

    healthy_ids = {host.id for host in hosts if host.healthy}
    if degraded_recovery:
        if len(healthy_ids) < policy.min_healthy_hosts:
            _refuse("degraded recovery is below configured minimum healthy hosts")
        if (policy.require_failure_domain_labels
                and (policy.failure_domain_tolerance or policy.failure_domain_spread)
                and any(not by_host[h].failure_domain_labeled for h in healthy_ids)):
            _refuse("degraded recovery lacks required native failure-domain labels")
    prefix = {vm_id: alloc for vm_id, alloc in current.items() if alloc is not None}
    restored = set()
    admitted = [vm for vm in requirements if proposed[vm.id] is not None]

    def validate_prefix(index: int):
        checkpoint()
        candidates = {}
        projected_memory = {h: 0.0 for h in by_host}
        projected_cpu = {h: 0.0 for h in by_host}
        prefix_requirements = []
        for vm in admitted:
            allocation = prefix.get(vm.id)
            requirement = replace(vm, state=VMState.RUNNING) if vm.state is VMState.PENDING and allocation is not None else vm
            prefix_requirements.append(requirement)
            options = _eligible_survivors(requirement, healthy_ids)
            if degraded_recovery and vm.id in recovery_ids and vm.id not in restored:
                candidates[vm.id] = options
            elif allocation is not None:
                candidates[vm.id] = options & {allocation.host_id}
            else:
                candidates[vm.id] = options
            if allocation is not None:
                projected_memory[allocation.host_id] += float(vm.memory)
                projected_cpu[allocation.host_id] += float(vm.cpu_ratio)
        projected_hosts = [
            replace(host, memory=Capacity(host.memory.total, projected_memory[host.id]),
                    cpu=Capacity(host.cpu.total, projected_cpu[host.id]),
                    committed_memory=projected_memory[host.id], committed_cpu=projected_cpu[host.id])
            for host in hosts
        ]
        validate_joint_recovery_fit(
            [host for host in projected_hosts if host.healthy], prefix_requirements,
            groups, candidates, memory_reserve_percent=policy.memory_reserve_percent,
            cpu_reserve_percent=policy.cpu_reserve_percent,
            failure_domain_spread=policy.failure_domain_spread,
            label=f"exact native outcome prefix {index}", deadline=deadline,
        )
        checkpoint()
        if policy.enabled and not degraded_recovery:
            validate_resilience(
                projected_hosts, prefix_requirements, policy, vm_groups=groups,
                deadline=deadline,
                current_placement={vm_id: allocation.host_id for vm_id, allocation in prefix.items()},
            )
        checkpoint()

    validate_prefix(0)
    for index, action in enumerate(plan.action, 1):
        prefix[action.vm_id] = proposed[action.vm_id]
        restored.add(action.vm_id)
        validate_prefix(index)
    checkpoint()
    if outcome_sha256(plan) != digest:
        _refuse("native emitted action outcome changed during proof")
    protection = ("DEGRADED_RECOVERY" if degraded_recovery
                  else "PROTECTED" if policy.enabled else "UNPROTECTED")
    return protection, digest
