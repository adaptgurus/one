"""Real private-daemon maintenance CAS contracts; scheduler and hypervisor are inert."""
import concurrent.futures
from pathlib import Path
import secrets
import sqlite3
import threading
import xml.etree.ElementTree as ET
import xmlrpc.client


def run(ctx):
    rpc, ok, check = (ctx[k] for k in ('rpc', 'ok', 'check'))
    reset, stop, start = (ctx[k] for k in ('reset_case', 'stop', 'start'))
    vm, host, waitfor = (ctx[k] for k in ('vm', 'host', 'waitfor'))
    source, target, cid, ds = (ctx[k] for k in ('source', 'target', 'cid', 'ds'))
    vms, out = ctx['vms'], Path(ctx['OUT'])
    ctx['RESULT']['scope'] = 'PRIVATE_NATIVE_DISABLED_SOURCE_RESCHEDULE_CAS'
    ctx['RESULT']['hypervisor_operations'] = False
    ctx['RESULT']['reserve_scope'] = 'DISABLED_TO_ISOLATE_REVIEWED_MAINTENANCE_REQUEST'
    reason = 'Private contract: reviewed evacuation of this disabled native source'

    def view(vid=vms[0]):
        raw = ok('one.vm.onedrsoperatorinfo', vid)
        return ET.fromstring(raw)

    def args(snapshot, nonce=None):
        history = max(snapshot.findall('HISTORY_RECORDS/HISTORY'), key=lambda n: int(n.findtext('SEQ')))
        return [int(snapshot.findtext('ID')), snapshot.findtext('OPERATOR_SHA256'),
                int(history.findtext('HID')), int(history.findtext('CID')),
                int(history.findtext('DS_ID')), int(history.findtext('SEQ')),
                nonce or secrets.token_hex(32), reason]

    def disabled():
        ok('one.host.status', source, 1)
        check('source_is_native_disabled', host(source).findtext('STATE') == '4')

    def unchanged(before):
        after = view()
        return after.findtext('OPERATOR_SHA256') == before.findtext('OPERATOR_SHA256') and after.findtext('RESCHED') == '0'

    if ctx['SUITE'] == 'resched-hostrace':
        reset('resched-cluster-move'); disabled(); observed = view()
        foreign = int(ok('one.cluster.allocate', 'resched-moved-source-cluster'))
        ok('one.cluster.update', foreign, 'ONE_DRS=[AUTOMATION="manual",POLICY="balance",ENABLED="NO"]', 1)
        ok('one.cluster.addhost', foreign, source)
        check('native_source_reassignment_is_visible', host(source).findtext('CLUSTER_ID') == str(foreign))
        check('source_cluster_reassignment_invalidates_reviewed_reschedule', rpc('one.vm.reschedchecked', *args(observed))[0] is False and view().findtext('RESCHED') == '0' and not ctx['events']('vmm', 'MIGRATE'))
        return

    reset('resched-capability')
    observed = view()
    (out / 'resched-native-readback.xml').write_text(ET.tostring(observed, encoding='unicode') + '\n')
    check('checked_reschedule_capability_is_independent_and_exact', observed.findtext('OPERATOR_CAS') == 'NATIVE_VM_MATERIAL_CAS_V1' and observed.findtext('OPERATOR_RESCHED_CAS') == 'NATIVE_DISABLED_SOURCE_VM_MATERIAL_CAS_V1')
    check('enabled_source_cannot_be_evacuated_through_checked_reschedule', rpc('one.vm.reschedchecked', *args(observed))[0] is False and unchanged(observed))
    disabled()
    observed = view()
    for name, index, value in [('sha', 1, 'f' * 64), ('source', 2, target), ('cluster', 3, cid + 1), ('datastore', 4, ds + 1), ('history', 5, 1), ('negative-source', 2, -1), ('nonce', 6, 'INVALID')]:
        requested = args(observed); requested[index] = value
        check('reviewed_resched_' + name + '_mismatch_refused', rpc('one.vm.reschedchecked', *requested)[0] is False and unchanged(observed))
    check('checked_resched_extra_argument_refused', rpc('one.vm.reschedchecked', *args(observed), 'extra')[0] is False and unchanged(observed))
    check('checked_resched_empty_reason_refused', rpc('one.vm.reschedchecked', *(args(observed)[:-1] + ['']))[0] is False and unchanged(observed))
    password = secrets.token_hex(24)
    ok('one.user.allocate', 'resched-unprivileged', password, 'core', [])
    with xmlrpc.client.ServerProxy('http://127.0.0.1:2633/RPC2', allow_none=True) as api:
        response = api.one.vm.reschedchecked('resched-unprivileged:' + password, *args(observed))
    check('checked_resched_requires_current_native_vm_authority', response[0] is False and unchanged(observed))
    nonce = secrets.token_hex(32); request = args(observed, nonce)
    response = rpc('one.vm.reschedchecked', *request)
    accepted = view()
    receipt = accepted.find('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST')
    check('checked_resched_returns_exact_native_vm', response[0] is True and response[1] == vms[0])
    check('native_flag_and_operator_receipt_persist_together', accepted.findtext('RESCHED') == '1' and receipt is not None and receipt.findtext('NONCE') == nonce and receipt.findtext('ACTION') == 'VM_RESCHED' and receipt.findtext('REASON') == reason)
    check('reschedule_does_not_claim_physical_evacuation', ctx['is_running_on'](vms[0], source) and not ctx['events']('vmm', 'MIGRATE'))
    check('reviewed_reschedule_replay_is_refused', rpc('one.vm.reschedchecked', *request)[0] is False)
    check('already_queued_vm_cannot_accept_second_reschedule', rpc('one.vm.reschedchecked', *args(accepted))[0] is False)
    stop(); start('resched-persistent-restart')
    durable = view()
    check('native_resched_request_survives_daemon_restart', durable.findtext('RESCHED') == '1' and durable.findtext('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST/NONCE') == nonce)
    check('restart_does_not_reopen_consumed_approval', rpc('one.vm.reschedchecked', *request)[0] is False)

    reset('resched-concurrent'); disabled(); observed = view(); request = args(observed)
    barrier = threading.Barrier(3)
    def submit(_):
        barrier.wait(timeout=5)
        return rpc('one.vm.reschedchecked', *request)
    with concurrent.futures.ThreadPoolExecutor(max_workers=3) as pool:
        replies = list(pool.map(submit, range(3)))
    check('concurrent_reviewed_resched_has_exactly_one_winner', sum(r[0] is True for r in replies) == 1 and view().findtext('RESCHED') == '1')

    reset('resched-host-state'); disabled(); observed = view()
    ok('one.host.status', source, 0)
    check('re_enabled_source_refuses_old_maintenance_review', rpc('one.vm.reschedchecked', *args(observed))[0] is False and unchanged(observed))

    reset('resched-owner'); disabled(); observed = view()
    owner = int(ok('one.user.allocate', 'resched-new-owner', secrets.token_hex(24), 'core', []))
    ok('one.vm.chown', vms[0], owner, -1)
    check('owner_change_invalidates_reviewed_reschedule', rpc('one.vm.reschedchecked', *args(observed))[0] is False and view().findtext('RESCHED') == '0')

    reset('resched-scope'); disabled(); observed = view()
    ok('one.vm.update', vms[0], 'LAYERSENTRY_RESOURCE_ID="changed-after-review"', 1)
    check('resource_marker_change_invalidates_reviewed_reschedule', rpc('one.vm.reschedchecked', *args(observed))[0] is False and view().findtext('RESCHED') == '0')
    ok('one.vm.update', vms[0], 'ONEDRS_BLOCKED="YES"', 1)
    blocked = view()
    check('current_native_block_cannot_be_overridden_by_fresh_review', rpc('one.vm.reschedchecked', *args(blocked))[0] is False and unchanged(blocked))

    reset('resched-pending'); observed = view()
    ok('one.vm.migrate', vms[0], target, True, True, ds, 0)
    waitfor(lambda: len(ctx['events']('vmm', 'MIGRATE')) == 1)
    disabled()
    check('in_flight_native_operation_refuses_old_reschedule', rpc('one.vm.reschedchecked', *args(observed))[0] is False)
    pending = view()
    check('in_flight_native_operation_refuses_fresh_reschedule', rpc('one.vm.reschedchecked', *args(pending))[0] is False and pending.findtext('RESCHED') == '0')
    ctx['release_driver']('MIGRATE', vms[0])
    waitfor(lambda: ctx['is_running_on'](vms[0], target))
    check('completed_source_change_refuses_old_reschedule', rpc('one.vm.reschedchecked', *args(observed))[0] is False and view().findtext('RESCHED') == '0')

    reset('resched-native-placement'); stop()
    import base64, contextlib, hashlib, io, json, runpy, sys, time
    import yaml
    from pulp import PULP_CBC_CMD
    from lib.optimizer_parser import OptimizerParser
    for hid in [source, target]:
        body = ctx['dbread']('host_pool', hid)
        ctx['put'](body, 'HOST_SHARE/TOTAL_CPU', body.findtext('HOST_SHARE/MAX_CPU'))
        ctx['put'](body, 'HOST_SHARE/TOTAL_MEM', body.findtext('HOST_SHARE/MAX_MEM'))
        ctx['dbwrite']('host_pool', hid, body)
        stamp = int(time.time()); monitor = ET.Element('MONITORING')
        ET.SubElement(monitor, 'ID').text = str(hid); ET.SubElement(monitor, 'TIMESTAMP').text = str(stamp)
        capacity = ET.SubElement(monitor, 'CAPACITY')
        for key, value in {'USED_CPU': 0, 'USED_MEMORY': 0, 'FREE_CPU': 800, 'FREE_MEMORY': 8388608}.items(): ET.SubElement(capacity, key).text = str(value)
        ET.SubElement(monitor, 'SYSTEM')
        with sqlite3.connect(ctx['DB']) as con:
            con.execute('DELETE FROM host_monitoring WHERE hid=?', (hid,))
            con.execute('INSERT INTO host_monitoring(hid,last_mon_time,body) VALUES(?,?,?)', (hid, stamp, ET.tostring(monitor, encoding='unicode')))
    start('resched-native-placement-ready'); ctx['cluster'](); disabled()
    config = Path(ctx['D']) / 'resched-native-solver.conf'
    config.write_text(yaml.safe_dump({'DEFAULT_SCHED': {'SOLVER': 'CBC', 'SOLVER_PATH': PULP_CBC_CMD().path}}))
    OptimizerParser.CONFIG_FILE_PATH = str(config)
    queue = Path(ctx['P']) / 'var/checked-api-fixture'
    previous = {p.name for p in queue.glob('*.input.xml')}
    request = args(view())
    check('reviewed_resched_requests_native_placement', rpc('one.vm.reschedchecked', *request)[0] is True)
    captured = waitfor(lambda: next((p for p in queue.glob('*.input.xml') if p.name not in previous), None), timeout=30)
    raw = captured.read_bytes(); (out / 'resched-native-place-input.xml').write_bytes(raw)
    production = runpy.run_path(str(Path(ctx['D']) / 'native-one-drs-source/place'))
    output, diagnostic = io.StringIO(), io.StringIO(); original_stdin = sys.stdin
    try:
        sys.stdin = io.StringIO(base64.b64encode(raw).decode())
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(diagnostic):
            try: production['main']()
            except SystemExit as completed: rc = completed.code
    finally: sys.stdin = original_stdin
    rendered = output.getvalue(); (out / 'resched-production-place-output.xml').write_text(rendered)
    (out / 'resched-production-place-diagnostic.log').write_text(diagnostic.getvalue())
    generated = ET.fromstring(rendered); actions = generated.findall('ACTION')
    check('production_native_place_proposes_exact_scoped_migration', rc == 0 and len(actions) == 1 and actions[0].findtext('VM_ID') == str(vms[0]) and actions[0].findtext('HOST_ID') == str(target) and actions[0].findtext('OPERATION') == 'migrate')
    dest = queue / (secrets.token_hex(8) + '.json'); temp = dest.with_suffix('.tmp')
    temp.write_text(json.dumps({'cid': -1, 'operation': 'PLACE', 'xml': rendered})); temp.replace(dest)
    waitfor(lambda: len(ctx['events']('vmm', 'MIGRATE')) == 1)
    pending = vm(vms[0]); history = ctx['hist'](pending)
    check('native_resched_retains_driver_and_capacity_enforcement', history.findtext('ENFORCE_CAPACITY') == '1' and history.findtext('DRIVER_REQUEST_PENDING') == '1' and len(history.findtext('DRIVER_REQUEST_TOKEN', '')) == 64)
    ctx['release_driver']('MIGRATE', vms[0]); waitfor(lambda: ctx['is_running_on'](vms[0], target))
    check('native_resched_placement_completes_and_clears_flag', vm(vms[0]).findtext('RESCHED') == '0' and ctx['ledger'](source)['ids'] == [vms[1]] and ctx['ledger'](target)['ids'] == [vms[0], vms[2]])
    ctx['RESULT']['native_placement'] = {'input_sha256': hashlib.sha256(raw).hexdigest(), 'output_sha256': hashlib.sha256(rendered.encode()).hexdigest(), 'generator': 'EXACT_PRODUCTION_PLACE_ENTRYPOINT', 'physical_driver': 'INERT_PRIVATE_FIXTURE'}

    reset('resched-db-failure'); disabled(); observed = view()
    ctx['install_failure']('resched_vm_write', 'vm_pool', 'UPDATE', "NEW.oid=" + str(vms[0]) + " AND NEW.body LIKE '%<RESCHED>1</RESCHED>%'")
    requested = args(observed)
    queue = Path(ctx['P']) / 'var/checked-api-fixture'
    before_inputs = {p.name for p in queue.glob('*.input.xml')}
    response = rpc('one.vm.reschedchecked', *requested)
    check('failed_native_resched_commit_is_not_success', response[0] is False)
    check('failed_native_resched_commit_has_no_durable_flag_or_receipt', unchanged(observed) and not view().findall('USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST') and not ctx['events']('vmm', 'MIGRATE'))
    time.sleep(0.25)
    check('failed_native_resched_commit_never_triggers_placement', before_inputs == {p.name for p in queue.glob('*.input.xml')})
    ctx['remove_failure']('resched_vm_write')
    # Deliberately inspect after failure; do not auto-retry an uncertain mutation.
    check('failed_native_resched_requires_explicit_readback', view().findtext('OPERATOR_SHA256') == observed.findtext('OPERATOR_SHA256'))
    ctx['RESULT']['native_operator_receipt'] = {'action': 'VM_RESCHED', 'native_flag': 'RESCHED', 'capability': 'NATIVE_DISABLED_SOURCE_VM_MATERIAL_CAS_V1'}
