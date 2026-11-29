"""Reconcile native group membership without changing any placement rule.

This consumes the oned-issued snapshot, whose material digest also covers
the source fences. It creates no membership or recovery authority.
"""
import re


def _id(text):
    if not re.fullmatch(r"0|[1-9][0-9]*", text or ""):
        raise ValueError("Invalid native VMGroup identity")
    value = int(text)
    if value > 2147483647:
        raise ValueError("Native VMGroup identity exceeds its bound")
    return value


def _one(node, name, *, empty=False):
    children = node.findall(name)
    if len(children) != 1 or children[0].attrib or len(children[0]):
        raise ValueError("Ambiguous native VMGroup field: " + name)
    value = children[0].text or ""
    if not empty and not value:
        raise ValueError("Empty native VMGroup field: " + name)
    return value


def reconcile_groups(root, stranded_ids):
    """Verify canonical roles against every VM's inverse membership.

    A fenced member is inactive for placement, not deleted from its group.
    Eligible members retain role, inter-role, static-host and failure-domain
    rules in the optimizer and the final native placement guard.
    """
    pools = root.findall("VM_GROUP_POOL")
    if len(pools) != 1 or pools[0].attrib:
        raise ValueError("Missing canonical native VMGroup pool")
    vms = {}
    inverse = {}
    for vm in root.findall("VM_POOL/VM"):
        vid = _id(_one(vm, "ID"))
        if vid in vms:
            raise ValueError("Duplicate native VMGroup VM snapshot")
        vms[vid] = vm
        memberships = vm.findall("TEMPLATE/VMGROUP")
        if len(memberships) > 1:
            raise ValueError("Duplicate native VMGroup membership")
        if memberships:
            membership = memberships[0]
            gid = _id(_one(membership, "VMGROUP_ID"))
            role = _one(membership, "ROLE")
            inverse[vid] = (gid, role)

    canonical = {}
    groups = set()
    for group in pools[0]:
        if group.tag != "VM_GROUP":
            raise ValueError("Unexpected native VMGroup pool entry")
        gid = _id(_one(group, "ID"))
        if gid in groups:
            raise ValueError("Duplicate canonical native VMGroup")
        groups.add(gid)
        role_pools = group.findall("ROLES")
        if len(role_pools) != 1 or role_pools[0].attrib:
            raise ValueError("Missing canonical native VMGroup roles")
        names, role_ids = set(), set()
        for role in role_pools[0]:
            if role.tag != "ROLE":
                raise ValueError("Unexpected native VMGroup role")
            rid, name = _id(_one(role, "ID")), _one(role, "NAME")
            if rid in role_ids or name in names:
                raise ValueError("Duplicate canonical native VMGroup role")
            role_ids.add(rid)
            names.add(name)
            # Native VMGroupRole::set_vms removes VMS for an empty role.
            membership = _one(role, "VMS", empty=True) if role.findall("VMS") else ""
            for text in membership.split(",") if membership.strip() else ():
                vid = _id(text.strip())
                if vid in canonical or vid not in vms:
                    raise ValueError("Incomplete or duplicated canonical native VMGroup member")
                canonical[vid] = (gid, name)
                if inverse.get(vid) != (gid, name):
                    raise ValueError("Native VMGroup role disagrees with VM membership")
        for key in ("AFFINED", "ANTI_AFFINED"):
            for rule in group.findall("TEMPLATE/" + key):
                if rule.attrib or len(rule):
                    raise ValueError("Malformed native VMGroup rule")
                referenced = [name.strip() for name in (rule.text or "").split(",")]
                if not referenced or any(not name or name not in names for name in referenced):
                    raise ValueError("Native VMGroup rule names an unavailable role")
    if canonical != inverse:
        raise ValueError("Native VMGroup reverse membership is incomplete")
    if not stranded_ids <= vms.keys():
        raise ValueError("Stranded native VMGroup inventory is incomplete")
