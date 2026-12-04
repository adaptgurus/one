"""Scenario-based resilience admission helpers for LayerSentry OneDRS.

The native OneDRS ILP remains the placement engine. These helpers validate
whether a requested protection policy remains feasible after concrete host or
failure-domain losses before a plan is emitted.
"""

from __future__ import annotations

from collections import defaultdict, deque
from collections.abc import Collection, Mapping
from dataclasses import dataclass
from itertools import combinations
from math import comb, isfinite
from time import monotonic

from .mapper.model import HostCapacity, VMGroup, VMRequirements, VMState
from .recovery_fit import (
    JOINT_FIT_BUDGET_SECONDS,
    _validated_demand,
    validate_joint_recovery_fit,
)


@dataclass(frozen=True)
class ResiliencePolicy:
    enabled: bool = False
    host_failure_tolerance: int = 0
    failure_domain_tolerance: int = 0
    cpu_reserve_percent: float = 0.0
    memory_reserve_percent: float = 0.0
    min_healthy_hosts: int = 1
    failure_domain_spread: bool = False
    require_failure_domain_labels: bool = False
    combined_failure_modes: bool = False
    max_group_migrations: int | None = None
    max_failure_scenarios: int = 1024

    def __post_init__(self) -> None:
        if self.host_failure_tolerance < 0:
            raise ValueError("host_failure_tolerance must be >= 0")
        if self.failure_domain_tolerance < 0:
            raise ValueError("failure_domain_tolerance must be >= 0")
        if not 0 <= self.cpu_reserve_percent < 100:
            raise ValueError("cpu_reserve_percent must be in [0, 100)")
        if not 0 <= self.memory_reserve_percent < 100:
            raise ValueError("memory_reserve_percent must be in [0, 100)")
        if self.min_healthy_hosts < 1:
            raise ValueError("min_healthy_hosts must be >= 1")
        if self.max_group_migrations is not None and self.max_group_migrations < 0:
            raise ValueError("max_group_migrations must be >= 0 or disabled")
        if self.max_failure_scenarios < 1:
            raise ValueError("max_failure_scenarios must be >= 1")


@dataclass(frozen=True)
class ResilienceReport:
    healthy_hosts: int
    host_failure_tolerance: int
    failure_domain_tolerance: int
    memory_demand: float
    cpu_demand: float
    surviving_memory: float
    surviving_cpu: float
    surviving_domain_memory: float
    surviving_domain_cpu: float
    scenarios_checked: int = 0


def _usable(value: float, reserve_percent: float) -> float:
    return value * (1.0 - reserve_percent / 100.0)


def _demand(
    vm_requirements: Collection[VMRequirements],
    hosts: Collection[HostCapacity],
) -> tuple[float, float]:
    # Host usage covers workloads that may be absent from the scheduler's
    # requirements list. Non-pending requested capacity is a second view of
    # existing demand. Pending VMs are additive because they are not reflected
    # in current host usage yet.
    pending_mem = sum(
        float(vm.memory)
        for vm in vm_requirements
        if vm.state is VMState.PENDING
    )
    pending_cpu = sum(
        float(vm.cpu_ratio)
        for vm in vm_requirements
        if vm.state is VMState.PENDING
    )
    existing_req_mem = sum(
        float(vm.memory)
        for vm in vm_requirements
        if vm.state is not VMState.PENDING
    )
    existing_req_cpu = sum(
        float(vm.cpu_ratio)
        for vm in vm_requirements
        if vm.state is not VMState.PENDING
    )
    host_mem = sum(
        float(
            host.committed_memory
            if host.committed_memory is not None
            else host.memory.usage
        )
        for host in hosts
    )
    host_cpu = sum(
        float(
            host.committed_cpu
            if host.committed_cpu is not None
            else host.cpu.usage
        )
        for host in hosts
    )
    return (
        max(host_mem, existing_req_mem) + pending_mem,
        max(host_cpu, existing_req_cpu) + pending_cpu,
    )


