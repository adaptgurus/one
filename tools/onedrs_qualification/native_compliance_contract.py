"""Private-daemon placement observation contracts. No live hypervisor operations."""
import concurrent.futures
import hashlib
from pathlib import Path
import re
import secrets
import sqlite3
import subprocess
import threading
import xml.etree.ElementTree as ET
import xmlrpc.client


def run(ctx):
    rpc, ok, check = (ctx[k] for k in ('rpc', 'ok', 'check'))
    reset, stop, start = (ctx[k] for k in ('reset_case', 'stop', 'start'))
    vm, cluster, host = (ctx[k] for k in ('vm', 'cluster', 'host'))
    waitfor, controls, events = (ctx[k] for k in ('waitfor', 'controls', 'events'))
    dbread, dbwrite, put = (ctx[k] for k in ('dbread', 'dbwrite', 'put'))
    cid, source, target, ds = (ctx[k] for k in ('cid', 'source', 'target', 'ds'))
    vms = ctx['vms']; out = Path(ctx['OUT']); db = Path(ctx['DB'])
    ctx['RESULT']['scope'] = 'PRIVATE_NATIVE_READ_ONLY_VMGROUP_COMPLIANCE_AND_CHECKED_HEALING_CONTRACT'
    ctx['RESULT']['hypervisor_operations'] = False
    ctx['RESULT']['reserve_scope'] = 'DISABLED_TO_ISOLATE_PLACEMENT_OBSERVATION'
    sequence = 0

    def fresh(label):
        reset('compliance-' + label)
        cluster()  # Native initialization is separate from the read-only observer.

    def observe(label, cluster_id=None, schema=True):
        nonlocal sequence
        sequence += 1
        raw = ok('one.cluster.onedrscompliance', cid if cluster_id is None else cluster_id)
        root = ET.fromstring(raw)
        path = out / ('compliance-%03d-%s.xml' % (sequence, label))
        path.write_text(raw + '\n')
        if schema:
            result = subprocess.run(['xmllint', '--noout', '--schema', str(Path(ctx['D']) / 'onedrs_compliance.xsd'), str(path)], capture_output=True, text=True)
            if result.returncode: raise AssertionError(result.stderr)
        if root.findtext('CLUSTER_ID') != str(cid if cluster_id is None else cluster_id):
            raise AssertionError('native compliance cluster identity differs')
        if not re.fullmatch('[0-9a-f]{64}', root.findtext('SNAPSHOT_SHA256', '')):
            raise AssertionError('native compliance snapshot identity missing')
        return root

    def group(label, members, roles='ROLE=[NAME="replica"]'):
        gid = int(ok('one.vmgroup.allocate', 'NAME="compliance-' + label + '" ' + roles))
        for vid, role in members: ok('one.vm.vmgroupadd', vid, gid, role)
        return gid

    def historical_group_change(label, gid, key, value, role=True):
        # Simulate an older/restored native placement violating current rules.
        # Live native policy edits retain their occupied-role protection.
        stop()
        body = dbread('vmgroup_pool', gid)
        put(body, ('ROLES/ROLE/' if role else 'TEMPLATE/') + key, value)
        dbwrite('vmgroup_pool', gid, body)
        start('compliance-historical-' + label); cluster()
        ctx['RESULT']['historical_drift_fixture'] = 'STOPPED_DISPOSABLE_DB_ONLY'

    def codes(root):
        return {n.findtext('CODE') for n in root.findall('.//VIOLATION')}

    def group_sha(root):
        return root.findtext('GROUPS/GROUP/DEFINITION_SHA256')

    def custody():
        with sqlite3.connect(db) as con:
            rows = {}
            for table in ['vm_pool', 'host_pool', 'vmgroup_pool']:
                rows[table] = con.execute('SELECT oid,body FROM ' + table + ' ORDER BY oid').fetchall()
            rows['history'] = con.execute('SELECT vid,seq,body FROM history ORDER BY vid,seq').fetchall()
            rows['admission'] = con.execute("SELECT body FROM system_attributes WHERE name='ONE_DRS_MATERIAL_ADMISSION_V1'").fetchall()
            return rows

    def healing():
        fresh('native-healing')
        gid = group('native-healing', [(vms[0], 'replica'), (vms[1], 'replica')])
        stop()
        body = dbread('vmgroup_pool', gid); put(body, 'ROLES/ROLE/POLICY', 'ANTI_AFFINED'); dbwrite('vmgroup_pool', gid, body)
        import time, json, io, contextlib, runpy
        import yaml
        from pulp import PULP_CBC_CMD
        from lib.optimizer_parser import OptimizerParser
        # The historical drift fixture has settled for longer than the real
        # cooldown. Keep the guard enabled and age only this stopped private DB.
        aged = int(time.time()) - 1200
        for vid in vms:
            body = dbread('vm_pool', vid)
            put(body, 'STIME', aged)
            for history in body.findall('HISTORY_RECORDS/HISTORY'):
                put(history, 'STIME', aged); put(history, 'RSTIME', aged)
            dbwrite('vm_pool', vid, body)
            with sqlite3.connect(db) as con:
                for seq, text in con.execute('SELECT seq,body FROM history WHERE vid=?', (vid,)).fetchall():
                    history = ET.fromstring(text); put(history, 'STIME', aged); put(history, 'RSTIME', aged)
                    con.execute('UPDATE history SET body=?,stime=? WHERE vid=? AND seq=?', (ET.tostring(history, encoding='unicode'), aged, vid, seq))
        for hid in [source, target]:
            body = dbread('host_pool', hid)
            # Cluster policy edits recompute MAX from native TOTAL minus reserve.
            put(body, 'HOST_SHARE/TOTAL_CPU', body.findtext('HOST_SHARE/MAX_CPU'))
            put(body, 'HOST_SHARE/TOTAL_MEM', body.findtext('HOST_SHARE/MAX_MEM'))
            dbwrite('host_pool', hid, body)
            stamp = int(time.time()); monitor = ET.Element('MONITORING')
            ET.SubElement(monitor, 'ID').text = str(hid); ET.SubElement(monitor, 'TIMESTAMP').text = str(stamp)
            capacity = ET.SubElement(monitor, 'CAPACITY')
            for key, value in {'USED_CPU': 0, 'USED_MEMORY': 0, 'FREE_CPU': 800, 'FREE_MEMORY': 8388608}.items(): ET.SubElement(capacity, key).text = str(value)
            ET.SubElement(monitor, 'SYSTEM')
            with sqlite3.connect(db) as con:
                con.execute('DELETE FROM host_monitoring WHERE hid=?', (hid,))
                con.execute('INSERT INTO host_monitoring(hid,last_mon_time,body) VALUES(?,?,?)', (hid, stamp, ET.tostring(monitor, encoding='unicode')))
        start('compliance-native-healing-ready'); cluster()
        ok('one.cluster.update', cid, 'ONE_DRS=[AUTOMATION="manual",POLICY="balance",ENABLED="NO",MIGRATION_THRESHOLD="1",HOST_MIGRATION_THRESHOLD="1",DS_MIGRATION_THRESHOLD="0",MIGRATION_COOLDOWN_SECONDS="600",MAX_GROUP_MIGRATIONS="1",PREDICTIVE="0"]', 1)
        check('healing_starts_from_observed_native_violation', observe('healing-before').findtext('STATE') == 'VIOLATING')
        config = Path(ctx['D']) / 'compliance-native-solver.conf'
        config.write_text(yaml.safe_dump({'DEFAULT_SCHED': {'SOLVER': 'CBC', 'SOLVER_PATH': PULP_CBC_CMD().path}}))
        OptimizerParser.CONFIG_FILE_PATH = str(config)
        queue = Path(ctx['P']) / 'var/checked-api-fixture'
        existing = {p.name for p in queue.glob('*.input.xml')}
        base = cluster(); nonce = secrets.token_hex(32)
        ok('one.cluster.optimizechecked', cid, base.findtext('TEMPLATE_SHA256'), base.findtext('PLAN_SHA256', ''), nonce)
        captured = waitfor(lambda: next((p for p in queue.glob('*.input.xml') if p.name not in existing), None))
        raw = captured.read_bytes(); (out / 'healing-native-input.xml').write_bytes(raw)
        production = runpy.run_path(str(Path(ctx['D']) / 'native-one-drs-source/optimize'))
        output, diagnostic = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(diagnostic):
            rc = production['run'](raw)
        rendered = output.getvalue(); (out / 'healing-production-output.xml').write_text(rendered)
        (out / 'healing-production-diagnostic.log').write_text(diagnostic.getvalue())
        generated = ET.fromstring(rendered)
        if generated.find('REQUEST_ERROR') is not None:
            # Preserve the normal production ERROR output, then expose its exception
            # to this isolated contract rather than claiming an empty plan is healing.
            parser = OptimizerParser(stdin_data=raw, mode='optimize'); optimizer = parser.build_optimizer(); optimizer.map()
            raise AssertionError('production native healing optimizer failed: ' + optimizer.report())
        actions = generated.findall('ACTION')
        check('native_checked_generator_proposes_one_healing_action', rc == 0 and len(actions) == 1 and actions[0].findtext('OPERATION') == 'migrate' and generated.findtext('REQUEST_NONCE') == nonce)
        dest = queue / (secrets.token_hex(8) + '.json'); tmp = dest.with_suffix('.tmp')
        tmp.write_text(json.dumps({'cid': cid, 'xml': rendered})); tmp.replace(dest)
        waitfor(lambda: cluster().findtext('PLAN/GENERATION') not in [None, '', base.findtext('PLAN/GENERATION')])
        check('healing_recommendation_waits_for_checked_apply', not events('vmm', 'MIGRATE') and observe('healing-review').findtext('STATE') == 'VIOLATING')
        check('reviewed_native_healing_plan_is_accepted', ctx['apply']()[0] is True)
        waitfor(lambda: len(events('vmm', 'MIGRATE')) == 1)
        moved = int(actions[0].findtext('VM_ID')); destination = int(actions[0].findtext('HOST_ID'))
        ctx['release_driver']('MIGRATE', moved)
        waitfor(lambda: cluster().findtext('PLAN/STATE') == '2' and ctx['is_running_on'](moved, destination))
        check('native_checked_healing_restores_compliance', observe('healing-completed').findtext('STATE') == 'COMPLIANT')
        ctx['RESULT']['native_healing'] = {'input_sha256': hashlib.sha256(raw).hexdigest(), 'production_output_sha256': hashlib.sha256(rendered.encode()).hexdigest(), 'migration_actions': len(actions), 'generator': 'EXACT_PRODUCTION_OPTIMIZE_ENTRYPOINT', 'physical_driver': 'INERT_PRIVATE_FIXTURE'}

    if ctx['SUITE'] == 'compliance-healing':
        healing()
        return

    fresh('empty')
    empty = observe('empty')
    check('empty_group_scope_is_explicit', empty.findtext('STATE') == 'COMPLIANT' and empty.findtext('GROUP_COUNT') == '0' and empty.findtext('SCOPE') == 'NATIVE_VMGROUP_CURRENT_PLACEMENT')
    check('compliance_rejects_missing_cluster', rpc('one.cluster.onedrscompliance', 2147483647)[0] is False)
    check('compliance_rejects_negative_cluster', rpc('one.cluster.onedrscompliance', -1)[0] is False)
    check('compliance_rejects_extra_arguments', rpc('one.cluster.onedrscompliance', cid, 'extra')[0] is False)
    password = secrets.token_hex(24)
    ok('one.user.allocate', 'compliance-unprivileged', password, 'core', [])
    with xmlrpc.client.ServerProxy('http://127.0.0.1:2633/RPC2', allow_none=True) as api:
        reply = api.one.cluster.onedrscompliance('compliance-unprivileged:' + password, cid)
    check('compliance_requires_native_cluster_admin_authorization', reply[0] is False)

    fresh('compliant')
    gid = group('compliant', [(vms[0], 'replica'), (vms[2], 'replica')], 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
    before = custody(); a = observe('compliant'); after = custody()
    check('compliance_observation_has_no_native_writes', before == after)
    check('settled_native_group_is_compliant', a.findtext('STATE') == 'COMPLIANT' and a.findtext('EVALUATED_MEMBER_COUNT') == '2' and a.findtext('VIOLATION_COUNT') == '0')
    check('compliance_binds_policy_and_group', a.findtext('TEMPLATE_SHA256') == cluster().findtext('TEMPLATE_SHA256') and bool(re.fullmatch('[0-9a-f]{64}', group_sha(a) or '')))
    check('compliance_binds_member_history_and_owner', all(re.fullmatch('[0-9a-f]{64}', n.findtext('MATERIAL_SHA256', '')) and int(n.findtext('HISTORY_SEQUENCE')) >= 0 and n.findtext('OWNER_UID') == '0' and n.findtext('PLACEMENT_STATE') == 'SETTLED' for n in a.findall('.//MEMBER')))
    foreign = int(ok('one.cluster.allocate', 'compliance-foreign-empty'))
    other = observe('foreign-empty', foreign)
    check('compliance_does_not_return_other_cluster_members', other.findtext('GROUP_COUNT') == '0' and not other.findall('.//MEMBER'))

    for name, membership, policy, expected in [
        ('role-anti', [(vms[0], 'replica'), (vms[1], 'replica')], 'POLICY="ANTI_AFFINED"', 'ROLE_ANTI_AFFINITY'),
        ('role-affinity', [(vms[0], 'replica'), (vms[2], 'replica')], 'POLICY="AFFINED"', 'ROLE_AFFINITY'),
        ('host-affinity', [(vms[0], 'replica'), (vms[1], 'replica')], 'HOST_AFFINED="' + str(target) + '"', 'HOST_AFFINITY'),
    ]:
        fresh(name)
        gid = group(name, membership)
        prior = observe(name + '-before')
        reply = rpc('one.vmgroup.roleupdate', gid, 0, 'ROLE=[NAME="replica",' + policy + ']')
        check(name + '_occupied_role_policy_guard_remains_enforced', reply[0] is False)
        key, value = policy.split('=', 1)
        historical_group_change(name, gid, key, value.strip('"'))
        state = observe(name)
        check(name + '_typed_native_violation', state.findtext('STATE') == 'VIOLATING' and codes(state) == {expected} and state.findtext('VIOLATION_COUNT') == '2')
        check(name + '_definition_and_snapshot_change', group_sha(prior) != group_sha(state) and prior.findtext('SNAPSHOT_SHA256') != state.findtext('SNAPSHOT_SHA256'))
        check(name + '_observation_never_dispatches_healing', not events('vmm', 'MIGRATE') and state.findtext('HEALING') == 'NATIVE_CHECKED_GENERATE_REVIEW_APPLY')

    for name, second, rule, expected in [
        ('group-anti', vms[1], 'ANTI_AFFINED', 'GROUP_ANTI_AFFINITY'),
        ('group-affinity', vms[2], 'AFFINED', 'GROUP_AFFINITY'),
    ]:
        fresh(name)
        gid = group(name, [(vms[0], 'web'), (second, 'app')], 'ROLE=[NAME="web"] ROLE=[NAME="app"]')
        historical_group_change(name, gid, rule, 'web,app', role=False)
        state = observe(name)
        check(name + '_typed_native_violation', state.findtext('STATE') == 'VIOLATING' and codes(state) == {expected})

    fresh('domains')
    gid = group('domains', [(vms[0], 'replica'), (vms[2], 'replica')], 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
    for hid in [source, target]: ok('one.host.update', hid, 'LAYERSENTRY_FAILURE_DOMAIN="rack-a"', 1)
    ok('one.cluster.update', cid, 'ONE_DRS=[AUTOMATION="manual",POLICY="balance",ENABLED="NO",FAILURE_DOMAIN_SPREAD="YES",REQUIRE_FAILURE_DOMAIN_LABELS="YES"]', 1)
    state = observe('domain-collision')
    check('failure_domain_spread_is_observed_from_native_labels', state.findtext('STATE') == 'VIOLATING' and codes(state) == {'FAILURE_DOMAIN_ANTI_AFFINITY'})
    ok('one.host.update', target, 'LAYERSENTRY_FAILURE_DOMAIN="rack-b"', 1)
    check('distinct_native_domains_are_compliant', observe('domain-distinct').findtext('STATE') == 'COMPLIANT')
    ok('one.host.update', target, 'LAYERSENTRY_FAILURE_DOMAIN=""', 1)
    state = observe('domain-missing')
    check('required_missing_domain_is_unknown', state.findtext('STATE') == 'UNKNOWN' and 'FAILURE_DOMAIN_LABEL_MISSING' in [n.text for n in state.findall('.//UNKNOWN_REASON')])

    for label, invalid in [('newline', 'rack\nb'), ('tab', 'rack\tb')]:
        ok('one.host.update', target, 'LAYERSENTRY_FAILURE_DOMAIN="' + invalid + '"', 1)
        state = observe('domain-invalid-' + label)
        check('control_' + label + '_domain_is_unknown', state.findtext('STATE') == 'UNKNOWN' and 'FAILURE_DOMAIN_LABEL_INVALID' in [n.text for n in state.findall('.//UNKNOWN_REASON')])
        check('control_' + label + '_domain_is_not_published', all(n.findtext('FAILURE_DOMAIN') in [None, '', 'rack-a'] for n in state.findall('.//MEMBER')))

    fresh('unresolved')
    gid = group('unresolved', [(vms[0], 'replica'), (vms[1], 'replica')])
    controls(MIGRATE='HOLD')
    ok('one.vm.migrate', vms[0], target, True, True, ds, 0)
    waitfor(lambda: len(events('vmm', 'MIGRATE')) == 1)
    before = custody(); state = observe('pending-driver'); after = custody()
    member = next(n for n in state.findall('.//MEMBER') if n.findtext('VM_ID') == str(vms[0]))
    check('pending_native_transition_is_unknown', state.findtext('STATE') == 'UNKNOWN' and member.findtext('DRIVER_PENDING') == '1' and member.findtext('ACTUAL_HOST_ID') == '-1')
    check('pending_observation_cannot_mutate_driver_history_or_admission', before == after and len(events('vmm', 'MIGRATE')) == 1)
    ctx['release_driver']('MIGRATE', vms[0])
    waitfor(lambda: ctx['is_running_on'](vms[0], target))
    check('native_completion_restores_settled_observation', observe('settled-after-driver').findtext('STATE') == 'COMPLIANT')

    fresh('reverse-membership')
    gid = group('reverse-membership', [(vms[0], 'replica')])
    stop()
    body = dbread('vmgroup_pool', gid); put(body, 'ROLES/ROLE/VMS', '')
    dbwrite('vmgroup_pool', gid, body)
    start('compliance-reverse-membership-restart'); cluster()
    state = observe('reverse-membership-invalid')
    check('reverse_membership_mismatch_is_unknown', state.findtext('STATE') == 'UNKNOWN' and state.findtext('GROUPS/GROUP/UNKNOWN_REASON') == 'NATIVE_GROUP_CONTEXT_INVALID')

    fresh('missing-owner')
    gid = group('missing-owner', [(vms[0], 'replica')])
    stop()
    body = dbread('vm_pool', vms[0]); put(body, 'UID', 2147483000)
    dbwrite('vm_pool', vms[0], body, uid=2147483000)
    start('compliance-missing-owner-restart'); cluster()
    state = observe('missing-owner')
    check('missing_native_owner_is_unknown', state.findtext('STATE') == 'UNKNOWN' and 'VM_OWNER_UNAVAILABLE' in [n.text for n in state.findall('.//UNKNOWN_REASON')])

    fresh('bounded-group')
    gid = group('bounded-group', [(vms[0], 'replica')])
    historical_group_change('bounded-group', gid, 'VMS', ','.join(str(x) for x in range(513)))
    state = observe('bounded-group')
    check('oversized_native_group_is_bounded_unknown', state.findtext('STATE') == 'UNKNOWN' and state.findtext('GROUPS/GROUP/UNKNOWN_REASON') == 'SNAPSHOT_LIMIT_EXCEEDED' and not state.findall('.//MEMBER'))

    fresh('role-control')
    gid = group('role-control', [(vms[0], 'replica')])
    historical_group_change('role-control', gid, 'NAME', 'replica\ninvalid')
    state = observe('role-control')
    check('control_role_identity_is_unknown', state.findtext('STATE') == 'UNKNOWN' and state.findtext('GROUPS/GROUP/UNKNOWN_REASON') == 'NATIVE_ROLE_IDENTITY_INVALID' and not state.findall('.//ROLE'))

    fresh('foreign-member')
    gid = group('foreign-member', [(vms[0], 'replica')])
    foreign = int(ok('one.cluster.allocate', 'compliance-foreign'))
    ok('one.cluster.update', foreign, 'ONE_DRS=[AUTOMATION="manual",POLICY="balance",ENABLED="NO"]', 1)
    ok('one.cluster.adddatastore', foreign, ds)
    remote_host = int(ok('one.host.allocate', 'compliance-foreign-host', 'capacity', 'capacity', foreign))
    remote_vm = int(ok('one.vm.allocate', 'NAME="compliance-foreign-vm" CPU="1" MEMORY="128" VCPU="1" OS=[ARCH="x86_64"]', True))
    stop()
    h = dbread('host_pool', remote_host)
    put(h, 'STATE', 2); put(h, 'PREV_STATE', 2)
    for key, value in {'MAX_CPU': 800, 'MAX_MEM': 8388608, 'CPU_USAGE': 0, 'MEM_USAGE': 0, 'RUNNING_VMS': 0}.items(): put(h, 'HOST_SHARE/' + key, value)
    for key, value in {'ARCH': 'x86_64', 'HYPERVISOR': 'kvm', 'PIN_POLICY': 'NONE'}.items(): put(h, 'TEMPLATE/' + key, value)
    dbwrite('host_pool', remote_host, h, state=2)
    start('compliance-foreign-host-ready'); cluster()
    ok('one.vm.deploy', remote_vm, remote_host, True, ds, '')
    waitfor(lambda: ctx['is_running_on'](remote_vm, remote_host))
    ok('one.vm.vmgroupadd', remote_vm, gid, 'replica')
    state = observe('foreign-dependency')
    check('cross_cluster_group_dependency_is_unknown', state.findtext('STATE') == 'UNKNOWN' and state.findtext('GROUPS/GROUP/UNKNOWN_REASON') == 'GROUP_DEPENDENCY_OUTSIDE_CLUSTER_OR_UNAVAILABLE')
    check('cross_cluster_member_details_are_not_exposed', str(remote_vm) not in [n.findtext('VM_ID') for n in state.findall('.//MEMBER')] and str(remote_host) not in [n.findtext('ACTUAL_HOST_ID') for n in state.findall('.//MEMBER')])

    healing()

    fresh('concurrent-policy')
    gid = group('concurrent-policy', [(vms[0], 'replica'), (vms[2], 'replica')], 'ROLE=[NAME="replica",POLICY="ANTI_AFFINED"]')
    for hid in [source, target]: ok('one.host.update', hid, 'LAYERSENTRY_FAILURE_DOMAIN="rack-a"', 1)
    def set_spread(enabled):
        ok('one.cluster.update', cid, 'ONE_DRS=[AUTOMATION="manual",POLICY="balance",ENABLED="NO",REQUIRE_FAILURE_DOMAIN_LABELS="YES",FAILURE_DOMAIN_SPREAD="' + ('YES' if enabled else 'NO') + '"]', 1)
    set_spread(False); legal = observe('race-legal'); legal_sha = legal.findtext('TEMPLATE_SHA256')
    set_spread(True); illegal = observe('race-illegal'); illegal_sha = illegal.findtext('TEMPLATE_SHA256')
    check('race_fixture_has_distinct_native_definitions', legal_sha != illegal_sha and legal.findtext('STATE') == 'COMPLIANT' and illegal.findtext('STATE') == 'VIOLATING')
    gate = threading.Event()
    def mutate():
        gate.wait()
        for i in range(160): set_spread(bool(i % 2))
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
        future = pool.submit(mutate); gate.set(); views = []
        for i in range(160):
            view = observe('concurrent-%03d' % i, schema=False)
            state = view.findtext('STATE')
            if state == 'COMPLIANT': assert view.findtext('TEMPLATE_SHA256') == legal_sha
            elif state == 'VIOLATING': assert view.findtext('TEMPLATE_SHA256') == illegal_sha
            elif state == 'UNKNOWN': assert view.findtext('UNKNOWN_REASON') == 'NATIVE_SNAPSHOT_CHANGED' and not view.findall('.//GROUP')
            else: raise AssertionError('invalid concurrent observation state')
            views.append(state)
        future.result()
    check('concurrent_native_mutation_never_reports_mixed_definition', True, observations=len(views), unknown=views.count('UNKNOWN'))
    check('concurrent_native_mutation_is_explicitly_unknown', 'UNKNOWN' in views)
    check('compliance_never_dispatches_concurrent_healing', not events('vmm', 'MIGRATE'))

    fresh('unavailable-metadata')
    stop()
    with sqlite3.connect(db) as con:
        row = con.execute("SELECT body FROM system_attributes WHERE name='ONE_DRS_MATERIAL_ADMISSION_V1'").fetchone()
        body = ET.fromstring(row[0]); put(body, 'PHASE', 'UNKNOWN')
        con.execute("UPDATE system_attributes SET body=? WHERE name='ONE_DRS_MATERIAL_ADMISSION_V1'", (ET.tostring(body, encoding='unicode'),))
    start('compliance-unavailable-restart'); cluster()
    before = custody(); state = observe('unavailable-metadata'); after = custody()
    check('unavailable_native_metadata_is_unknown', state.findtext('STATE') == 'UNKNOWN' and state.findtext('UNKNOWN_REASON') == 'NATIVE_SNAPSHOT_UNAVAILABLE')
    check('observation_never_repairs_or_initializes_unavailable_admission', before == after)
    ctx['RESULT']['native_schema_validated'] = True
    ctx['RESULT']['observations'] = sequence
