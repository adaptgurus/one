"""Native VMGroup admission contracts for the private capacity harness.

The caller owns the loopback-only PID/mount/network namespace, disposable native
DB and inert drivers. This module does not create credentials, contact an
installed daemon, or claim a hypervisor/physical-failure qualification. Ordinary
RPCs use their real enforce flag; no synthetic group-admission endpoint exists.
"""
import concurrent.futures
from pathlib import Path
import json
import sqlite3
import threading
import xml.etree.ElementTree as ET


def run(ctx):
    """Run ordinary enforced/native membership cases; return checked-case state."""
    required = ('rpc ok check vm host cluster stop start reset_case dbread dbwrite '
                'put controls events waitfor ledger cid source target ds vms F D DB').split()
    if any(name not in ctx for name in required):
        raise AssertionError('Incomplete private native contract context')
    rpc, ok, check = (ctx[k] for k in ('rpc', 'ok', 'check'))
    vm, host, stop, start = (ctx[k] for k in ('vm', 'host', 'stop', 'start'))
    reset, dbread, dbwrite, put = (ctx[k] for k in ('reset_case', 'dbread', 'dbwrite', 'put'))
    controls, events, waitfor, ledger = (ctx[k] for k in ('controls', 'events', 'waitfor', 'ledger'))
    cid, source, target, ds = (ctx[k] for k in ('cid', 'source', 'target', 'ds'))
    vms = list(ctx['vms'])
    d, db, fixture = (Path(ctx[k]).resolve() for k in ('D', 'DB', 'F'))
    if d.parent != Path('/root') or not d.name.startswith('ls-onedrs-checked-api-runtime-'):
        raise AssertionError('Dedicated private native runtime required')
    if db != d / 'prefix/var/one.db' or fixture != d / 'prefix/var/capacity-fixture':
        raise AssertionError('Unexpected fixture database or driver custody')
    isolation = json.loads((d / 'evidence/network-isolation.json').read_text())
    if isolation.get('host_namespaces_distinct') is not True or isolation.get('routes'):
        raise AssertionError('Private loopback-only isolation evidence required')

    def current(vid):
        return max(vm(vid).findall('HISTORY_RECORDS/HISTORY'),
                   key=lambda item: int(item.findtext('SEQ', '-1')), default=None)

    def running(vid, hid):
        body = vm(vid)
        item = max(body.findall('HISTORY_RECORDS/HISTORY'),
                   key=lambda h: int(h.findtext('SEQ', '-1')), default=None)
        return (body.findtext('STATE') == '3' and body.findtext('LCM_STATE') == '3'
                and item is not None and item.findtext('HID') == str(hid))

    def group_xml(gid):
        return ET.fromstring(ok('one.vmgroup.info', gid))

    def group(label, roles, rules=''):
        return int(ok('one.vmgroup.allocate', 'NAME="group-contract-' + label + '" ' + roles + ' ' + rules))

    def join(vid, gid, role='replica'):
        ok('one.vm.vmgroupadd', vid, gid, role)
        check('group_join_' + str(gid) + '_' + str(vid),
              vm(vid).findtext('TEMPLATE/VMGROUP/VMGROUP_ID') == str(gid)
              and vm(vid).findtext('TEMPLATE/VMGROUP/ROLE') == role)

    def history(vid):
        root = vm(vid).find('HISTORY_RECORDS')
        return ET.tostring(root) if root is not None else b''

    def driver_calls():
        return len(events('vmm')) + len(events('tm'))

    def refused(label, vid, hid, deploy=False):
        before_history, before_drivers = history(vid), driver_calls()
        before_ledgers = {h: ledger(h) for h in all_hosts}
        reply = (rpc('one.vm.deploy', vid, hid, True, ds, '') if deploy else
                 rpc('one.vm.migrate', vid, hid, True, True, ds, 0))
        check(label + '_refused_before_admission', reply[0] is False)
        check(label + '_no_history_or_driver_publication',
              history(vid) == before_history and driver_calls() == before_drivers)
        check(label + '_no_capacity_change', {h: ledger(h) for h in all_hosts} == before_ledgers)

    def release(operation, vid, result='SUCCESS'):
        (fixture / ('release-' + operation + '-' + str(vid))).write_text(result)

    def migrate(label, vid, hid, enforce=True, complete=True):
        before = len(events('vmm', 'MIGRATE'))
        check(label + '_accepted', rpc('one.vm.migrate', vid, hid, True, enforce, ds, 0)[0] is True)
        waitfor(lambda: len(events('vmm', 'MIGRATE')) == before + 1)
        check(label + '_durable_enforcement', current(vid).findtext('ENFORCE_CAPACITY') == ('1' if enforce else '0'))
        if complete:
            release('MIGRATE', vid)
            waitfor(lambda: running(vid, hid))
            check(label + '_native_completion', running(vid, hid))

    reset('group-bootstrap')
    spare = int(ok('one.host.allocate', 'group-spare-a', 'capacity', 'capacity', cid))
    spare2 = int(ok('one.host.allocate', 'group-spare-b', 'capacity', 'capacity', cid))
    all_hosts = [source, target, spare, spare2]
    stop()
    # Capacity is deliberately ample: group-rule refusals must not be capacity
    # refusals. Fixture edits occur only while this disposable daemon is stopped.
    for hid in all_hosts:
        body = dbread('host_pool', hid)
        put(body, 'STATE', 2)
        put(body, 'PREV_STATE', 2)
        put(body, 'HOST_SHARE/MAX_CPU', 800)
        put(body, 'HOST_SHARE/MAX_MEM', 8388608)
        for key, value in {'ARCH': 'x86_64', 'HYPERVISOR': 'kvm', 'PIN_POLICY': 'NONE'}.items():
            put(body, 'TEMPLATE/' + key, value)
        dbwrite('host_pool', hid, body, state=2)
    baseline = d / 'vmgroup-baseline.db'
    if baseline.exists():
        raise AssertionError('Refusing to overwrite group baseline')
    with sqlite3.connect(db) as connection, sqlite3.connect(baseline) as backup:
        connection.backup(backup)

    if ctx.get('SUITE') == 'vmgroup-checked':
        return run_checked(ctx, baseline, all_hosts, spare, spare2)
    if ctx.get('SUITE') == 'vmgroup-persistence':
        return run_persistence(ctx, baseline)

    def fresh(label):
        reset('group-' + label, snapshot=baseline)
        controls(MIGRATE='HOLD')

    fresh('contradictory-rules')
    reply = rpc('one.vmgroup.allocate', 'NAME="group-contradictory" ROLE=[NAME="web"] ROLE=[NAME="app"] AFFINED="web,app" ANTI_AFFINED="web,app"')
    check('group_contradictory_native_rules_refused', reply[0] is False)

    fresh('host-constraints')
    gid = group('host-constraints', 'ROLE=[NAME="replica",HOST_AFFINED="' + ','.join(map(str, [source, target, spare])) + '",HOST_ANTI_AFFINED="' + str(target) + '"]')
    join(vms[0], gid)
    refused('group_host_deny_overrides_allow', vms[0], target)
    refused('group_host_outside_allow', vms[0], spare2)
    migrate('group_allowed_host', vms[0], spare)

    fresh('intra-anti')
    gid = group('intra-anti', 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
    join(vms[0], gid)
    join(vms[2], gid)
    refused('group_intra_role_occupied_host', vms[0], target)
    migrate('group_intra_role_free_host', vms[0], spare)

    fresh('inter-anti')
    gid = group('inter-anti', 'ROLE=[NAME="web"] ROLE=[NAME="app"]', 'ANTI_AFFINED="web,app"')
    join(vms[0], gid, 'web')
    join(vms[1], gid, 'web')
    join(vms[2], gid, 'app')
    check('group_inter_role_does_not_invent_intra_role_anti', running(vms[0], source) and running(vms[1], source))
    refused('group_inter_role_occupied_host', vms[0], target)
    migrate('group_inter_role_free_host', vms[0], spare)

    fresh('affinity')
    gid = group('affinity', 'ROLE=[NAME="replica",POLICY="AFFINED"]')
    join(vms[0], gid)
    join(vms[1], gid)
    refused('group_affined_member_requires_peer_host', vms[0], target)

    fresh('unplaced')
    gid = group('unplaced', 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
    extra = [int(ok('one.vm.allocate', 'NAME="group-new-' + str(i) + '" CPU="1" MEMORY="128" VCPU="1" OS=[ARCH="x86_64"] VMGROUP=[VMGROUP_ID="' + str(gid) + '",ROLE="replica"]', True)) for i in range(2)]
    controls(DEPLOY='HOLD', MIGRATE='HOLD')
    check('group_unplaced_first_deploy_accepted', rpc('one.vm.deploy', extra[0], source, True, ds, '')[0] is True)
    waitfor(lambda: len(events('vmm', 'DEPLOY')) == 1)
    refused('group_unplaced_second_defers_unresolved_peer', extra[1], target, deploy=True)
    release('DEPLOY', extra[0])
    waitfor(lambda: running(extra[0], source))
    check('group_unplaced_second_deploy_after_settlement', rpc('one.vm.deploy', extra[1], target, True, ds, '')[0] is True)
    waitfor(lambda: len(events('vmm', 'DEPLOY')) == 2)
    release('DEPLOY', extra[1])
    waitfor(lambda: running(extra[1], target))
    check('group_unplaced_initial_placement_progresses', running(extra[0], source) and running(extra[1], target))

    for trial in range(3):
        fresh('concurrent-' + str(trial))
        gid = group('concurrent', 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
        join(vms[0], gid)
        join(vms[2], gid)
        moves = [(vms[0], spare), (vms[2], spare2)]
        before = {vid: history(vid) for vid, _ in moves}
        barrier = threading.Barrier(2)
        def contend(move):
            barrier.wait(timeout=5)
            return rpc('one.vm.migrate', move[0], move[1], True, True, ds, 0)
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            replies = list(pool.map(contend, moves))
        winners = [i for i, reply in enumerate(replies) if reply[0] is True]
        check('group_concurrent_' + str(trial) + '_one_admission', len(winners) == 1)
        winner = winners[0]
        loser = 1 - winner
        waitfor(lambda: len(events('vmm', 'MIGRATE')) == 1)
        check('group_concurrent_' + str(trial) + '_loser_has_no_history', history(moves[loser][0]) == before[moves[loser][0]])
        release('MIGRATE', moves[winner][0])
        waitfor(lambda: running(*moves[winner]))
        migrate('group_concurrent_' + str(trial) + '_deferred_progress', *moves[loser])
        check('group_concurrent_' + str(trial) + '_distinct_final_hosts', all(running(*move) for move in moves))

    fresh('force')
    gid = group('force', 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
    join(vms[0], gid)
    join(vms[2], gid)
    migrate('group_explicit_force', vms[0], target, enforce=False, complete=False)
    refused('group_force_still_publishes_unresolved_peer', vms[2], spare)
    release('MIGRATE', vms[0])
    waitfor(lambda: running(vms[0], target))
    migrate('group_enforced_move_after_force_settlement', vms[2], spare)

    fresh('restart-membership')
    gid = group('restart-membership', 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"] ROLE=[NAME="unused"]')
    join(vms[0], gid)
    join(vms[2], gid)
    migrate('group_unresolved_before_restart', vms[0], spare, complete=False)
    outstanding = current(vms[0]).findtext('DRIVER_REQUEST_TOKEN')
    check('group_unresolved_request_persisted', bool(outstanding) and current(vms[0]).findtext('DRIVER_REQUEST_PENDING') == '1')
    check('group_current_process_recovery_cannot_replace_request', rpc('one.vm.recover', vms[0], 0)[0] is False)
    stop(crash=True)
    start('group-unresolved-restart')
    refused('group_unresolved_after_restart', vms[2], spare2)
    before = ET.tostring(group_xml(gid))
    mutations = [
        ('join', ('one.vm.vmgroupadd', vms[1], gid, 'unused')),
        ('leave', ('one.vm.vmgroupdel', vms[2])),
        ('role_add', ('one.vmgroup.roleadd', gid, 'ROLE=[NAME="extra"]')),
        ('role_update', ('one.vmgroup.roleupdate', gid, 1, 'ROLE=[NAME="unused",HOST_AFFINED="' + str(source) + '"]')),
        ('role_delete', ('one.vmgroup.roledelete', gid, 1)),
        ('delete', ('one.vmgroup.delete', gid)),
    ]
    for label, args in mutations:
        check('group_unresolved_' + label + '_refused', rpc(*args)[0] is False)
        check('group_unresolved_' + label + '_authority_unchanged', ET.tostring(group_xml(gid)) == before)
    check('group_unresolved_peer_keeps_original_membership', vm(vms[2]).findtext('TEMPLATE/VMGROUP/VMGROUP_ID') == str(gid))
    # Explicit administrator recovery after a process restart retires the old
    # process ticket. This is operator reconciliation, never automated recovery.
    ok('one.vm.recover', vms[0], 0)
    waitfor(lambda: running(vms[0], source))
    check('group_operator_recovery_retires_previous_process_ticket',
          current(vms[0]).findtext('DRIVER_REQUEST_PENDING') == '0')
    ok('one.vm.vmgroupdel', vms[2])
    join(vms[2], gid)
    ok('one.vmgroup.roleadd', gid, 'ROLE=[NAME="settled-extra"]')
    check('group_settled_membership_and_role_edits_progress', any(role.findtext('NAME') == 'settled-extra' for role in group_xml(gid).findall('ROLES/ROLE')))

    for action, state in [('poweroff', '8'), ('suspend', '5')]:
        fresh('settled-' + action)
        gid = group('settled-' + action, 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
        join(vms[0], gid)
        join(vms[2], gid)
        ok('one.vm.action', action, vms[2])
        waitfor(lambda: vm(vms[2]).findtext('STATE') == state)
        check('group_' + action + '_settled', vm(vms[2]).findtext('LCM_STATE') == '0')
        refused('group_' + action + '_placement_remains_occupied', vms[0], target)
        migrate('group_' + action + '_other_host_allowed', vms[0], spare)

    run_persistence(ctx, baseline)
    return {'baseline': baseline, 'spare': spare, 'spare2': spare2, 'all_hosts': all_hosts}


def run_checked(ctx, baseline, all_hosts, spare, spare2):
    """Exercise checked-plan groups through the actual API and LCM boundaries."""
    rpc, ok, check = (ctx[k] for k in ('rpc', 'ok', 'check'))
    vm, host, cluster = (ctx[k] for k in ('vm', 'host', 'cluster'))
    reset, controls, emit, apply = (ctx[k] for k in ('reset_case', 'controls', 'emit', 'apply'))
    waitfor, ledger, hist = (ctx[k] for k in ('waitfor', 'ledger', 'hist'))
    events, release = (ctx[k] for k in ('events', 'release_driver'))
    cid, source, target, ds = (ctx[k] for k in ('cid', 'source', 'target', 'ds'))
    vms = ctx['vms']
    ctx['RESULT']['scope'] = 'PRIVATE_NATIVE_CHECKED_VMGROUP_ADMISSION_INERT_MADS'
    ctx['RESULT']['reserve_scope'] = 'DISABLED_TO_ISOLATE_NATIVE_GROUP_GUARDS'

    def fresh(label):
        reset('checked-group-' + label, snapshot=baseline)
        controls(MIGRATE='HOLD')

    def group():
        gid = int(ok('one.vmgroup.allocate',
            'NAME="checked-group" ROLE=[NAME="replica",POLICY="ANTI_AFFINED"] ROLE=[NAME="unused"]'))
        ok('one.vm.vmgroupadd', vms[0], gid, 'replica')
        ok('one.vm.vmgroupadd', vms[2], gid, 'replica')
        return gid

    def running(vid, hid):
        return ctx['is_running_on'](vid, hid) and vm(vid).findtext('STATE') == '3'

    def before():
        return (hist(vm(vms[0])).findtext('SEQ'),
                {hid: ledger(hid) for hid in all_hosts})

    def unchanged(label, snapshot):
        check(label + '_no_history_or_reservation', before() == snapshot)
        check(label + '_no_migration_driver', not events('vmm', 'MIGRATE'))

    fresh('allowed')
    group()
    emit([(vms[0], spare, ds)])
    check('checked_group_approved_plan_is_eligible',
          cluster().findtext('ONE_DRS_PLAN_ELIGIBILITY/STATE') == 'ELIGIBLE')
    check('checked_group_allowed_plan_accepted', apply()[0] is True)
    waitfor(lambda: len(events('vmm', 'MIGRATE')) == 1)
    current = hist(vm(vms[0]))
    check('checked_group_history_has_native_generation_and_ticket',
          current.findtext('CHECKED_PLAN_GENERATION') == cluster().findtext('PLAN/GENERATION')
          and current.findtext('DRIVER_REQUEST_PENDING') == '1')
    release('MIGRATE', vms[0])
    waitfor(lambda: running(vms[0], spare) and cluster().findtext('PLAN/STATE') == '2')
    check('checked_group_hard_anti_affinity_preserved',
          running(vms[2], target) and ledger(spare)['ids'] == [vms[0]])

    fresh('stale-membership')
    gid = group()
    emit([(vms[0], spare, ds)])
    snapshot = before()
    ok('one.vm.vmgroupadd', vms[1], gid, 'unused')
    reply = apply()
    check('checked_group_membership_change_invalidates_source_identity', reply[0] is False)
    unchanged('stale_group_membership', snapshot)

    fresh('zero-budget')
    group()
    ok('one.cluster.update', cid,
       'ONE_DRS=[AUTOMATION="manual",POLICY="balance",ENABLED="no",MAX_GROUP_MIGRATIONS="0"]', 1)
    emit([(vms[0], spare, ds)])
    snapshot = before()
    reply = apply()
    if reply[0]:
        waitfor(lambda: cluster().findtext('PLAN/STATE') == '3')
    check('checked_group_zero_budget_refuses_dispatch',
          reply[0] is False or cluster().findtext('PLAN/STATE') == '3')
    unchanged('zero_group_budget', snapshot)

    fresh('serial-prefix')
    gid = group()
    emit([(vms[0], spare, ds), (vms[2], spare2, ds)])
    check('checked_group_two_action_plan_accepted', apply()[0] is True)
    first = waitfor(lambda: next(iter(events('vmm', 'MIGRATE')), None))
    first_vid = int(first['id'])
    other = vms[2] if first_vid == vms[0] else vms[0]
    destinations = {vms[0]: spare, vms[2]: spare2}
    check('checked_group_single_unresolved_transition',
          len(events('vmm', 'MIGRATE')) == 1
          and hist(vm(other)).findtext('DRIVER_REQUEST_PENDING') == '0')
    check('checked_group_pending_membership_mutation_refused',
          rpc('one.vm.vmgroupadd', vms[1], gid, 'unused')[0] is False)
    check('checked_group_pending_role_mutation_refused',
          rpc('one.vmgroup.roleadd', gid, 'ROLE=[NAME="blocked"]')[0] is False)
    release('MIGRATE', first_vid)
    waitfor(lambda: len(events('vmm', 'MIGRATE')) == 2)
    check('checked_group_second_dispatch_follows_first_terminal',
          running(first_vid, destinations[first_vid])
          and int(events('vmm', 'MIGRATE')[1]['id']) == other)
    release('MIGRATE', other)
    waitfor(lambda: cluster().findtext('PLAN/STATE') == '2')
    check('checked_group_serial_prefix_preserves_distinct_replicas',
          all(running(vid, hid) for vid, hid in destinations.items()))

    fresh('api-lcm-drift')
    gid = group()
    emit([(vms[0], spare, ds)])
    snapshot = before()
    body = ET.fromstring(ok('one.vmgroup.info', gid))
    role = next(role for role in body.findall('ROLES/ROLE') if role.findtext('NAME') == 'unused')
    role.find('NAME').text = 'changed-after-api'
    quote = ctx['sql_quote']
    # This private DB trigger observes the native API pending commit and injects
    # drift before LCM validation. It never runs against an installed daemon.
    ctx['execute_sql']('CREATE TRIGGER group_api_lcm_drift AFTER UPDATE ON vm_pool '
        'WHEN NEW.oid=' + str(vms[0]) + ' AND OLD.lcm_state=3 AND NEW.lcm_state=72 '
        'BEGIN UPDATE vmgroup_pool SET body=' + quote(ET.tostring(body, encoding='unicode')) +
        ' WHERE oid=' + str(gid) + '; END;')
    check('checked_group_api_accepts_before_injected_lcm_drift', apply()[0] is True)
    waitfor(lambda: running(vms[0], source) and cluster().findtext('PLAN/STATE') == '3')
    actual_group = ET.fromstring(ok('one.vmgroup.info', gid))
    check('checked_group_drift_reached_committed_api_boundary',
          any(role.findtext('NAME') == 'changed-after-api' for role in actual_group.findall('ROLES/ROLE'))
          and int(hist(vm(vms[0])).findtext('SEQ')) > int(snapshot[0]) + 1)
    check('checked_group_lcm_revalidates_group_identity',
          not events('vmm', 'MIGRATE')
          and {hid: ledger(hid) for hid in all_hosts} == snapshot[1])
    check('checked_group_lcm_cancellation_releases_pending_guard',
          hist(vm(vms[0])).findtext('CHECKED_CAPACITY_PENDING') == '0')
    ctx['RESULT']['private_api_lcm_fault_injection'] = True


def run_persistence(ctx, baseline):
    ok, rpc, check = (ctx[k] for k in ('ok', 'rpc', 'check'))
    stop, start = (ctx[k] for k in ('stop', 'start'))
    db = Path(ctx['DB'])
    ctx['reset_case']('group-role-write-failure', snapshot=baseline)
    gid = int(ok('one.vmgroup.allocate', 'NAME="group-write-failure" ROLE=[NAME="replica"]'))
    def group_xml():
        return ET.fromstring(ok('one.vmgroup.info', gid))
    before = ET.tostring(group_xml())
    with sqlite3.connect(db) as connection:
        connection.execute('CREATE TRIGGER group_role_write_failure BEFORE UPDATE ON vmgroup_pool WHEN NEW.oid=' + str(gid) + " BEGIN SELECT RAISE(ABORT,'private group role fixture'); END")
    try:
        check('group_failed_role_persistence_is_not_acknowledged', rpc('one.vmgroup.roleadd', gid, 'ROLE=[NAME="never-persisted"]')[0] is False)
        check('group_failed_role_persistence_has_no_visible_change', ET.tostring(group_xml()) == before)
    finally:
        with sqlite3.connect(db) as connection:
            connection.execute('DROP TRIGGER group_role_write_failure')
    stop()
    start('group-role-write-failure-restart')
    check('group_failed_role_persistence_survives_restart_unchanged', ET.tostring(group_xml()) == before)