def _require_reconciled_commitments(
    hosts: Collection[HostCapacity],
    requirements: Collection[VMRequirements],
) -> None:
    # A native scheduler request can carry selected requirements while host
    # accounting includes unselected running workloads. This proof cannot
    # count already occupied CPU/RAM as new recovery capacity.
    existing_mem = sum(
        _validated_demand(vm.memory, f"VM {vm.id} memory")
        for vm in requirements if vm.state is not VMState.PENDING
    )
    existing_cpu = sum(
        _validated_demand(vm.cpu_ratio, f"VM {vm.id} CPU")
        for vm in requirements if vm.state is not VMState.PENDING
    )
    committed_mem = 0.0
    committed_cpu = 0.0
    for host in hosts:
        committed_mem += _validated_demand(
            host.committed_memory if host.committed_memory is not None
            else host.memory.usage,
            f"host {host.id} committed memory",
        )
        committed_cpu += _validated_demand(
            host.committed_cpu if host.committed_cpu is not None
            else host.cpu.usage,
            f"host {host.id} committed CPU",
        )
    # Float rounding only; material source unit/telemetry differences need
    # a verified reconciliation, not a silently weakened resilience SLA.
    if committed_mem > existing_mem + 1e-7:
        raise ValueError(
            "resilience admission failed: unmodeled committed memory "
            f"({committed_mem:.6g} vs selected {existing_mem:.6g}); "
            "native VM inventory/accounting must be reconciled"
        )
    if committed_cpu > existing_cpu + 1e-7:
        raise ValueError(
            "resilience admission failed: unmodeled committed CPU "
            f"({committed_cpu:.6g} vs selected {existing_cpu:.6g}); "
            "native VM inventory/accounting must be reconciled"
        )


def _eligible_survivors(
    vm: VMRequirements,
    survivor_ids: set[int],
) -> set[int]:
    eligible = (
        set(survivor_ids)
        if vm.host_ids is None
        else set(vm.host_ids) & survivor_ids
    )

    # If a storage requirement has no shared datastore candidate and carries
    # explicit host-local datastore matches, only those hosts are valid
    # recovery targets. This prevents aggregate CPU/RAM headroom from
    # pretending a local-storage VM is freely movable.
    for storage in vm.storage.values():
        if storage.shared_dstore_ids:
            continue
        if storage.local_dstore_ids is not None:
            eligible &= set(storage.local_dstore_ids)

    return eligible


def _check_deadline(deadline: float) -> None:
    if monotonic() >= deadline:
        raise ValueError("resilience admission failed: shared proof time budget exhausted")


def _has_distinct_assignment(
    vm_ids: list[int],
    candidates: dict[int, set[int]],
    key_for_host,
    deadline: float,
) -> bool:
    # Exact bipartite matching, not factorial permutation enumeration.
    # A domain is a single right-hand vertex even when several hosts
    # share it. Iterative augmenting paths avoid recursion depth limits.
    choices = {}
    for vm_id in vm_ids:
        _check_deadline(deadline)
        choices[vm_id] = set()
        for host_id in candidates[vm_id]:
            _check_deadline(deadline)
            choices[vm_id].add(key_for_host(host_id))
    if len(set().union(*choices.values())) < len(vm_ids):
        return False
    owner = {}
    assigned = {}
    for root in sorted(vm_ids, key=lambda v: (len(choices[v]), v)):
        queue = deque([root])
        seen_vms = {root}
        parents = {}
        end = None
        while queue and end is None:
            _check_deadline(deadline)
            vm_id = queue.popleft()
            for key in choices[vm_id]:
                _check_deadline(deadline)
                if key in parents:
                    continue
                parents[key] = vm_id
                if key not in owner:
                    end = key
                    break
                other = owner[key]
                if other not in seen_vms:
                    seen_vms.add(other)
                    queue.append(other)
        if end is None:
            return False
        # Walk backward through the previous matching to augment exactly
        # one unmatched VM without changing any eligibility constraints.
        while True:
            _check_deadline(deadline)
            vm_id = parents[end]
            old = assigned.get(vm_id)
            assigned[vm_id] = end
            owner[end] = vm_id
            if old is None:
                break
            end = old
    return True


