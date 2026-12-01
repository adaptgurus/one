> R18 extends the settled-history rules below for the enrolled continuous
> shared-state profile. See [shared custody and cascading recovery](onedrs-shared-security-v1.md).
> Legacy BIOS and historical V1/V2/V3 verification retain their existing rules.

# Native authenticated fenced recovery

## R45 managed movement is a separate capability

The fenced recovery security gate is for the original UNKNOWN source and its
unplanned restart. It is not a prerequisite for ordinary native placement,
Balance/Pack or managed migration of a healthy, stable RUNNING VM. The
checked managed-migration predicate independently checks the current native
VM lifecycle, original host accounting, destination accounting, cluster and
datastore, and the existing durable shared-state action guard. An ordinary
UEFI, Secure Boot or vTPM VM without an enrolled continuous-state profile is
not rejected solely for lacking that crash-only profile. The native driver,
CPU/device compatibility, storage, authorization and other native checks
remain authoritative. Enrolled continuous-state VMs still cannot enter
ordinary managed movement outside their custody contract.

The generic signed independent compute/storage evidence contract does not
require an IPMI, Redfish, switched-PDU or dedicated NFS implementation.
Alternative independently qualified authorities must satisfy the same exact
original source, durable exclusion, exclusive writer and release/readback
contract. Neither monitor loss nor an unverified provider assertion is
sufficient. The implemented dedicated shared-security profile's runtime,
NFS and enrollment prerequisites remain required if that advanced
continuous-state crash-recovery capability is selected. They do not apply
to all managed DRS actions. Actual abrupt-host recovery still requires
the existing independent native admission and security gates.


## Authority and scope

This native metadata boundary allows a settled `ACTIVE/UNKNOWN` VM to retain a
known source placement only after an external fence authority has proved that
the exact source incarnation is held off. It does not perform power operations,
create placement rules, or replace native VMGroup membership. The production
fence implementation remains an external prerequisite. The disposable `.247`
realm uses a separately labelled, one-off qualification witness.

The first protocol admits a source containing only settled UNKNOWN workloads
with started, open current histories. A pending driver, cancellation marker,
unclosed predecessor, offline/resuming resident, omitted workload, or incomplete
inventory refuses registration. An empty source inventory is valid and grants
no VM recovery. Arbitrary older histories are never a substitute for current
native placement. This is a bounded host-failure recovery contract; it does not
claim collective multi-member affine evacuation or physical fault independence.

## Native identity

`HOST/FENCE_INCARNATION` is an unpredictable, server-owned 64-hex value outside
the editable host template. It is established only by a native allocation or
ordinary locked persistence operation, and must be read back after that write
is acknowledged before an operator pins it. A read of a legacy host leaves the
field empty. Reallocation gets a new incarnation.

`HOST/FENCE_ERROR_EPOCH` is a second server-owned 64-hex value established when a
native write publishes ERROR. Repeated ERROR writes retain it. A successful
non-ERROR write clears it, so a later failure cannot reuse an earlier active
context. Both fields are included in the native material projection. Neither
field represents a physical boot ID. Physical UUID and boot ID are assertions
from the configured external fence authority.

## Configuration

Two scalar `oned.conf` settings enable the authority:

```
ONE_DRS_FENCE_CONFIG = "/etc/one/onedrs-fenced-recovery.xml"
ONE_DRS_FENCE_CONFIG_SHA256 = "<exact lowercase SHA256 of the configuration file>"
```

The file and every ancestor must be root-owned, nonsymlink, and not group/world
writable; the regular file must have one link. Public material may be readable
by the native service. No private signing key belongs on controllers, compute
guests, a datastore, or a fence receipt export. The configuration is immutable
for the process lifetime. It is parsed once and failure stays closed until a
controlled native restart.

`one_drs_fence_proof::Configuration::to_xml()` defines the exact canonical file
format. It contains VERSION=1, REALM, a 64-hex AUTHORITY_EPOCH,
CANDIDATE_SHA256 (the hash of the running `/proc/self/exe`, not a disk pathname),
PUBLIC_KEY_SHA256, base64 of one canonical Ed25519 public PEM, and ordered HOSTS.
Each HOST has ID, NAME, CLUSTER_ID, physical UUID, and native INCARNATION. Native
IDs, physical UUIDs, names and native incarnations must be unique. The configured
file SHA is included in every signed proof and its durable-record namespace.

Rotate the key or mapping only after all old contexts have been explicitly
revoked and their external holds reconciled. Preserve old native records and
witness journals. A new pinned configuration has a distinct record namespace;
old signatures cannot authorize it. A controller restart invalidates existing
native material plan leases. Active registered holds themselves remain durable
under the same configuration and continue to require explicit revocation.

