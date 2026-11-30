# OneDRS source review and closure record — R26

## Scope and acceptance

This change completes the concrete persistence, operator-publication, optimizer
and scheduler defects identified in the R26 source review. It preserves native
OpenNebula placement authority and the existing platform/BFF/V7 contracts.
It does not assert complete module acceptance, production qualification, or
that unknown infrastructure-specific adapters are implemented.

The controlling handoff permits source editing, static/interface review,
syntax parsing, diff inspection and Git publication. No compiler, automated
test, SQL fixture, solver, package build, deployment, physical fence or VM
operation was executed during this change. Regression files below are authored
source for the later qualification phase, not passing execution evidence.

## Implemented defects and behavior

| Defect | Source correction | Resulting boundary |
| --- | --- | --- |
| First operator publication used UPDATE against an absent SystemDB row | Journal retains exact previous bytes; typed replicated INSERT/UPDATE compares original row and intent | First-use membership publication can persist; stale or unacknowledged writers cannot continue |
| Two-row membership failure poisoned general material without a row-specific recovery proof | Original prepared journal, actor and hashes authorize exact VMGroup and VM row writes; both rows are read back before acknowledgement | An interrupted exact row is reconciled only after the ordered native barrier and a fresh object reload; remaining original row repair still needs the existing checked reconciliation request |
| Canonical shared-security JSON was passed to SystemDB's XML-only validator | Typed generated-key persistence writes through LogDB with original-body and material-intent predicates | Enrollment can insert JSON and later observations can update it; isolated writes have exact recovery, compound lifecycle scopes keep their full original uncertainty |
| A VM ID could retain the same projected identity after creation-time change | Root VM STIME participates in the material projection | A different original incarnation invalidates old review material |
| An allocated VM without eligible hosts was silently changed to pending | Preserve its nonpreemption constraint and retain constant host-allocation equalities | A resident without a safe host makes the model infeasible; a new unplaced VM may remain pending |
| Network alternatives were all required; empty/missing NIC and datastore references could disappear or raise lookup errors | Per-NIC equality, per-VNet upper bound, complete empty constraints and cluster intersections; bounded absent-resource handling | Each placed NIC selects one existing eligible network with distinct-network and IP limits; missing referenced storage cannot authorize placement |
| Affined initial workloads skipped aggregate NIC cluster filtering | Common-host matching includes the pending members' network constraints | An initially affined group cannot cross incompatible NIC clusters |
| Unknown/zero/nonfinite objective inputs and unsupported allocation shapes reached solver construction | Explicit finite objective/bound validation and the native single-system-datastore contract | Invalid objectives, eviction requests and alternate-result-count requests are explicit input errors |
| Optimal problem status alone accepted an unproven integer-feasible result; extraction could publish partial or incomplete allocations | Require optimal solution status, finite binary values, complete host/NIC/store selections, and publish the result atomically | Unproven, fractional or incomplete assignments never become a native allocation |
| PLACE serialized output before checking solver failure | PLACE and OPTIMIZE require OPTIMAL before constructing the scheduler response | Unbounded, undefined, infeasible and unsolved results cannot publish an ordinary plan |
| Active global placement check remained unfinished at scheduler entry points | Acquire the native global plan lock at the common PLACE driver entry and retain it through input publication | An APPLYING global plan cannot race a new PLACE input publication |

The unused legacy datastore builder was removed after confirming it had no
callers. The remaining abstract Mapper methods are abstract interface contracts,
not callable concrete implementations. Native eviction and k-best publication
are outside the selected native contract and fail explicitly. The migration-count
criterion now prioritizes feasible new placements before minimizing all enabled
migration kinds.

## Persistence and recovery invariants

The operator scope cannot grant placement authority, cannot run under an active
placement Context, and cannot write tables other than the original VM and
VMGroup. Its native VM incarnation, publication nonce and exact canonical
journal must still match. SQL application is conditional on both original row
bytes and the persisted exact admission intent. A successful same-term metadata
write preserves the reviewed epoch; an interrupted write invalidates old leases
and requires a fresh native read. Each acknowledged membership row changes
material; journal retirement follows readback of both recorded after-images.