def _validate_placement_reachability(
    survivors: list[HostCapacity],
    vm_requirements: Collection[VMRequirements],
    vm_groups: Collection[VMGroup],
    policy: ResiliencePolicy,
    label: str,
    deadline: float,
    current_placement: Mapping[int, int] | None = None,
) -> None:
    _check_deadline(deadline)
    survivor_ids = {host.id for host in survivors}
    host_by_id = {host.id: host for host in survivors}
    candidates: dict[int, set[int]] = {}

    for vm in vm_requirements:
        _check_deadline(deadline)
        # NaN and malformed measurements must not bypass aggregate resource
        # comparisons and become an erroneous HA admission.
        _validated_demand(vm.memory, f"VM {vm.id} memory")
        _validated_demand(vm.cpu_ratio, f"VM {vm.id} CPU")
        eligible = _eligible_survivors(vm, survivor_ids)
        # A recovery proof may relocate the lost workload only. Healthy
        # surviving residents remain on their actual approved prefix hosts;
        # repacking them would require separate, unapproved native actions.
        if current_placement is not None and current_placement.get(vm.id) in survivor_ids:
            eligible &= {current_placement[vm.id]}
        # Also require the VM to fit individually. Aggregate capacity alone
        # cannot detect a large VM that fits nowhere after a failure.
        eligible = {
            host_id
            for host_id in eligible
            if host_by_id[host_id].memory.total >= vm.memory
            and host_by_id[host_id].cpu.total >= vm.cpu_ratio
        }
        if not eligible:
            raise ValueError(
                f"resilience admission failed: VM {vm.id} has no eligible "
                f"surviving host after {label}"
            )
        candidates[vm.id] = eligible

    for group in vm_groups:
        if group.affined:
            continue
        members = sorted(vm_id for vm_id in group.vm_ids if vm_id in candidates)
        if len(members) < 2:
            continue

        if not _has_distinct_assignment(
            members, candidates, lambda host_id: host_id, deadline
        ):
            raise ValueError(
                f"resilience admission failed: anti-affinity group {group.id} "
                "cannot map to distinct surviving hosts"
            )

        if policy.failure_domain_spread and not _has_distinct_assignment(
            members,
            candidates,
            lambda host_id: host_by_id[host_id].failure_domain
            or f"host:{host_id}",
            deadline,
        ):
            raise ValueError(
                f"resilience admission failed: anti-affinity group {group.id} "
                "cannot map to distinct surviving failure domains"
            )

    # Individually eligible destinations and aggregate headroom do not prove
    # the complete protection set fits simultaneously after a host/rack loss.
    # A bounded constructive witness or strict integer feasibility proof must
    # exist before reporting a protected placement as recoverable.
    validate_joint_recovery_fit(
        survivors, list(vm_requirements), list(vm_groups), candidates,
        memory_reserve_percent=policy.memory_reserve_percent,
        cpu_reserve_percent=policy.cpu_reserve_percent,
        failure_domain_spread=policy.failure_domain_spread,
        label=label,
        deadline=deadline,
    )


def migration_cooldown_holds(
    current_host: int | None,
    eligible_host_ids: set[int] | None,
    healthy_host_ids: set[int],
    last_placement_time: int,
    cooldown_seconds: int,
    now: int,
) -> bool:
    if cooldown_seconds <= 0 or current_host is None:
        return False
    if current_host not in healthy_host_ids:
        return False
    if (
        eligible_host_ids is not None
        and current_host not in eligible_host_ids
    ):
        return False
    if last_placement_time <= 0:
        return False
    return now - last_placement_time < cooldown_seconds


def _scenario_count(n: int, failures: int) -> int:
    if failures <= 0:
        return 1
    return sum(comb(n, count) for count in range(1, min(n, failures) + 1))


def _failure_sets(values, failures):
    if failures == 0:
        yield ()
    else:
        for count in range(1, failures + 1):
            yield from combinations(values, count)


def _evaluate_scenario(
    survivors: list[HostCapacity],
    vm_requirements: Collection[VMRequirements],
    vm_groups: Collection[VMGroup],
    policy: ResiliencePolicy,
    memory_demand: float,
    cpu_demand: float,
    label: str,
    deadline: float,
    current_placement: Mapping[int, int] | None = None,
) -> tuple[float, float]:
    _check_deadline(deadline)
    if not survivors:
        raise ValueError(
            f"resilience admission failed: {label} leaves no surviving host"
        )

    memory = sum(float(host.memory.total) for host in survivors)
    cpu = sum(float(host.cpu.total) for host in survivors)
    usable_memory = _usable(memory, policy.memory_reserve_percent)
    usable_cpu = _usable(cpu, policy.cpu_reserve_percent)

    if memory_demand > usable_memory:
        raise ValueError(
            f"resilience admission failed: memory demand {memory_demand:.2f} "
            f"exceeds survivor capacity {usable_memory:.2f} after {label}"
        )
    if cpu_demand > usable_cpu:
        raise ValueError(
            f"resilience admission failed: CPU demand {cpu_demand:.2f} "
            f"exceeds survivor capacity {usable_cpu:.2f} after {label}"
        )

    _validate_placement_reachability(
        survivors,
        vm_requirements,
        vm_groups,
        policy,
        label,
        deadline,
        current_placement,
    )
    return memory, cpu