## Signed protocol

The wire envelope is canonical ASCII XML:

```
<ONE_DRS_FENCE_PROOF><VERSION>1</VERSION><PAYLOAD>base64</PAYLOAD><SIGNATURE>128 lowercase hex digits</SIGNATURE></ONE_DRS_FENCE_PROOF>
```

The signature is Ed25519 over the exact decoded payload bytes. The payload's
first field is the explicit purpose `ONE_DRS_FENCED_RECOVERY_V1`. Its ordered
fields are PROTOCOL, KIND (CLAIM or REVOKE), REALM, AUTHORITY_EPOCH, SEQUENCE,
EVENT_ID, ISSUED_AT, EXPIRES_AT, CONFIGURATION_SHA256, CANDIDATE_SHA256,
POLICY_SHA256, HOST, ERROR_EPOCH, SOURCE_BOOT_ID, SOURCE_POWER_STATE (exact OFF),
CLAIM_SHA256, and AFFECTED_VMS. Each ordered VM binds ID, VM_STIME, SEQUENCE,
HOST_ID, CLUSTER_ID, DATASTORE_ID, HISTORY_STIME and DEPLOY_ID. CLAIM_SHA256 is
empty for a claim and equals the original claim payload SHA for a revocation.
A revocation retains the original host, event, boot and complete source history
inventory, with a strictly higher authority sequence.

The verifier rejects DTDs, entities, comments, processing instructions, CDATA,
namespaces, attributes, non-ASCII/control bytes, alternate empty-element forms,
duplicate/unknown/missing/reordered fields, noncanonical base64 and numeric
encodings, overflow, and oversized envelopes. The envelope limit is 512 KiB;
there are at most 1,024 affected histories and 4,096 durable event tombstones
per host/configuration. The complete native VM inventory is bounded at 65,536
non-DONE records and a five-second validation deadline. A bound is a refusal,
never a partial success.

New claims and revocations have a maximum 45-second acceptance window and at
most five seconds of future clock allowance. Expiry does **not** release an
accepted external power hold. A witness must continue holding the source off
until explicit revocation and its own recovery/acknowledgement protocol finish.

## Native RPC and uncertainty

All three methods use existing native HOST ADMIN authorization. Mutating routes
are leader-only through the existing Request machinery. The read-only info route
is also available on followers; their MATERIAL_READY is0 because they cannot
admit recovery. An independent voter acknowledgement checks the exact stored
revocation identity, not permission to dispatch.

| Method | Arguments after native session | Successful result |
| --- | --- | --- |
| `one.host.fencedrecovery.register` | host ID, signed CLAIM envelope | `ONE_DRS_FENCE_STATUS` XML |
| `one.host.fencedrecovery.revoke` | host ID, signed REVOKE envelope | `ONE_DRS_FENCE_STATUS` XML |
| `one.host.fencedrecovery.info` | host ID | Read-only exact status XML |

Status contains VERSION, HOST_ID, STATE (ABSENT, ACTIVE or REVOKED),
CONFIGURATION_SHA256, SEQUENCE, EVENT_ID, CLAIM_SHA256, PROOF_SHA256 and
MATERIAL_READY (0 or 1). A client must not release its native hook when
MATERIAL_READY=0, even if a claim row is visible after an ambiguous write. This is
an acknowledgement of native metadata, never permission to issue a power action.

Registration independently reads the current native ERROR event, configured
host identity, exact cluster template digest, all non-DONE VMs, and every
affected canonical history. A callback's caller-supplied HOST XML is not native
authority. A new claim cannot replace an active hold. Every accepted sequence
and event is consumed durably; response loss never makes a mutation retryable.
Use `info` to reconcile the exact event, sequence and hashes after uncertainty.

Revocation requires the exact stored claim and all affected workloads either
DONE or settled RUNNING at a later history on a currently MONITORED destination.
It also checks that no new or provisional VM remains on the old source. Changing
host health or policy may invalidate use of a claim, but cannot prevent removal
of its authority once recovery is proven. The fresh revocation still attests
that the exact physical source is held OFF. The witness may release that hold
only after its independent native, guest, duplicate-writer and consumer checks.

Records are normal replicated native `system_attributes`, not host templates.
Registration/revocation take the authority mutex, then the existing material
MutationScope, perform only DB/get_ro reads, and publish with normal SystemDB
writes. They never acquire mutable VM/host/group locks under the low guard.
The material epoch invalidates on every authority mutation. A write or
readback ambiguity retains the power hold and cannot be replayed automatically.

## Placement integration