The shared-state writer preserves an existing validated boot action only after
a certain same-term isolated custody commit. A lost acknowledgement never uses
that restoration. If the caller already owns a compound material scope, the
JSON write remains inside that original scope; a single-row marker cannot erase
uncertainty from earlier lifecycle writes. An unrelated UNKNOWN state, a missing
or third-version row, old unproven dispatch, or mismatched original authority
remains held. No generic force-clear, replay, re-signing or reconstructed secret
is added.

The quota-routing concern examined during this review was not a defect:
User/Group use the local LogDB authority, which is the same database identity
registered with admission. No quota-routing workaround was added.

## Verification performed

- Source/interface and lock-order review of the changed paths and actual
  SystemDB, LogDB, VMGroup serialization and scheduler call sites.
- Python AST parsing of every changed Python source and the extensionless
  PLACE/OPTIMIZE entry points.
- `git diff --check` for the complete change.
- Source scan of concrete OneDRS native paths and the platform's 122 identified
  production Go/TS/TSX/JS paths. No unfinished concrete implementation was
  identified by that scan; abstract methods, test doubles and UI input hints
  were classified separately. This scan is not proof of global feature completeness.

Regression sources retained for later execution:

- `tools/onedrs_qualification/native_move_systemdb_source_test.py` and
  `native_move_systemdb_test.cc`: actual SystemDB/SQLite source harness for first
  insert, exact stale-body refusal, lost acknowledgement and restart of the
  operator journal and canonical JSON custody. Raft transport remains an
  explicitly isolated test boundary.
- `tools/onedrs_qualification/native_operator_journal_test.cc`: original journal
  bytes, stale writer refusal and reload semantics.
- `tools/onedrs_qualification/native_material_projection_test.cc`: VM incarnation.
- `src/schedm_mad/remotes/one_drs/tests/test_optimizer_resource_boundaries.py`:
  actual ILP resource cases plus result/argument validation cases.
- `src/schedm_mad/remotes/one_drs/tests/test_solver_publication_boundary.py`:
  actual PLACE entry control flow refuses nonoptimal output before serialization.
- Existing retained-storage regression now expects infeasibility, rather than
  silent eviction, when an allocated recovery resident has no eligible capacity.

## Exact remaining work

### Native cases that remain held

R26 adds recovery for its newly typed exact writes and original membership saga.
It does not introduce a universal repair authority for old, unrelated multi-row
material ambiguity, missing original plan/history/accounting evidence, or older
unproven dispatches. Those cases require original independent evidence and a
specific reviewed reconciliation or custody-aware maintenance/migration procedure.
Legacy live arbitrary SQL and generic offline repairs remain refused for retained
custody. Do not clear or delete original records to manufacture completion.

Uniform R26 native writers are required. Earlier versions do not understand the
new exact-intent kinds. VM material hashes now include root STIME; outstanding
reviews must be regenerated, and original unresolved publications must be
reconciled under their original qualified writer contract before an upgrade.
There is no automatic conversion of old approvals or journals.

### External installation contracts and qualification

1. Identify and enroll the actual independent outer compute/PDU authority,
   complete real power paths, native-to-physical identities, durable restart
   inhibition and original-authority release/readback. The existing switched-PDU
   profile can be used only if it controls every actual path; another controller
   needs its real API and custody contract before a concrete adapter can be written.
2. Supply the actual NAS or qualified dedicated Linux NFS authority's complete
   writable-path/source map, anti-spoofing, durable writer revocation, monotonic
   epochs, restart custody and read/write quorum. An endpoint address alone does
   not specify or prove those semantics.
3. Prepare and independently qualify compatible runtime and host/guest assets.
   Prior observed libvirt 11.10 and swtpm 0.8 were below the selected qualified
   profile; source staging is not an installed runtime qualification.
4. Perform actual original RUNNING-to-clean-POWEROFF guest enrollment with the
   original TPM secret and current disk/NVRAM/TPM state, qualified destinations,
   and the independent physical authority configuration.

No actual controller contract or original guest enrollment was supplied by this
source change. Compilation, targeted crash/SQL/leader qualification, RPMs and E2E
remain later-phase work. Final module acceptance and RPM/E2E readiness are not
asserted by this source record. The platform's R26 status and publication receipt
carry the exact remotely verified source pins.
