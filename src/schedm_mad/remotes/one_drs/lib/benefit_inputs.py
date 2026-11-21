"""Observe native optimizer inputs without synthesizing missing telemetry.

VM and Host MONITORING/TIMESTAMP are the generated native schema fields emitted
by VirtualMachineMonitorInfo and HostMonitoringTemplate. LAST_POLL is not a
substitute timestamp for a missing metric observation.
"""
import math

from .mapper.model import VMState
from .resilience import migration_cooldown_holds


def _finite_nonnegative(value):
    if value is None or isinstance(value, bool):
        return False
    try:
        number = float(value)
    except (TypeError, ValueError, OverflowError):
        return False
    return math.isfinite(number) and number >= 0


def _fresh(timestamp, now, maximum):
    return type(timestamp) is int and 0 < timestamp <= now and now - timestamp <= maximum


def _storage_sources(action, requirements, hosts, capacities, unavailable):
    """Check the raw fields used by native local-datastore fallback arithmetic."""
    local, shared = set(), set()
    for requirement in requirements:
        for storage in requirement.storage.values():
            shared.update(storage.shared_dstore_ids or ())
            for hid, ids in (storage.local_dstore_ids or {}).items():
                if (hid in capacities and capacities[hid].healthy
                        and (requirement.host_ids is None or hid in requirement.host_ids)):
                    local.update((hid, dsid) for dsid in ids)
    needed = shared | {dsid for unused, dsid in local}
    pool = getattr(getattr(action, "datastore_pool", None), "datastore", ())
    by_id = {}
    for datastore in pool:
        if datastore.id not in needed:
            continue
        if datastore.id in by_id:
            unavailable("hard_input_available", "Native storage capacity identity is duplicated")
        by_id[datastore.id] = datastore
    sources = []

    def template_limit(dsid):
        datastore = by_id.get(dsid)
        if datastore is None:
            unavailable("hard_input_available", "Required native datastore %s is absent" % dsid)
            return None
        values = [item.text for item in getattr(datastore.template, "children", ())
                  if item.qname.upper() == "LIMIT_MB"]
        if len(values) > 1 or values and not _finite_nonnegative(values[0]):
            unavailable("hard_input_available", "Datastore %s native limit is ambiguous or invalid" % dsid)
        return values[0] if len(values) == 1 else None

    def retain(dsid, source, fields, hid=None):
        sources.append({"datastore_id": dsid, "host_id": hid, "source": source,
                        "fields": {key: None if value is None else str(value)
                                   for key, value in fields.items()}})
        if any(not _finite_nonnegative(value) for value in fields.values()):
            unavailable("hard_input_available", "Datastore %s native %s capacity fields are unavailable" % (dsid, source))

    for dsid in sorted(shared):
        limit = template_limit(dsid)
        datastore = by_id.get(dsid)
        retain(dsid, "DATASTORE_POOL", {
            "TOTAL_MB" if limit is None else "LIMIT_MB":
                getattr(datastore, "total_mb", None) if limit is None else limit,
            "USED_MB": getattr(datastore, "used_mb", None),
        })
    for hid, dsid in sorted(local):
        limit = template_limit(dsid)
        raw = getattr(getattr(hosts.get(hid), "host_share", None), "datastores", None)
        items = [item for item in getattr(raw, "ds", ()) if item.id == dsid]
        if len(items) > 1:
            unavailable("hard_input_available", "Host %s datastore %s capacity is duplicated" % (hid, dsid))
        if items:
            fields = {"TOTAL_MB" if limit is None else "LIMIT_MB":
                      items[0].total_mb if limit is None else limit,
                      "USED_MB": items[0].used_mb}
            retain(dsid, "HOST_SHARE_DS", fields, hid)
        else:
            fields = {"USED_DISK": getattr(raw, "used_disk", None)}
            if limit is None:
                fields["FREE_DISK"] = getattr(raw, "free_disk", None)
            else:
                fields["LIMIT_MB"] = limit
            retain(dsid, "HOST_SHARE_GENERIC", fields, hid)
    return sources


