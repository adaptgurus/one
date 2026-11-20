"""Real native reserve proof and epoch contracts in the private inert-MAD lab.

The native scheduler supplies the complete input. The shipped optimizer parser
and outcome validator produce proofs; no test invents a reserve authority.
These checks do not assert hypervisor or physical failure-domain qualification.
"""
from dataclasses import replace
from pathlib import Path
import hashlib
import json
import secrets
import sqlite3
import time
import xml.etree.ElementTree as ET


def run(ctx):
    globals().update({k: v for k, v in ctx.items() if not k.startswith("__")})
    RESULT["scope"] = "PRIVATE_NATIVE_PROTECTED_RESERVE_WITH_REAL_OUTCOME_VALIDATION_INERT_MADS"
    RESULT["hypervisor_operations"] = False
    from lib.optimizer_parser import OptimizerParser
    from lib.models.plan import Plan
    from pulp import PULP_CBC_CMD
    from xsdata.formats.dataclass.serializers import XmlSerializer
    import yaml

    config = D / "native-reserve-solver.conf"
    config.write_text(yaml.safe_dump({"DEFAULT_SCHED": {
        "SOLVER": "CBC", "SOLVER_PATH": PULP_CBC_CMD().path}}))
    OptimizerParser.CONFIG_FILE_PATH = str(config)

    reset_case("reserve-fixture", start_now=False)
    for hid in [source, target]:
        body = dbread("host_pool", hid)
        for tag, value in {"MAX_CPU": 400, "TOTAL_CPU": 400,
                           "MAX_MEM": 8388608, "TOTAL_MEM": 8388608}.items():
            put(body, "HOST_SHARE/" + tag, value)
        dbwrite("host_pool", hid, body)
        stamp = int(time.time())
        monitor = ET.Element("MONITORING")
        ET.SubElement(monitor, "ID").text = str(hid)
        ET.SubElement(monitor, "TIMESTAMP").text = str(stamp)
        cap = ET.SubElement(monitor, "CAPACITY")
        for key, value in {"USED_CPU": 0, "USED_MEMORY": 0,
                           "FREE_CPU": 400, "FREE_MEMORY": 8388608}.items():
            ET.SubElement(cap, key).text = str(value)
        ET.SubElement(monitor, "SYSTEM")
        with sqlite3.connect(DB) as connection:
            connection.execute("DELETE FROM host_monitoring WHERE hid=?", (hid,))
            connection.execute("INSERT INTO host_monitoring(hid,last_mon_time,body) VALUES(?,?,?)",
                               (hid, stamp, ET.tostring(monitor, encoding="unicode")))
    start("reserve-fixture")
    protected_policy = ('ONE_DRS=[AUTOMATION="manual",POLICY="balance",ENABLED="yes",'
        'HOST_FAILURE_TOLERANCE="1",FAILURE_DOMAIN_TOLERANCE="0",MIN_HEALTHY_HOSTS="2",'
        'CPU_RESERVE_PERCENT="0",MEMORY_RESERVE_PERCENT="0",FAILURE_DOMAIN_SPREAD="no",'
        'REQUIRE_FAILURE_DOMAIN_LABELS="no",COMBINED_FAILURE_MODES="no",'
        'MAX_GROUP_MIGRATIONS="1",MAX_FAILURE_SCENARIOS="256"]')
    ok("one.cluster.update", cid, protected_policy, 1)
    check("protected_policy_retains_N_plus_1",
          cluster().findtext("TEMPLATE/ONE_DRS/HOST_FAILURE_TOLERANCE") == "1")
    stop()
    baseline = D / "reserve-baseline.db"
    snapshot_db(baseline)

    def fresh(label):
        reset_case("reserve-" + label, snapshot=baseline)
        controls(MIGRATE="HOLD")

    def prove(actions):
        captured = capture_input()
        raw = Path(captured["input_path"]).read_bytes()
        parser = OptimizerParser(stdin_data=raw, mode="optimize")
        optimizer = parser.build_optimizer()
        current = dict(optimizer._curr_placement)
        proposed = dict(current)
        plan = Plan(id=cid, template_sha256=captured["template_sha256"])
        for vid, hid, dsid in actions:
            plan.action.append(Plan.Action(vm_id=vid, operation="migrate",
                host_id=hid, ds_id=dsid, eligibility_sha256=captured["candidates"][(vid, hid)]))
            proposed[vid] = replace(current[vid], host_id=hid, dstore_id=dsid)
        plan.admission_proof = parser.reserve_proof(plan, current, proposed)
        check("real_native_outcome_proof_" + str(len(RESULT["checks"])),
              plan.admission_proof is not None and plan.admission_proof.protection == "PROTECTED"
              and plan.admission_proof.steps == len(actions))
        RESULT.setdefault("native_proofs", []).append({
            "input_sha256": hashlib.sha256(raw).hexdigest(),
            "native_input_binding": plan.admission_proof.input.input_sha256,
            "outcome_sha256": plan.admission_proof.outcome_sha256,
            "steps": len(actions)})
        return plan

    def emit_proof(plan):
        before = cluster().findtext("PLAN/GENERATION")
        dest = P / "var/checked-api-fixture" / (secrets.token_hex(8) + ".json")
        tmp = dest.with_suffix(".tmp")
        tmp.write_text(json.dumps({"cid": cid, "xml": XmlSerializer().render(plan)}))
        tmp.replace(dest)
        return waitfor(lambda: cluster() if cluster().findtext("PLAN/GENERATION")
                       not in [None, "", before] else None)

    def no_side_effects(label, before):
        check(label + "_no_driver", not pending_calls())
        check(label + "_no_history_or_capacity_change", before == (
            hist(vm(vms[0])).findtext("SEQ"), ledger(source), ledger(target)))

    fresh("valid")
    plan = prove([(vms[0], target, ds)])
    emit_proof(plan)
    check("protected_checked_plan_accepted", apply()[0] is True)
    waitfor(lambda: len(pending_calls()) == 1)
    check("protected_dispatch_keeps_exact_generation",
          hist(vm(vms[0])).findtext("CHECKED_PLAN_GENERATION") ==
          cluster().findtext("PLAN/GENERATION"))
    release_driver("MIGRATE", vms[0])
    waitfor(lambda: is_running_on(vms[0], target) and cluster().findtext("PLAN/STATE") == "2")
    check("protected_completion_and_capacity",
          ledger(source)["cpu"] == 100 and ledger(target)["cpu"] == 200)

    fresh("missing-proof")
    emit([(vms[0], target, ds)])
    before = (hist(vm(vms[0])).findtext("SEQ"), ledger(source), ledger(target))
    reply = apply()
    check("protected_missing_proof_refused",
          reply[0] is False and "proof" in str(reply[1]).lower())
    no_side_effects("missing_proof", before)

    fresh("resize")
    before = (hist(vm(vms[0])).findtext("SEQ"), ledger(source), ledger(target))
    reply = rpc("one.vm.resize", vms[1], 'CPU="3" MEMORY="128" VCPU="3"', True)
    check("protected_capacity_increase_requires_outcome_proof",
          reply[0] is False and "proof" in str(reply[1]).lower())
    no_side_effects("unproved_resize", before)
    check("resize_did_not_consume_N_plus_1", vm(vms[1]).findtext("TEMPLATE/CPU") == "1")

    fresh("stale-epoch")
    plan = prove([(vms[0], target, ds)])
    emitted = emit_proof(plan)
    approved = emitted.findtext("PLAN_SHA256")
    before = (hist(vm(vms[0])).findtext("SEQ"), ledger(source), ledger(target))
    ok("one.host.update", target, 'LAYERSENTRY_FAILURE_DOMAIN="changed-after-proof"', 1)
    current = cluster()
    reply = rpc("one.cluster.planexecutechecked", cid, approved, current.findtext("TEMPLATE_SHA256"))
    check("material_drift_invalidates_protected_plan", reply[0] is False)
    no_side_effects("stale_epoch", before)

    fresh("serial-prefix")
    plan = prove([(vms[0], target, ds), (vms[1], target, ds)])
    emit_proof(plan)
    check("protected_two_step_plan_accepted", apply()[0] is True)
    first = waitfor(lambda: next(iter(pending_calls()), None))
    first_vid = int(first["id"])
    check("protected_first_prefix_is_serial",
          first_vid == vms[0] and len(pending_calls()) == 1
          and hist(vm(vms[1])).findtext("DRIVER_REQUEST_PENDING") == "0")
    release_driver("MIGRATE", first_vid)
    waitfor(lambda: len(pending_calls()) == 2)
    check("protected_next_prefix_after_terminal", int(pending_calls()[1]["id"]) == vms[1]
          and is_running_on(vms[0], target))
    release_driver("MIGRATE", vms[1])
    waitfor(lambda: cluster().findtext("PLAN/STATE") == "2")
    check("protected_all_prefixes_complete_exact_outcome",
          all(is_running_on(vid, target) for vid in vms[:2])
          and ledger(source)["cpu"] == 0 and ledger(target)["cpu"] == 300)