def validate_resilience(
    host_capacities: Collection[HostCapacity],
    vm_requirements: Collection[VMRequirements],
    policy: ResiliencePolicy,
    vm_groups: Collection[VMGroup] = (),
    *,
    deadline: float | None = None,
    current_placement: Mapping[int, int] | None = None,
) -> ResilienceReport:
    # Materialize once to avoid a generator being silently exhausted across
    # the failure scenarios and changing the protection proof mid-request.
    host_capacities = list(host_capacities)
    vm_requirements = list(vm_requirements)
    vm_groups = list(vm_groups)
    healthy = [host for host in host_capacities if host.healthy]
    if current_placement is not None:
        if not isinstance(current_placement, Mapping):
            raise ValueError("resilience admission failed: invalid native current placement map")
        current_placement = dict(current_placement)
        resident_ids = {vm.id for vm in vm_requirements if vm.state is not VMState.PENDING}
        host_ids = {host.id for host in host_capacities}
        if (set(current_placement) != resident_ids
                or any(type(vm_id) is not int or type(host_id) is not int or host_id not in host_ids
                       for vm_id, host_id in current_placement.items())):
            raise ValueError("resilience admission failed: current placement does not cover exact resident custody")

    if policy.enabled:
        host_ids = [host.id for host in host_capacities]
        vm_ids = [vm.id for vm in vm_requirements]
        if len(set(host_ids)) != len(host_ids) or len(set(vm_ids)) != len(vm_ids):
            raise ValueError("resilience admission failed: duplicate host or VM identity")

    if not policy.enabled:
        return ResilienceReport(
            healthy_hosts=len(healthy),
            host_failure_tolerance=0,
            failure_domain_tolerance=0,
            memory_demand=0,
            cpu_demand=0,
            surviving_memory=sum(float(h.memory.total) for h in healthy),
            surviving_cpu=sum(float(h.cpu.total) for h in healthy),
            surviving_domain_memory=sum(float(h.memory.total) for h in healthy),
            surviving_domain_cpu=sum(float(h.cpu.total) for h in healthy),
            scenarios_checked=0,
        )

    if len(healthy) < policy.min_healthy_hosts:
        raise ValueError(
            f"resilience admission failed: only {len(healthy)} healthy hosts, "
            f"minimum is {policy.min_healthy_hosts}"
        )

    if policy.host_failure_tolerance >= len(healthy):
        raise ValueError(
            "resilience admission failed: host failure tolerance leaves no "
            "surviving host"
        )

    if (
        policy.require_failure_domain_labels
        and (policy.failure_domain_tolerance or policy.failure_domain_spread)
        and any(not host.failure_domain_labeled for host in healthy)
    ):
        raise ValueError(
            "resilience admission failed: explicit failure-domain labels are "
            "required for all healthy hosts"
        )

    _require_reconciled_commitments(host_capacities, vm_requirements)
    memory_demand, cpu_demand = _demand(vm_requirements, host_capacities)

    now = monotonic()
    if deadline is not None and (not isfinite(deadline) or deadline <= now):
        raise ValueError("resilience admission failed: shared proof time budget exhausted")
    proof_deadline = min(now + JOINT_FIT_BUDGET_SECONDS, deadline) if deadline is not None else now + JOINT_FIT_BUDGET_SECONDS

    domains: dict[str, list[HostCapacity]] = defaultdict(list)
    for host in healthy:
        domains[host.failure_domain or f"host:{host.id}"].append(host)
    if policy.failure_domain_tolerance >= len(domains):
        raise ValueError("resilience admission failed: failure-domain tolerance leaves no surviving domain")

    def safety_limit(count):
        if count > policy.max_failure_scenarios:
            raise ValueError(
                f"resilience admission failed: configured failure policy requires at least {count} "
                f"scenarios, exceeding safety limit {policy.max_failure_scenarios}"
            )

    # Count lower-order failures as well as maximal failures. Healthy
    # residents remain fixed in each scenario, so feasibility is not
    # monotonic under removal of additional hosts.
    host_scenarios = _scenario_count(len(healthy), policy.host_failure_tolerance)
    domain_scenarios = (_scenario_count(len(domains), policy.failure_domain_tolerance)
                        if policy.failure_domain_tolerance else 0)
    total_scenarios = host_scenarios + domain_scenarios
    safety_limit(total_scenarios)
    if policy.combined_failure_modes and policy.failure_domain_tolerance and policy.host_failure_tolerance:
        # Reject an impossible maximum combined loss without enumerating it.
        maximum_lost = sum(sorted((len(m) for m in domains.values()), reverse=True)
                           [:policy.failure_domain_tolerance])
        if len(healthy) - maximum_lost <= policy.host_failure_tolerance:
            raise ValueError("resilience admission failed: combined failure policy leaves no surviving host")
        # Domain count is already bounded above. Stop immediately when
        # the total combined scenario count exceeds the configured limit.
        for failed_domains in _failure_sets(sorted(domains), policy.failure_domain_tolerance):
            _check_deadline(proof_deadline)
            remaining_hosts = len(healthy) - sum(len(domains[d]) for d in failed_domains)
            total_scenarios += _scenario_count(remaining_hosts, policy.host_failure_tolerance)
            safety_limit(total_scenarios)

    min_host_memory = float("inf")
    min_host_cpu = float("inf")
    checked = 0
    healthy_by_id = {host.id: host for host in healthy}
    healthy_ids = sorted(healthy_by_id)

    failed_host_sets = _failure_sets(healthy_ids, policy.host_failure_tolerance)
    for failed in failed_host_sets:
        failed_set = set(failed)
        survivors = [
            host
            for host_id, host in healthy_by_id.items()
            if host_id not in failed_set
        ]
        memory, cpu = _evaluate_scenario(
            survivors,
            vm_requirements,
            vm_groups,
            policy,
            memory_demand,
            cpu_demand,
            f"host loss {sorted(failed_set)}",
            proof_deadline,
            current_placement,
        )
        min_host_memory = min(min_host_memory, memory)
        min_host_cpu = min(min_host_cpu, cpu)
        checked += 1

    min_domain_memory = sum(float(h.memory.total) for h in healthy)
    min_domain_cpu = sum(float(h.cpu.total) for h in healthy)

    if policy.failure_domain_tolerance:
        domain_names = sorted(domains)
        min_domain_memory = float("inf")
        min_domain_cpu = float("inf")
        for failed_domains in _failure_sets(domain_names, policy.failure_domain_tolerance):
            failed = set(failed_domains)
            survivors = [
                host
                for domain, members in domains.items()
                if domain not in failed
                for host in members
            ]
            memory, cpu = _evaluate_scenario(
                survivors,
                vm_requirements,
                vm_groups,
                policy,
                memory_demand,
                cpu_demand,
                f"failure-domain loss {sorted(failed)}",
                proof_deadline,
                current_placement,
            )
            min_domain_memory = min(min_domain_memory, memory)
            min_domain_cpu = min(min_domain_cpu, cpu)
            checked += 1

    if (
        policy.combined_failure_modes
        and policy.failure_domain_tolerance
        and policy.host_failure_tolerance
    ):
        domain_names = sorted(domains)
        for failed_domains in _failure_sets(domain_names, policy.failure_domain_tolerance):
            failed_domain_set = set(failed_domains)
            domain_survivors = [
                host
                for domain, members in domains.items()
                if domain not in failed_domain_set
                for host in members
            ]
            survivor_by_id = {host.id: host for host in domain_survivors}
            for failed_hosts in _failure_sets(sorted(survivor_by_id), policy.host_failure_tolerance):
                failed_host_set = set(failed_hosts)
                survivors = [
                    host
                    for host_id, host in survivor_by_id.items()
                    if host_id not in failed_host_set
                ]
                _evaluate_scenario(
                    survivors,
                    vm_requirements,
                    vm_groups,
                    policy,
                    memory_demand,
                    cpu_demand,
                    "combined loss domains="
                    f"{sorted(failed_domain_set)} hosts="
                    f"{sorted(failed_host_set)}",
                    proof_deadline,
                    current_placement,
                )
                checked += 1

    _check_deadline(proof_deadline)
    if checked != total_scenarios:
        raise ValueError("resilience admission failed: incomplete configured failure scenario proof")
    return ResilienceReport(
        healthy_hosts=len(healthy),
        host_failure_tolerance=policy.host_failure_tolerance,
        failure_domain_tolerance=policy.failure_domain_tolerance,
        memory_demand=memory_demand,
        cpu_demand=cpu_demand,
        surviving_memory=min_host_memory,
        surviving_cpu=min_host_cpu,
        surviving_domain_memory=min_domain_memory,
        surviving_domain_cpu=min_domain_cpu,
        scenarios_checked=checked,
    )
