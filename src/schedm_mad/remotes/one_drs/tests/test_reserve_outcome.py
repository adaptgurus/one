"""Native outcome/prefix proof fixtures. These are source tests, not live HA acceptance."""
from copy import deepcopy
from dataclasses import asdict, replace
from hashlib import sha256
from time import monotonic
import unittest
from unittest.mock import patch

from lib.mapper.model import Allocation, Capacity, DStoreRequirement, HostCapacity, VMGroup, VMRequirements, VMState
from lib.models.plan import Plan
from lib.resilience import ResiliencePolicy, validate_resilience
from lib.reserve_outcome import outcome_sha256, validate_outcome


def host(i, memory=100, cpu=10, healthy=True, domain=None):
    return HostCapacity(i, Capacity(memory, 0), Capacity(cpu, 0),
                        failure_domain=str(i) if domain is None else domain,
                        failure_domain_labeled=True, healthy=healthy,
                        committed_memory=0, committed_cpu=0)


def vm(i, memory=20, cpu=2, state=VMState.RUNNING, host_ids=None):
    return VMRequirements(i, state, memory, cpu, host_ids=host_ids,
                          storage={0: DStoreRequirement(0, i, 1, {}, [0])})


def allocation(i, h, nics=None):
    return Allocation(i, h, 0, "shared", {} if nics is None else nics)


def action(i, h, operation="migrate", nics=()):
    return Plan.Action(i, operation, h, 0, "a"*64 if operation == "migrate" else None,
                       [Plan.Action.Nic(n, v) for n, v in nics])


def basic():
    hosts = [host(i) for i in range(4)]
    reqs = [vm(1), vm(2)]
    current = {1: allocation(1, 0), 2: allocation(2, 2)}
    proposed = {1: allocation(1, 1), 2: current[2]}
    return Plan(id=0, action=[action(1, 1)]), current, proposed, hosts, reqs, ResiliencePolicy(enabled=True, host_failure_tolerance=1)


def degraded():
    hosts = [host(i, memory=10, healthy=i<3) for i in range(5)]
    reqs = [vm(1, 8, state=VMState.RESCHED), vm(2, 8, state=VMState.RESCHED), vm(3, 8)]
    current = {1: allocation(1, 3), 2: allocation(2, 4), 3: allocation(3, 0)}
    proposed = {1: allocation(1, 1), 2: allocation(2, 2), 3: current[3]}
    policy = ResiliencePolicy(enabled=True, host_failure_tolerance=2, cpu_reserve_percent=10, memory_reserve_percent=10)
    return [Plan(id=-1, action=[action(1, 1), action(2, 2)]), current, proposed, hosts, reqs, policy]


