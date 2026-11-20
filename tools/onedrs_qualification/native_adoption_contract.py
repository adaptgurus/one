"""Native unowned-VM marker claim. Private daemon only; platform grant validation is separate."""
import concurrent.futures
from pathlib import Path
import re
import secrets
import threading
import uuid
import xml.etree.ElementTree as ET
import xmlrpc.client


def run(ctx):
    rpc, ok, check = (ctx[k] for k in ('rpc', 'ok', 'check'))
    reset, stop, start = (ctx[k] for k in ('reset_case', 'stop', 'start'))
    vm, waitfor = ctx['vm'], ctx['waitfor']
    vms, source, target, cid, ds = (ctx[k] for k in ('vms', 'source', 'target', 'cid', 'ds'))
    out = Path(ctx['OUT']); config = Path(ctx['P']) / 'etc/oned.conf'
    ctx['RESULT'].update(scope='PRIVATE_NATIVE_UNOWNED_VM_ADOPTION_CAS', hypervisor_operations=False,
        grant_scope='NATIVE_DIGEST_AND_REALM_BINDING_ONLY_PLATFORM_GRANT_VALIDATION_SEPARATE')
    reason = 'Private contract: claim a reviewed native VM without changing its workload'
    resource, tenant, environment = 'native-adoption-contract-vm', '0123456789abcdef', 'qualification'
    owner = owner_group = owner_password = None

    def view(vid=vms[0]):
        return ET.fromstring(ok('one.vm.onedrsoperatorinfo', vid))

    def setup(label):
        nonlocal owner, owner_group, owner_password
        reset('adoption-' + label)
        owner_group = int(ok('one.group.allocate', 'adoption-owner-group'))
        owner_password = secrets.token_hex(24)
        owner = int(ok('one.user.allocate', 'adoption-owner', owner_password, 'core', [owner_group]))
        for vid in vms: ok('one.vm.chown', vid, owner, owner_group)
        check('adoption_' + label + '_nonprivileged_native_owner', owner > 0 and owner_group > 0 and view().findtext('UID') == str(owner) and view().findtext('GID') == str(owner_group))

    def args(observed, nonce=None):
        history = ctx['hist'](observed)
        return [int(observed.findtext('ID')), observed.findtext('OPERATOR_SHA256'),
            int(observed.findtext('UID')), int(observed.findtext('GID')),
            observed.findtext('TEMPLATE/OS/UUID'), observed.findtext('DEPLOY_ID'),
            int(history.findtext('HID')), int(history.findtext('CID')),
            int(history.findtext('DS_ID')), int(history.findtext('SEQ')),
            resource, tenant, environment, observed.findtext('OPERATOR_ADOPT_REALM_UUID'),
            'a' * 64, nonce or secrets.token_hex(32), reason]

    def unchanged(observed):
        return view().findtext('OPERATOR_SHA256') == observed.findtext('OPERATOR_SHA256') and view().findtext('RESCHED') == observed.findtext('RESCHED')

    def workload(observed):
        copy = ET.fromstring(ET.tostring(observed))
        for child in list(copy):
            if child.tag.startswith('OPERATOR_') or child.tag == 'USER_TEMPLATE': copy.remove(child)
        return ET.tostring(copy)

    if ctx['SUITE'] == 'adoption-nil':
        setup('nil-os-focused'); stop()
        body = ctx['dbread']('vm_pool', vms[0]); ctx['put'](body, 'TEMPLATE/OS/UUID', '00000000-0000-0000-0000-000000000000')
        ctx['dbwrite']('vm_pool', vms[0], body)
        start('adoption-nil-os-focused-restored'); observed = view()
        check('native_nil_os_identity_is_not_adoptable', observed.findtext('TEMPLATE/OS/UUID') == '00000000-0000-0000-0000-000000000000' and rpc('one.vm.onedrsadoptchecked', *args(observed))[0] is False and unchanged(observed))
        return

    if ctx['SUITE'] == 'adoption-disk':
        setup('native-disk-parser')
        disk_vm = int(ok('one.vm.allocate', 'NAME="adoption-native-volatile-disk" CPU="1" MEMORY="128" VCPU="1" OS=[ARCH="x86_64"] DISK=[TYPE="fs",SIZE="8",FORMAT="raw",TARGET="vda",DEV_PREFIX="vd"]', True))
        ok('one.vm.chown', disk_vm, owner, owner_group)
        ok('one.vm.deploy', disk_vm, source, True, ds, '')
        waitfor(lambda: ctx['is_running_on'](disk_vm, source), 20)
        observed = view(disk_vm)
        disks = observed.findall('TEMPLATE/DISK')
        check('native_allocator_emits_nonempty_reviewed_disk_identity', len(disks) == 1 and int(disks[0].findtext('DISK_ID')) >= 0 and int(disks[0].findtext('SIZE')) > 0 and bool(disks[0].findtext('TYPE')) and disks[0].findtext('TARGET') == 'vda')
        (out / 'adoption-native-readback.xml').write_text(ET.tostring(observed, encoding='unicode') + '\n')
        request = args(observed); response = rpc('one.vm.onedrsadoptchecked', *request)
        claimed = view(disk_vm)
        (out / 'adoption-native-claimed.xml').write_text(ET.tostring(claimed, encoding='unicode') + '\n')
        check('native_disk_vm_adoption_returns_exact_native_id', response[0] is True and response[1] == disk_vm)
        check('native_disk_vm_adoption_preserves_exact_workload', workload(claimed) == workload(observed) and claimed.findtext('RESCHED') == '0')
        check('native_disk_vm_adoption_binds_reviewed_material_and_realm', claimed.findtext('USER_TEMPLATE/LAYERSENTRY_ADOPTION_BASE_SHA256') == request[1] and claimed.findtext('USER_TEMPLATE/LAYERSENTRY_ADOPTION_REALM_UUID') == request[13] and claimed.findtext('USER_TEMPLATE/LAYERSENTRY_ADOPTION_NONCE') == request[15])
        ctx['RESULT']['native_disk_fixture_scope'] = 'NATIVE_ALLOCATOR_AND_INERT_DEPLOY_ONLY_NO_PHYSICAL_BACKING_CLAIM'
        return

    setup('capability'); observed = view()
    (out / 'adoption-native-readback.xml').write_text(ET.tostring(observed, encoding='unicode') + '\n')
    check('adoption_capability_and_actual_realm_are_explicit', observed.findtext('OPERATOR_ADOPT_CAS') == 'NATIVE_UNOWNED_VM_MATERIAL_CAS_V1' and re.fullmatch('[0-9a-f-]{36}', observed.findtext('OPERATOR_ADOPT_REALM_UUID', '')) is not None)
    request = args(observed)
    for label, index, value in [
        ('material', 1, 'b' * 64), ('owner', 2, owner + 1), ('group', 3, owner_group + 1),
        ('privileged-owner', 2, 0), ('privileged-group', 3, 0),
        ('os-uuid', 4, str(uuid.uuid4())), ('deploy-id', 5, 'different-native-deploy-id'),
        ('source', 6, target), ('cluster', 7, cid + 1), ('datastore', 8, ds + 1), ('history', 9, 1),
        ('resource-format', 10, 'not a canonical identifier'), ('tenant-format', 11, '0123456789ABCDEF'),
        ('environment-format', 12, '../environment'), ('realm', 13, str(uuid.uuid4())),
        ('nil-realm', 13, '00000000-0000-0000-0000-000000000000'),
        ('grant', 14, 'INVALID'), ('nonce', 15, 'INVALID'), ('reason', 16, '')]:
        bad = request.copy(); bad[index] = value
        check('adoption_' + label + '_mismatch_refused_without_write', rpc('one.vm.onedrsadoptchecked', *bad)[0] is False and unchanged(observed))
    check('adoption_extra_argument_refused', rpc('one.vm.onedrsadoptchecked', *request, 'extra')[0] is False and unchanged(observed))
    password = secrets.token_hex(24)
    ok('one.user.allocate', 'adoption-outsider', password, 'core', [])
    with xmlrpc.client.ServerProxy('http://127.0.0.1:2633/RPC2', allow_none=True) as api:
        response = api.one.vm.onedrsadoptchecked('adoption-outsider:' + password, *request)
    check('adoption_requires_current_native_vm_authority', response[0] is False and unchanged(observed))
    ok('one.user.enable', owner, False)
    check('disabled_native_owner_refuses_adoption', rpc('one.vm.onedrsadoptchecked', *request)[0] is False and unchanged(observed))
    ok('one.user.enable', owner, True)
    before_workload = workload(observed); before_source = ctx['ledger'](source); before_target = ctx['ledger'](target)
    response = rpc('one.vm.onedrsadoptchecked', *request); adopted = view()
    (out / 'adoption-native-claimed.xml').write_text(ET.tostring(adopted, encoding='unicode') + '\n')
    claims = {
        'LAYERSENTRY_RESOURCE_ID': resource, 'LAYERSENTRY_TENANT_HASH': tenant,
        'LAYERSENTRY_ENVIRONMENT': environment, 'LAYERSENTRY_AUTONOMY_RESOURCE_CLASS': 'NORMAL_VM',
        'LAYERSENTRY_QGA_REQUIRED': 'NO', 'LAYERSENTRY_WORKLOAD_AGENT_REQUIRED': 'NO',
        'LAYERSENTRY_ADOPTION_REALM_UUID': request[13], 'LAYERSENTRY_ADOPTION_GRANT_SHA256': request[14],
        'LAYERSENTRY_ADOPTION_BASE_SHA256': request[1], 'LAYERSENTRY_ADOPTION_NONCE': request[15]}
    check('adoption_returns_exact_native_vm', response[0] is True and response[1] == vms[0])
    check('adoption_persists_exact_all_or_nothing_claim', all(adopted.findtext('USER_TEMPLATE/' + key) == value and len(adopted.findall('USER_TEMPLATE/' + key)) == 1 for key, value in claims.items()) and adopted.findtext('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST/ACTION') == 'VM_ADOPT')
    check('adoption_has_no_workload_scheduler_or_capacity_side_effect', workload(adopted) == before_workload and adopted.findtext('RESCHED') == '0' and ctx['ledger'](source) == before_source and ctx['ledger'](target) == before_target and not ctx['events']('vmm', 'MIGRATE'))
    check('adoption_old_approval_replay_refused', rpc('one.vm.onedrsadoptchecked', *request)[0] is False)
    check('adoption_existing_claim_cannot_be_overwritten_with_fresh_digest', rpc('one.vm.onedrsadoptchecked', *args(adopted))[0] is False)
    ok('one.vm.onedrsblockchecked', vms[0], adopted.findtext('OPERATOR_SHA256'), True, secrets.token_hex(32), 'Private test of subsequent operator receipt')
    after = view()
    check('adoption_receipt_survives_later_native_operator_updates', all(after.findtext('USER_TEMPLATE/' + key) == value for key, value in claims.items()) and after.findtext('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST/ACTION') == 'VM_BLOCK')
    stop(); start('adoption-persistent-restart')
    check('adoption_claim_survives_daemon_restart', all(view().findtext('USER_TEMPLATE/' + key) == value for key, value in claims.items()))

    for label, text in [('empty', 'LAYERSENTRY_RESOURCE_ID=""'), ('vector', 'LAYERSENTRY_RESOURCE_ID=[NESTED="value"]'), ('nested', 'PRIVATE_METADATA=[LAYERSENTRY_SHADOW="value"]'), ('unknown', 'LAYERSENTRY_UNRECOGNIZED="present"')]:
        setup('preclaimed-' + label)
        ok('one.vm.update', vms[0], text, 1); observed = view()
        check('existing_' + label + '_marker_refuses_adoption', rpc('one.vm.onedrsadoptchecked', *args(observed))[0] is False and unchanged(observed))

    setup('concurrent'); observed = view(); request = args(observed)
    barrier = threading.Barrier(3)
    def contend(_):
        barrier.wait(timeout=5)
        return rpc('one.vm.onedrsadoptchecked', *request)
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool: responses = list(pool.map(contend, range(3)))
    check('native_adoption_cas_has_exactly_one_concurrent_winner', sum(response[0] is True for response in responses) == 1)

    setup('stale'); observed = view()
    ok('one.vm.update', vms[0], 'DESCRIPTION="changed after adoption review"', 1)
    check('native_template_change_invalidates_adoption_review', rpc('one.vm.onedrsadoptchecked', *args(observed))[0] is False and not view().findall('USER_TEMPLATE/LAYERSENTRY_RESOURCE_ID'))
    ok('one.vm.migrate', vms[0], target, True, True, ds, 0)
    waitfor(lambda: len(ctx['events']('vmm', 'MIGRATE')) == 1)
    pending = view()
    check('unresolved_native_driver_work_refuses_adoption', rpc('one.vm.onedrsadoptchecked', *args(pending))[0] is False and not view().findall('USER_TEMPLATE/LAYERSENTRY_RESOURCE_ID'))
    ctx['release_driver']('MIGRATE', vms[0]); waitfor(lambda: ctx['is_running_on'](vms[0], target))
    check('native_source_movement_invalidates_adoption_review', rpc('one.vm.onedrsadoptchecked', *args(observed))[0] is False and not view().findall('USER_TEMPLATE/LAYERSENTRY_RESOURCE_ID'))

    setup('stale-owner-group'); observed = view()
    other_group = int(ok('one.group.allocate', 'adoption-other-group'))
    ok('one.user.chgrp', owner, other_group)
    user = ET.fromstring(ok('one.user.info', owner))
    if str(owner_group) in [n.text for n in user.findall('GROUPS/ID')]:
        ok('one.user.delgroup', owner, owner_group)
    check('native_owner_group_membership_change_refuses_adoption', rpc('one.vm.onedrsadoptchecked', *args(view()))[0] is False and unchanged(observed))

    setup('nil-os'); stop()
    body = ctx['dbread']('vm_pool', vms[0]); ctx['put'](body, 'TEMPLATE/OS/UUID', '00000000-0000-0000-0000-000000000000')
    ctx['dbwrite']('vm_pool', vms[0], body)
    start('adoption-nil-os-restored'); observed = view()
    check('native_nil_os_identity_is_not_adoptable', observed.findtext('TEMPLATE/OS/UUID') == '00000000-0000-0000-0000-000000000000' and rpc('one.vm.onedrsadoptchecked', *args(observed))[0] is False and unchanged(observed))

    setup('pending-cleanup'); stop()
    import sqlite3
    cleanup = {'ONE_DRS_CLEANUP_PENDING': 1, 'ONE_DRS_CLEANUP_NONCE': secrets.token_hex(32), 'ONE_DRS_CLEANUP_OWNER': secrets.token_hex(32)}
    body = ctx['dbread']('vm_pool', vms[0])
    for key, value in cleanup.items(): ctx['put'](ctx['hist'](body), key, value)
    ctx['dbwrite']('vm_pool', vms[0], body)
    with sqlite3.connect(ctx['DB']) as con:
        row = con.execute('SELECT seq,body FROM history WHERE vid=? ORDER BY seq DESC LIMIT 1', (vms[0],)).fetchone()
        history = ET.fromstring(row[1])
        for key, value in cleanup.items(): ctx['put'](history, key, value)
        con.execute('UPDATE history SET body=? WHERE vid=? AND seq=?', (ET.tostring(history, encoding='unicode'), vms[0], row[0]))
    start('adoption-pending-cleanup-restored'); observed = view()
    check('persisted_pending_native_cleanup_refuses_adoption', ctx['hist'](observed).findtext('ONE_DRS_CLEANUP_PENDING') == '1' and rpc('one.vm.onedrsadoptchecked', *args(observed))[0] is False and unchanged(observed))

    setup('restricted'); original_config = config.read_text(); stop()
    config.write_text(original_config + '\nVM_RESTRICTED_ATTR="LAYERSENTRY_RESOURCE_ID"\n')
    start('adoption-restricted-fields'); observed = view()
    with xmlrpc.client.ServerProxy('http://127.0.0.1:2633/RPC2', allow_none=True) as api:
        response = api.one.vm.onedrsadoptchecked('adoption-owner:' + owner_password, *args(observed))
    check('native_restricted_adoption_fields_refuse_nonadmin_claim', response[0] is False)
    persisted = ctx['dbread']('vm_pool', vms[0])
    check('restricted_field_refusal_has_no_cached_or_persisted_partial_claim', unchanged(observed) and not view().findall('USER_TEMPLATE/LAYERSENTRY_RESOURCE_ID') and not view().findall('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST') and not persisted.findall('USER_TEMPLATE/LAYERSENTRY_RESOURCE_ID') and not persisted.findall('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST') and not ctx['events']('vmm', 'MIGRATE'))
    stop(); config.write_text(original_config); start('adoption-restricted-fields-restored')

    setup('db-failure'); observed = view()
    ctx['install_failure']('adoption_vm_write', 'vm_pool', 'UPDATE', "NEW.oid=" + str(vms[0]) + " AND NEW.body LIKE '%<LAYERSENTRY_ADOPTION_NONCE>%'")
    response = rpc('one.vm.onedrsadoptchecked', *args(observed))
    check('failed_adoption_persistence_is_not_acknowledged', response[0] is False)
    persisted = ctx['dbread']('vm_pool', vms[0])
    check('failed_adoption_persistence_leaves_no_partial_claim', unchanged(observed) and not view().findall('USER_TEMPLATE/LAYERSENTRY_RESOURCE_ID') and not view().findall('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST') and not persisted.findall('USER_TEMPLATE/LAYERSENTRY_RESOURCE_ID') and not persisted.findall('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST'))
    ctx['remove_failure']('adoption_vm_write')
    check('failed_adoption_write_does_not_poison_cached_material', rpc('one.vm.onedrsadoptchecked', *args(observed))[0] is True)

    setup('realm-config'); observed = view(); request = args(observed); original_config = config.read_text()
    for label, setting in [('absent', ''), ('nil', 'ONE_DRS_INSTALLATION_UUID="00000000-0000-0000-0000-000000000000"\n'), ('malformed', 'ONE_DRS_INSTALLATION_UUID="NOT-A-UUID"\n')]:
        stop()
        without_realm = re.sub(r'(?m)^ONE_DRS_INSTALLATION_UUID\s*=.*\n?', '', original_config)
        config.write_text(without_realm + '\n' + setting)
        start('adoption-realm-' + label)
        current = view()
        check('native_' + label + '_realm_is_not_advertised', current.find('OPERATOR_ADOPT_REALM_UUID') is None)
        check('native_' + label + '_realm_refuses_claim', rpc('one.vm.onedrsadoptchecked', *request)[0] is False and unchanged(observed))
    stop(); config.write_text(original_config); start('adoption-realm-restored')
    check('restored_configured_native_realm_is_observed', view().findtext('OPERATOR_ADOPT_REALM_UUID') == request[13])
    ctx['RESULT']['native_claim_scope'] = 'METADATA_ONLY_NO_POWER_DISK_NETWORK_SCHEDULER_OR_OWNER_CHANGE'
