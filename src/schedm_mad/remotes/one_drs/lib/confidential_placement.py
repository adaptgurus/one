"""Bounded native placement projection, not attestation or a new scheduler.

The generated OneDRS model ignores newly introduced native HOST/VM fields.
Read the original controller-owned XML alongside that model so missing or
ambiguous fields cannot silently authorize a protected placement.
"""
from dataclasses import dataclass, field
from xml.etree import ElementTree as ET

STANDARD = "STANDARD"
UNKNOWN = "UNKNOWN"
PROFILES = ("SEV", "SEV-ES")
OVERHEAD_MIB = 256
MAX_COUNTER = 4294967295
MAX_EPOCH = 253402300799 - 900


def _local(tag):
    return tag.rsplit("}", 1)[-1].upper()


def _fields(node, name):
    return [c for c in node if _local(c.tag) == name.upper()]


def _element(node, name):
    values = _fields(node, name)
    if len(values) != 1 or values[0].tag != name or values[0].attrib:
        return None
    return values[0]


def _scalar(node, name):
    element = _element(node, name)
    if element is None or len(element):
        return None
    return element.text or ""


def _decimal(value, maximum):
    if (
        not isinstance(value, str) or not value or len(value) > 16
        or not value.isascii() or not value.isdecimal()
        or (len(value) > 1 and value[0] == "0")
    ):
        return None
    number = int(value)
    return number if number <= maximum else None


def _id(node):
    return _decimal(_scalar(node, "ID"), 2147483647)


def _unique_records(root, pool, tag):
    envelope = _element(root, pool)
    if envelope is None:
        raise ValueError("missing or ambiguous native scheduler pool")
    records = {}
    for item in envelope:
        if item.tag != tag or item.attrib:
            raise ValueError("invalid native scheduler record")
        oid = _id(item)
        if oid is None or oid in records:
            raise ValueError("missing or duplicate native scheduler identity")
        records[oid] = item
    return records


def classify_vm(vm):
    template = _element(vm, "TEMPLATE")
    if template is None:
        return UNKNOWN
    user = _element(vm, "USER_TEMPLATE")
    if _fields(vm, "USER_TEMPLATE") and user is None:
        return UNKNOWN
    if _fields(vm, "MEMORY_ENCRYPTION") or (
        user is not None and _fields(user, "MEMORY_ENCRYPTION")
    ):
        return UNKNOWN
    encryption = _fields(template, "MEMORY_ENCRYPTION")
    if not encryption:
        profile = STANDARD
    else:
        vector = _element(template, "MEMORY_ENCRYPTION")
        if vector is None or len(vector) != 1 or (vector.text or "").strip():
            return UNKNOWN
        profile = _scalar(vector, "TYPE")
        if profile not in PROFILES or (vector[0].tail or "").strip():
            return UNKNOWN
        # The native restricted legacy profile is fixed-capacity, non-PCI
        # and has no RAW, imported or graphical console overrides.
        if any(_fields(template, name) for name in (
            "RAW", "IMPORTED", "PCI", "GRAPHICS", "VCPU_MAX", "MEMORY_MAX",
            "VMGROUP", "LS_BFF_ACCELERATOR_EXPECTATION",
        )):
            return UNKNOWN
    if _fields(vm, "CONFIDENTIAL_CONFIGURED_PROFILE") and (
        _scalar(vm, "CONFIDENTIAL_CONFIGURED_PROFILE") != profile
    ):
        return UNKNOWN
    return profile


@dataclass(frozen=True)
class HostEncryptionCapacity:
    contexts: dict = field(default_factory=dict)
    free_memory_mib: int = 0