class NativeOutcomeTests(unittest.TestCase):
    def test_protected_complete_action_and_input_immutability(self):
        args = basic()
        saved = deepcopy(args)
        protection, digest = validate_outcome(*args)
        self.assertEqual(protection, "PROTECTED")
        self.assertEqual(digest, outcome_sha256(args[0]))
        self.assertEqual(asdict(args[5]), asdict(saved[5]))
        self.assertEqual(args[1:4], saved[1:4])

    def test_plan_proof_xsdata_roundtrip_preserves_exact_outcome(self):
        from xsdata.formats.dataclass.parsers import XmlParser
        from lib.models.admission import AdmissionInput, AdmissionProof
        from lib.optimizer_serializer import OptimizerSerializer
        args=basic();protection,digest=validate_outcome(*args)
        binding=AdmissionInput("1"*64,"2"*64,"3"*64,"4"*64,"OPTIMIZE",0)
        args[0].admission_proof=AdmissionProof(binding,protection,digest,len(args[0].action))
        xml=OptimizerSerializer(0).render(args[0])
        parsed=XmlParser().from_string(xml,Plan)
        self.assertEqual(parsed.admission_proof,args[0].admission_proof)
        self.assertEqual(outcome_sha256(parsed),digest)
        self.assertIn("<PROTECTION>PROTECTED</PROTECTION>",xml)
        self.assertIn("<STEPS>1</STEPS>",xml)

    def test_reserve_cannot_depend_on_relocating_healthy_survivors(self):
        hosts=[host(i,memory=10) for i in range(3)]
        current={1:allocation(1,0),2:allocation(2,1),3:allocation(3,2)}
        policy=ResiliencePolicy(enabled=True,host_failure_tolerance=1)
        blocked=[vm(1,6),vm(2,5),vm(3,5)]
        # Unbound old feasibility can repack the two healthy5s together. The
        # actual recovery path cannot move these healthy background residents.
        validate_resilience(hosts,blocked,policy)
        with self.assertRaises(ValueError):
            validate_outcome(Plan(id=0),current,current,hosts,blocked,policy)
        allowed=[vm(1,6),vm(2,4),vm(3,4)]
        self.assertEqual(validate_outcome(Plan(id=0),current,current,hosts,allowed,policy)[0],"PROTECTED")

    def test_protected_outcome_requires_resolved_datastore_custody(self):
        for position in [1, 2]:
            args=list(basic());args[position][1]=replace(args[position][1],dstore_id=-1)
            with self.subTest(position=position),self.assertRaisesRegex(ValueError,"datastore custody"):
                validate_outcome(*args)

    def test_native_length_framing_golden_and_nic_order(self):
        p = Plan(id=0, action=[action(7, 2, nics=[(4,19),(1,11)])])
        p.action[0].ds_id = 1
        literal = (b"25:one-drs-native-outcome-v1;1:0;1:1;1:7;7:migrate;1:2;1:1;64:"
                   + b"a"*64 + b";1:2;1:4;2:19;1:1;2:11;")
        self.assertEqual(outcome_sha256(p), sha256(literal).hexdigest())
        old = outcome_sha256(p)
        p.action[0].nic.reverse()
        self.assertNotEqual(outcome_sha256(p), old)

    def test_native_hash_binds_every_emitted_field(self):
        base = Plan(id=0, action=[action(1, 2, nics=[(0,10)])])
        expected = outcome_sha256(base)
        edits = [("vm_id",2),("host_id",3),("ds_id",1),
                 ("operation","deploy"),("eligibility_sha256","b"*64)]
        for field, value in edits:
            with self.subTest(field=field):
                p=deepcopy(base);setattr(p.action[0],field,value)
                self.assertNotEqual(outcome_sha256(p),expected)
        p=deepcopy(base);p.id=1;self.assertNotEqual(outcome_sha256(p),expected)
        p=deepcopy(base);p.action[0].nic[0].network_id=11
        self.assertNotEqual(outcome_sha256(p),expected)

    def test_favorable_initial_resilience_does_not_admit_overfull_outcome(self):
        hosts=[host(i,memory=10) for i in range(3)]
        reqs=[vm(1,6),vm(2,6)]
        policy=ResiliencePolicy(enabled=True,host_failure_tolerance=1)
        validate_resilience(hosts,reqs,policy)
        cur={1:allocation(1,0),2:allocation(2,1)}
        new={1:allocation(1,1),2:cur[2]}
        with self.assertRaises(ValueError):
            validate_outcome(Plan(id=0,action=[action(1,1)]),cur,new,hosts,reqs,policy)

    def test_valid_final_swap_is_refused_at_unsafe_first_prefix(self):
        hosts=[host(i,memory=10) for i in range(3)]
        reqs=[vm(1,6),vm(2,6)]
        cur={1:allocation(1,0),2:allocation(2,1)}
        new={1:allocation(1,1),2:allocation(2,0)}
        policy=ResiliencePolicy(enabled=True,host_failure_tolerance=1)
        with self.assertRaisesRegex(ValueError,"prefix 1"):
            validate_outcome(Plan(id=0,action=[action(1,1),action(2,0)]),cur,new,hosts,reqs,policy)

    def test_safe_serialized_prefixes_pass(self):
        hosts=[host(i,memory=10) for i in range(3)]
        reqs=[vm(1,6),vm(2,6)]
        cur={1:allocation(1,0),2:allocation(2,1)}
        new={1:allocation(1,2),2:allocation(2,0)}
        p=Plan(id=0,action=[action(1,2),action(2,0)])
        self.assertEqual(validate_outcome(p,cur,new,hosts,reqs,ResiliencePolicy(enabled=True,host_failure_tolerance=1))[0],"PROTECTED")

    def test_changed_action_target_refused(self):
        args=list(basic());args[0].action[0].host_id=3
        with self.assertRaisesRegex(ValueError,"differs from optimizer"):
            validate_outcome(*args)

    def test_missing_action_and_invented_action_refused(self):
        args=list(basic());args[0].action=[]
        with self.assertRaisesRegex(ValueError,"omit or invent"):
            validate_outcome(*args)
        args=list(basic());args[2][1]=args[1][1];args[0].action[0].host_id=0
        with self.assertRaises(ValueError):validate_outcome(*args)

    def test_repeated_vm_and_storage_multistage_refused(self):
        args=list(basic());args[0].action.append(deepcopy(args[0].action[0]))
        with self.assertRaisesRegex(ValueError,"repeated VM"):
            validate_outcome(*args)
        args=list(basic());args[2][1]=replace(args[2][1],dstore_id=1);args[0].action[0].ds_id=1
        with self.assertRaisesRegex(ValueError,"same-datastore"):
            validate_outcome(*args)

    def test_background_resident_cannot_move(self):
        with self.assertRaisesRegex(ValueError,"fixed native resident was moved"):
            validate_outcome(*basic(),background_ids={1})

    def test_enrolled_current_state_resident_cannot_move(self):
        with self.assertRaisesRegex(ValueError, "fixed native resident was moved"):
            validate_outcome(*basic(), live_pinned_ids={1})

    def test_current_resident_custody_is_required(self):
        args=list(basic());del args[1][2]
        with self.assertRaisesRegex(ValueError,"lacks exact current"):
            validate_outcome(*args)

    def test_duplicate_and_foreign_native_identity_refused(self):
        args=list(basic());args[4].append(args[4][0])
        with self.assertRaisesRegex(ValueError,"duplicate VM"):validate_outcome(*args)
        args=list(basic());args[3].append(args[3][0])
        with self.assertRaisesRegex(ValueError,"duplicate host"):validate_outcome(*args)
        args=list(basic());args[2][99]=allocation(99,0)
        with self.assertRaisesRegex(ValueError,"exact native requirement"):validate_outcome(*args)

    def test_pending_deploy_is_not_double_counted_in_later_prefix(self):
        reqs=[vm(1,memory=15,state=VMState.PENDING)]
        policy=ResiliencePolicy(enabled=True,host_failure_tolerance=1)
        p=Plan(id=-1,action=[action(1,0,"deploy")])
        self.assertEqual(validate_outcome(p,{}, {1:allocation(1,0)},[host(0,20),host(1,20)],reqs,policy)[0],"PROTECTED")

    def test_unprotected_unallocated_pending_stays_queued(self):
        current={1:allocation(1,0)}
        reqs=[vm(1),vm(2,state=VMState.PENDING)]
        proposed={1:current[1],2:None}
        self.assertEqual(validate_outcome(Plan(id=-1),current,proposed,[host(0)],reqs,ResiliencePolicy())[0],"UNPROTECTED")
        with self.assertRaisesRegex(ValueError,"incomplete protected"):
            validate_outcome(Plan(id=-1),current,proposed,[host(0)],reqs,ResiliencePolicy(enabled=True))

    def test_unprotected_still_requires_actual_capacity_fit(self):
        hosts=[host(0,memory=10),host(1,memory=10)]
        cur={1:allocation(1,0),2:allocation(2,1)}
        new={1:allocation(1,1),2:cur[2]}
        with self.assertRaises(ValueError):
            validate_outcome(Plan(id=0,action=[action(1,1)]),cur,new,hosts,[vm(1,6),vm(2,6)],ResiliencePolicy())

    def test_each_host_commitment_must_reconcile(self):
        args=list(basic());args[3][1]=replace(args[3][1],committed_memory=20)
        # Existing aggregate admission could hide this reservation on a host
        # where the complete current VM inventory says no workload resides.
        validate_resilience(args[3],args[4],args[5])
        with self.assertRaisesRegex(ValueError,"unmodeled current commitment"):
            validate_outcome(*args)

    def test_nic_choices_exact_but_no_invented_nic_only_action(self):
        args=list(basic());args[2][1]=replace(args[2][1],nics={0:10})
        args[0].action[0].nic=[Plan.Action.Nic(0,11)]
        with self.assertRaisesRegex(ValueError,"differs from optimizer"):
            validate_outcome(*args)
        args=list(basic());args[2][2]=replace(args[2][2],nics={0:10})
        self.assertEqual(validate_outcome(*args)[0],"PROTECTED")
        args=list(basic());args[0].action[0].nic=[Plan.Action.Nic(0,10),Plan.Action.Nic(0,10)]
        with self.assertRaisesRegex(ValueError,"duplicate action NIC"):
            validate_outcome(*args)

    def test_static_native_host_and_datastore_constraints(self):
        args=list(basic());args[4][0]=replace(args[4][0],host_ids={0,2,3})
        with self.assertRaises(ValueError):validate_outcome(*args)
        args=list(basic());args[4][0]=replace(args[4][0],storage={0:DStoreRequirement(0,1,1,{},[9])})
        with self.assertRaisesRegex(ValueError,"target datastore"):validate_outcome(*args)

    def test_anti_affinity_checks_actual_order_not_only_final_placement(self):
        hosts=[host(i) for i in range(3)];reqs=[vm(1),vm(2)]
        cur={1:allocation(1,0),2:allocation(2,1)}
        new={1:allocation(1,1),2:allocation(2,2)}
        group=[VMGroup(0,False,{1,2})];policy=ResiliencePolicy(enabled=True,host_failure_tolerance=1)
        with self.assertRaisesRegex(ValueError,"prefix 1"):
            validate_outcome(Plan(id=0,action=[action(1,1),action(2,2)]),cur,new,hosts,reqs,policy,group)
        self.assertEqual(validate_outcome(Plan(id=0,action=[action(2,2),action(1,1)]),cur,new,hosts,reqs,policy,group)[0],"PROTECTED")

    def test_affined_pair_cannot_be_serially_split(self):
        hosts=[host(0),host(1)];reqs=[vm(1),vm(2)]
        cur={1:allocation(1,0),2:allocation(2,0)}
        new={1:allocation(1,1),2:allocation(2,1)}
        with self.assertRaisesRegex(ValueError,"prefix 1"):
            validate_outcome(Plan(id=0,action=[action(1,1),action(2,1)]),cur,new,hosts,reqs,ResiliencePolicy(enabled=True),[VMGroup(0,True,{1,2})])

    def test_actual_failure_domain_spread(self):
        args=list(basic());args[3][1]=replace(args[3][1],failure_domain=args[3][2].failure_domain)
        args[5]=ResiliencePolicy(enabled=True,failure_domain_spread=True)
        with self.assertRaises(ValueError):validate_outcome(*args,groups=[VMGroup(0,False,{1,2})])

    def test_zero_group_budget_refuses_and_positive_budget_passes(self):
        args=list(basic());args[5]=replace(args[5],max_group_migrations=0)
        with self.assertRaisesRegex(ValueError,"group migration budget"):
            validate_outcome(*args,groups=[VMGroup(0,False,{1,2})])
        args[5]=replace(args[5],max_group_migrations=1)
        self.assertEqual(validate_outcome(*args,groups=[VMGroup(0,False,{1,2})])[0],"PROTECTED")

    def test_n_plus_k_is_not_lowered_to_make_new_demand_fit(self):
        hosts=[host(i,memory=10) for i in range(3)]
        reqs=[vm(1,6),vm(2,6,state=VMState.PENDING)]
        cur={1:allocation(1,0)};new={1:cur[1],2:allocation(2,1)}
        plan=Plan(id=-1,action=[action(2,1,"deploy")])
        policy=ResiliencePolicy(enabled=True,host_failure_tolerance=2)
        before=asdict(policy)
        with self.assertRaises(ValueError):validate_outcome(plan,cur,new,hosts,reqs,policy)
        self.assertEqual(asdict(policy),before)
        self.assertEqual(validate_outcome(plan,cur,new,hosts,reqs,replace(policy,host_failure_tolerance=1))[0],"PROTECTED")

    def test_degraded_recovery_retains_k_and_reserves(self):
        args=degraded();saved=asdict(args[5])
        with self.assertRaises(ValueError):validate_resilience(args[3],args[4],args[5])
        protection,digest=validate_outcome(*args,background_ids={3},recovery_ids={1,2},degraded_recovery=True)
        self.assertEqual(protection,"DEGRADED_RECOVERY")
        self.assertEqual(asdict(args[5]),saved)
        self.assertEqual(digest,outcome_sha256(args[0]))

    def test_degraded_new_demand_refused(self):
        args=degraded();args[4].append(vm(4,1,state=VMState.PENDING));args[2][4]=allocation(4,2);args[0].action.append(action(4,2,"deploy"))
        with self.assertRaisesRegex(ValueError,"new PENDING"):
            validate_outcome(*args,background_ids={3},recovery_ids={1,2},degraded_recovery=True)

    def test_degraded_healthy_source_and_missing_failed_scope_refused(self):
        args=degraded();args[3][3]=replace(args[3][3],healthy=True)
        with self.assertRaisesRegex(ValueError,"unhealthy source"):
            validate_outcome(*args,background_ids={3},recovery_ids={1,2},degraded_recovery=True)
        with self.assertRaisesRegex(ValueError,"outside explicit recovery batch"):
            validate_outcome(*degraded(),background_ids={3},recovery_ids={1},degraded_recovery=True)

    def test_degraded_cannot_move_healthy_background(self):
        args=degraded();args[2][3]=allocation(3,1);args[0].action.append(action(3,1))
        with self.assertRaisesRegex(ValueError,"fixed native resident was moved"):
            validate_outcome(*args,background_ids={3},recovery_ids={1,2},degraded_recovery=True)

    def test_degraded_complete_batch_and_retained_reserve_required(self):
        args=degraded();args[0].action.pop();args[2][2]=args[1][2]
        with self.assertRaisesRegex(ValueError,"omits selected failed"):
            validate_outcome(*args,background_ids={3},recovery_ids={1,2},degraded_recovery=True)
        args=degraded();args[5]=replace(args[5],memory_reserve_percent=30)
        with self.assertRaises(ValueError):
            validate_outcome(*args,background_ids={3},recovery_ids={1,2},degraded_recovery=True)

    def test_degraded_fixed_restored_prefix_prevents_favorable_reassignment(self):
        args=degraded();args[2][2]=allocation(2,1);args[0].action[1].host_id=1
        with self.assertRaises(ValueError):
            validate_outcome(*args,background_ids={3},recovery_ids={1,2},degraded_recovery=True)

    def test_shared_deadline_not_reset_per_prefix(self):
        seen=[]
        def witness(*a,**kw):seen.append(kw["deadline"])
        with patch("lib.reserve_outcome.validate_joint_recovery_fit",side_effect=witness),patch("lib.reserve_outcome.validate_resilience",side_effect=witness):
            self.assertEqual(validate_outcome(*basic())[0],"PROTECTED")
        self.assertEqual(len(seen),4)
        self.assertEqual(len(set(seen)),1)

    def test_slow_proof_is_refused_after_shared_deadline(self):
        clock=[monotonic()]
        def witness(*a,**kw):clock[0]=kw["deadline"]+0.01
        with patch("lib.reserve_outcome.monotonic",side_effect=lambda:clock[0]),patch("lib.reserve_outcome.validate_joint_recovery_fit",side_effect=witness):
            with self.assertRaisesRegex(ValueError,"shared proof time budget"):
                validate_outcome(*basic())

    def test_policy_and_outcome_cannot_change_while_proving(self):
        args=list(basic())
        def change_policy(*a,**kw):object.__setattr__(args[5],"host_failure_tolerance",0)
        with patch("lib.reserve_outcome.validate_joint_recovery_fit",side_effect=change_policy):
            with self.assertRaisesRegex(ValueError,"policy changed"):validate_outcome(*args)
        args=list(basic())
        def change_action(*a,**kw):args[0].action[0].eligibility_sha256="b"*64
        with patch("lib.reserve_outcome.validate_joint_recovery_fit",side_effect=change_action),patch("lib.reserve_outcome.validate_resilience"):
            with self.assertRaisesRegex(ValueError,"outcome changed"):validate_outcome(*args)

    def test_malformed_ids_tokens_and_duplicate_nics_fail_closed(self):
        for field,value in [("vm_id",True),("host_id",-1),("ds_id",None),("eligibility_sha256",0),("eligibility_sha256","G"*64),("operation","delete")]:
            args=list(basic());setattr(args[0].action[0],field,value)
            with self.subTest(field=field,value=value),self.assertRaises(ValueError):
                validate_outcome(*args)


if __name__=="__main__":
    unittest.main(verbosity=2)