def observe(scheduler_driver_action, requirements, current_placement,
            host_capacities, criteria, policy, now, cooldown_seconds):
    if type(now) is not int or now <= 0:
        raise ValueError("Native benefit decision clock is unavailable")
    if type(cooldown_seconds) is not int or cooldown_seconds < 0:
        raise ValueError("Native migration cooldown is invalid")
    maximum = policy["METRICS_MAX_AGE_SECONDS"]
    observations = {
        "hard_input_available": True, "objective_available": True,
        "cooldown_available": True, "decision_unix_seconds": now,
        "unavailable_reasons": [], "host_monitoring_timestamps": {},
        "vm_monitoring_timestamps": {}, "current_histories": {}, "host_states": {},
        "pending_capacity_usage_sources": {},
    }

    def unavailable(kind, reason):
        observations[kind] = False
        observations["unavailable_reasons"].append(reason)

    hosts = {}
    for host in scheduler_driver_action.host_pool.host:
        if type(host.id) is not int or host.id < 0 or host.id in hosts:
            raise ValueError("Native benefit host identities are ambiguous")
        hosts[host.id] = host
        state = getattr(host, "state", None)
        observations["host_states"][str(host.id)] = state
        # Exact Host.h of the bound native producer: the legacy transitional
        # states 1/5/6/7 are commented out, not supported failure observations.
        if type(state) is not int or state not in {0, 2, 3, 4, 8}:
            unavailable("hard_input_available", "Host %s native state is missing or unsupported" % host.id)
    healthy = {host.id for host in host_capacities if host.healthy}
    # The supported all-PENDING case is the native ILP's narrow/free-capacity
    # model. Resident optimization uses total capacity instead. Do not let
    # parser `or 0` defaults manufacture the narrow model's measured usage,
    # even when a valid forecast and a predictive weight are also present.
    pending_free = bool(requirements) and all(req.state is VMState.PENDING for req in requirements)
    for capacity in host_capacities:
        if not capacity.healthy:
            continue
        host = hosts.get(capacity.id)
        if host is None or getattr(host, "state", None) != 2:
            unavailable("hard_input_available", "Host %s target state is not native MONITORED" % capacity.id)
        timestamp = getattr(getattr(host, "monitoring", None), "timestamp", None)
        observations["host_monitoring_timestamps"][str(capacity.id)] = timestamp
        if not _fresh(timestamp, now, maximum):
            unavailable("hard_input_available", "Host %s native monitoring is missing, future or stale" % capacity.id)
        if any(not _finite_nonnegative(getattr(capacity, resource).total)
               or getattr(capacity, resource).total <= 0 for resource in ("cpu", "memory")):
            unavailable("hard_input_available", "Host %s native CPU/memory capacity is unavailable" % capacity.id)
        if pending_free and any(req.host_ids is None or capacity.id in req.host_ids for req in requirements):
            share = getattr(host, "host_share", None)
            monitoring = getattr(getattr(host, "monitoring", None), "capacity", None)
            current = {"HOST_SHARE/CPU_USAGE": getattr(share, "cpu_usage", None),
                       "MONITORING/CAPACITY/USED_MEMORY": getattr(monitoring, "used_memory", None)}
            observations["pending_capacity_usage_sources"][str(capacity.id)] = {
                field: None if raw is None else str(raw) for field, raw in current.items()}
            if any(not _finite_nonnegative(raw) for raw in current.values()):
                unavailable("hard_input_available", "Host %s native pending free-capacity usage is unavailable" % capacity.id)

    metrics = set()
    if isinstance(criteria, dict):
        for key, weight in criteria.items():
            if not _finite_nonnegative(weight):
                raise ValueError("Native benefit metric weights are invalid")
            if float(weight) > 0:
                if not key.endswith("_balance"):
                    raise ValueError("Native benefit objective metric is unsupported")
                metrics.add(key[:-8])
        if not metrics:
            raise ValueError("Native benefit objective has no positive weight")
    elif criteria != "pack":
        raise ValueError("Native benefit objective is unsupported")
    metric_fields = {
        "cpu_usage": ("cpu",),
        "net_usage": ("nettx_bw", "netrx_bw"),
        "disk_usage": ("diskrdbytes_bw", "diskwrbytes_bw"),
    }
    if not metrics <= set(metric_fields) | {"cpu_ratio", "memory", "space"}:
        raise ValueError("Native benefit objective metric is unsupported")
    observations["required_measured_metrics"] = sorted(metrics & set(metric_fields))
    if "net_usage" in metrics:
        for capacity in host_capacities:
            if capacity.healthy and (capacity.net is None
                    or not _finite_nonnegative(capacity.net.total) or capacity.net.total <= 0):
                unavailable("objective_available", "Host %s network normalization capacity is unavailable" % capacity.id)
    vms = {}
    for vm in scheduler_driver_action.vm_pool.vm:
        if type(vm.id) is not int or vm.id < 0 or vm.id in vms:
            raise ValueError("Native benefit VM identities are ambiguous")
        vms[vm.id] = vm
    allocations = {item.vm_id: item for item in current_placement}
    if len(allocations) != len(current_placement):
        raise ValueError("Native benefit current allocations are duplicated")
    holds = set()
    for req in requirements:
        vm = vms.get(req.id)
        if vm is None:
            unavailable("hard_input_available", "Required native VM %s is absent" % req.id)
            continue
        if (not _finite_nonnegative(req.cpu_ratio) or not _finite_nonnegative(req.memory)
                or req.state not in {VMState.PENDING, VMState.RUNNING, VMState.POWEROFF}):
            unavailable("hard_input_available", "VM %s native demand or stable state is unavailable" % req.id)
        dynamic = metrics & set(metric_fields)
        if dynamic:
            monitoring = getattr(vm, "monitoring", None)
            timestamp = getattr(monitoring, "timestamp", None)
            observations["vm_monitoring_timestamps"][str(req.id)] = timestamp
            if not _fresh(timestamp, now, maximum):
                unavailable("objective_available", "VM %s measured objective timestamp is missing, future or stale" % req.id)
            for metric in sorted(dynamic):
                if any(not _finite_nonnegative(getattr(monitoring, field, None))
                       for field in metric_fields[metric]):
                    unavailable("objective_available", "VM %s measured %s is unavailable" % (req.id, metric))
        if req.state is VMState.PENDING:
            if req.id in allocations:
                unavailable("hard_input_available", "Pending VM %s has a false current allocation" % req.id)
            continue
        allocation = allocations.get(req.id)
        if allocation is not None and allocation.host_id not in hosts:
            unavailable("hard_input_available", "VM %s current source host observation is absent" % req.id)
        records = getattr(getattr(vm, "history_records", None), "history", None)
        if (allocation is None or not records
                or any(type(getattr(item, "seq", None)) is not int or item.seq < 0
                       or type(getattr(item, "oid", None)) is not int or item.oid != req.id
                       for item in records)
                or len({item.seq for item in records}) != len(records)):
            unavailable("hard_input_available", "VM %s current placement history is unavailable or ambiguous" % req.id)
            continue
        latest = max(records, key=lambda item: item.seq)
        if (type(getattr(latest, "hid", None)) is not int or latest.hid != allocation.host_id
                or req.storage and (type(getattr(latest, "ds_id", None)) is not int
                                    or latest.ds_id != allocation.dstore_id)):
            unavailable("hard_input_available", "VM %s current history differs from its allocation" % req.id)
            continue
        started = getattr(latest, "stime", None)
        observations["current_histories"][str(req.id)] = {
            "seq": latest.seq, "hid": latest.hid,
            "ds_id": getattr(latest, "ds_id", None), "stime": started,
        }
        if type(started) is not int or not 0 < started <= now:
            unavailable("cooldown_available", "VM %s placement time is missing or future" % req.id)
            if cooldown_seconds > 0:
                holds.add(req.id)
        elif migration_cooldown_holds(
            current_host=allocation.host_id, eligible_host_ids=req.host_ids,
            healthy_host_ids=healthy, last_placement_time=started,
            cooldown_seconds=cooldown_seconds, now=now,
        ):
            holds.add(req.id)
    observations["cooldown_vm_ids"] = sorted(holds)
    observations["storage_capacity_sources"] = _storage_sources(
        scheduler_driver_action, requirements, hosts,
        {capacity.id: capacity for capacity in host_capacities}, unavailable,
    )
    return observations, holds