def host_encryption_capacity(host, now):
    if _scalar(host, "STATE") != "2" or (
        _scalar(host, "ENCRYPTION_LEDGER_STATUS") != "CONSISTENT"
    ):
        return HostEncryptionCapacity()
    template = _element(host, "TEMPLATE")
    share = _element(host, "HOST_SHARE")
    assignments = _element(host, "VMS")
    if template is None or share is None or assignments is None:
        return HostEncryptionCapacity()
    if (
        _scalar(template, "MEMORY_ENCRYPTION_PROBE_STATUS") != "OK"
        or _scalar(template, "MEMORY_ENCRYPTION_RUNTIME_CHECK") != "V1"
        or _scalar(template, "MEMORY_ENCRYPTION_INVENTORY_STATUS") != "OK"
    ):
        return HostEncryptionCapacity()
    observed = _decimal(_scalar(template, "MEMORY_ENCRYPTION_PROBED_AT"), MAX_EPOCH)
    received = _decimal(_scalar(template, "MEMORY_ENCRYPTION_RECEIVED_AT"), MAX_EPOCH)
    if (
        not observed or not received or now <= 0 or now > MAX_EPOCH
        or observed > now + 30 or received > now or observed > received + 30
        or now - observed > 900 or now - received > 900
    ):
        return HostEncryptionCapacity()
    ids = set()
    for item in assignments:
        oid = _decimal(item.text, 2147483647)
        if item.tag != "ID" or item.attrib or len(item) or oid is None or oid in ids:
            return HostEncryptionCapacity()
        ids.add(oid)
    unmanaged = _decimal(_scalar(host, "ENCRYPTION_UNMANAGED_ACTIVE_DOMAINS"), 65536)
    unknown = _decimal(_scalar(host, "ENCRYPTION_UNCLASSIFIED_RESERVATIONS"), len(ids))
    total_mem = _decimal(_scalar(share, "MAX_MEM"), 2**53 - 1)
    used_mem = _decimal(_scalar(share, "MEM_USAGE"), 2**53 - 1)
    if None in (unmanaged, unknown, total_mem, used_mem) or used_mem > total_mem:
        return HostEncryptionCapacity()
    contexts = {}
    for profile, suffix in (("SEV", "SEV"), ("SEV-ES", "SEV_ES")):
        if _scalar(template, f"MEMORY_ENCRYPTION_{suffix}") != "YES":
            continue
        limit = _decimal(_scalar(template, f"MEMORY_ENCRYPTION_{suffix}_MAX_GUESTS"), MAX_COUNTER)
        free = _decimal(_scalar(host, f"ENCRYPTION_{suffix}_FREE_CONTEXTS"), MAX_COUNTER)
        if limit and free is not None and 0 <= free <= limit - unmanaged - unknown:
            contexts[profile] = free
    return HostEncryptionCapacity(contexts, (total_mem - used_mem) // 1024)


def movement_restricted(vm):
    # A PCI assignment, imported domain or RAW override is not ordinary
    # portable host/datastore movement evidence. Existing native placement
    # for ordinary PCI workloads remains available; only movement is gated.
    template = _element(vm, "TEMPLATE")
    if classify_vm(vm) != STANDARD or template is None or any(
        _fields(template, name) for name in ("PCI", "IMPORTED", "RAW")
    ):
        return True
    user = _element(vm, "USER_TEMPLATE")
    receipt = "LS_BFF_ACCELERATOR_EXPECTATION"
    if _fields(vm, receipt) or (user is not None and _fields(user, receipt)):
        return True
    if _fields(template, receipt):
        entry = _element(template, receipt)
        if entry is None or len(entry) != 4 or (entry.text or "").strip():
            return True
        return not (
            _scalar(entry, "VERSION") == "1" and _scalar(entry, "MODE") == "NONE"
            and _decimal(_scalar(entry, "TEMPLATE_ID"), 2147483647) is not None
            and _decimal(_scalar(entry, "GROUP_ID"), 2147483647) is not None
        )
    return False


def native_placement_inventory(raw, now):
    if len(raw) > 64 * 1024 * 1024 or b"<!DOCTYPE" in raw.upper() or b"<!ENTITY" in raw.upper():
        raise ValueError("invalid native scheduler envelope")
    root = ET.fromstring(raw)
    if root.tag != "SCHEDULER_DRIVER_ACTION" or root.attrib:
        raise ValueError("invalid native scheduler root")
    vms = _unique_records(root, "VM_POOL", "VM")
    hosts = _unique_records(root, "HOST_POOL", "HOST")
    return (
        {oid: classify_vm(vm) for oid, vm in vms.items()},
        {oid: host_encryption_capacity(host, now) for oid, host in hosts.items()},
        {oid for oid, vm in vms.items() if movement_restricted(vm)},
    )


def constrain_protected_storage(storage, current_host, local_ds, shared_ds, replace):
    """Keep current host and datastore; no confidential movement approval."""
    return {
        rid: replace(
            req,
            local_dstore_ids={current_host: [local_ds]} if local_ds is not None else {},
            shared_dstore_ids=[shared_ds] if shared_ds is not None else [],
        )
        for rid, req in storage.items()
    }


def validate_solution(requirements, current, proposed, capacities):
    """Defense-in-depth: never serialize a solution depending on unsafe movement.

    Native reservation/launch checks remain authoritative at dispatch.
    """
    # The solver may not introduce an allocation outside the original
    # inventory. Check before reading the protected-capacity vector.
    if any(vmid not in requirements and alloc is not None
           and alloc != current.get(vmid) for vmid, alloc in proposed.items()):
        raise ValueError("placement includes an unknown original VM")
    pending_memory = {}
    protected_counts = {}
    for vmid, req in requirements.items():
        alloc = proposed.get(vmid)
        pending = getattr(req.state, "value", None) == "pending"
        old = current.get(vmid)
        # Include every inbound ordinary allocation as well as PENDING
        # protected requests. A speculative outbound migration cannot
        # supply native committed capacity to a new protected allocation.
        if alloc is not None and (pending or old is None or old.host_id != alloc.host_id):
            pending_memory[alloc.host_id] = pending_memory.get(alloc.host_id, 0) + req.memory
        profile = req.confidential_profile
        if not pending and (profile != STANDARD or req.native_movement_restricted):
            previous = current.get(vmid)
            if previous is not None and (
                alloc is None or alloc.host_id != previous.host_id
                or alloc.dstore_id != previous.dstore_id
                or getattr(alloc, "dstore_type", None) != getattr(previous, "dstore_type", None)
            ):
                # A solver must not release fixed allocations implicitly:
                # its other placements could depend on that imaginary credit.
                raise ValueError("unqualified protected host or datastore movement")
            if previous is None and alloc is not None:
                raise ValueError("missing original protected allocation")
            continue
        if profile == STANDARD:
            continue
        if alloc is None:
            continue
        if profile not in PROFILES or alloc.host_id not in req.host_ids:
            raise ValueError("unqualified confidential placement")
        key = (alloc.host_id, profile)
        protected_counts[key] = protected_counts.get(key, 0) + 1
    for (host_id, profile), count in protected_counts.items():
        capacity = capacities.get(host_id, HostEncryptionCapacity())
        if count > capacity.contexts.get(profile, 0) or (
            pending_memory[host_id] > capacity.free_memory_mib
        ):
            raise ValueError("confidential placement exceeds original native reservation snapshot")