`known_source` is read-only and validates the exact current UNKNOWN history.
The VMGroup consumer may use it for guarded placement reconciliation. An exact
current V3 survivor-scoped proof represents the failed source as physically
unplaced while retaining canonical group membership and failed-source reserve
accounting. Older supported proof paths retain their original source placement
semantics. Membership and policy edits remain UNKNOWN-closed.
`known_admitted_source` validates the immediate original predecessor after the
native API has published a pending enforced target history. It requires native
ACTIVE/UNKNOWN origin, current STIME=0, a one-step sequence increment, an open
started predecessor, same datastore, and no driver/cancel/checked-pending marker.
No caller-supplied synthetic VM is accepted.

The scheduler removes unverified UNKNOWN candidates from ordinary PLACE,
selects verified UNKNOWN+RESCHED recovery separately, and serializes the exact
registered envelopes and selected VM IDs before `bind_input` hashes the native
message. Python receives those facts in that message and never fetches a later
authority snapshot. Existing N+K/reserve policy stays unchanged; consumed reserve
is DEGRADED recovery, not restored protection. API and final LCM consumers retain their native admission and exact current
proof checks. Source support for reconciled VMGroup recovery does not constitute
native runtime qualification.

## R15 stranded VMGroup reconciliation

The scheduler serializes complete canonical native VMGroup definitions and all
role members, including fenced stranded workloads outside the selected recovery
batch. Before producing the message it checks each canonical role ID/name, each
member exactly once, and every member's inverse VM template group/role binding.
The Python parser repeats this exact reconciliation on the immutable native
message. Empty roles remain valid; absent peers, duplicate membership, inverse
mismatches and unresolved role references refuse planning.

`STRANDED_VMS` retains the original fresh V3 affected history, production scope
checks where applicable, and allocated CPU/memory demand. Stranded nonproduction
or unsupported-security workloads are never promoted to recovery candidates.
Their physically excluded failed-host placement does not pin selected group
members to a failed host. Their canonical group membership and the complete
native affinity/anti-affinity, host-affinity and failure-domain rules remain.

`UNPLACED_GROUP_VMS` separately identifies inventory-only peers in settled
unplaced states. Closed old histories do not create present host occupancy;
POWERED-OFF, unsettled and transitional peers are not silently classified this
way. Selected recovery and ordinary placement requirements remain disjoint from
this set. Fixed running peers remain fixed constraints. The native solver must
find a feasible placement under the retained rules or return no admissible plan.

Final native VMGroup admission and outcome observation use the same fresh proof
semantics for physically excluded group peers. A changed or expired fence,
changed membership, stale native material or an infeasible target continues to
hold recovery. No group rule is removed or rewritten by this path.

## R15 NVRAM preservation and secure-state boundary

The KVM deployment path preserves existing NVRAM bytes and checks their actual
format against the domain declaration. A mismatched format refuses boot instead
of converting the firmware template over a restored file. A security-state
recovery with missing NVRAM refuses blank initialization. Ordinary new NVRAM is
prepared separately and linked without replacing an existing destination. The
original TPM restoration and protected native preboot verification still run.

This is a restoration correctness fix. Durable post-crash Secure Boot/vTPM/NVRAM
recovery remains blocked until pre-failure disk/security-state custody, exact
secret/identity preservation, compatible target enrollment and independent
exclusive writer transfer are implemented for the actual storage environment.
The existing security-state admission restriction is retained. R15 does not
claim that a stopped-VM backup receipt or a later physical fence recovers state
that was lost with the failed host.

## R19 native lifecycle closure

Continuous shared-state custody now separates original writer identity from a
later failed SHUTDOWN/CANCEL ticket. The exact settled failure can enter fenced
UNKNOWN recovery while its real reply remains an immutable tombstone.

An original pending power-off instead consumes independently registered
physical closure of all required writers. A durable intent/request/plan identity
drives native power-off completion and restart continuation without a new
guest command, synthetic MAD SUCCESS or protected-plan success. Powered-off
placements remain visible in fencing inventory after offline movement, and
fresh physical claims can reconcile their retained ancestors before cleanup.
Neither this bookkeeping nor nonproduction power-off completion selects an
additional recovery workload. See `onedrs-shared-security-v1.md` for the exact
closure, inventory and release rules.

## Verification boundary

`tools/onedrs_qualification/fence_proof_contract.cc` exercises real Ed25519 and
libxml parsing, freshness, hostile canonical forms, exact host/history binding,
durable replay tombstones, and revocation. Optional Host and scheduler model
roundtrip tests preserve old unbound fixtures without inventing authority.
Source checks are not native fault-test acceptance. Combined native HOST ADMIN,
database-failure/restart, group recovery, and the real two-host fenced test must
pass on the frozen candidate before a production recovery claim is made.
