# OneDRS continuous shared security state, version 1

## Delivery boundary

R17/R18 implement native enrollment, replicated writer custody, a root host
authority, deployment and shutdown integration, and original-attempt recovery
for a fixed KVM guest whose current disks, raw UEFI variable store and TPM 2.0
state reside on independently fenced synchronous NFSv4.1 storage.

This source increment is unbuilt and unqualified. No runtime operation, RPM
build, automated test or deployment was performed during its development.
Source implementation is separate from production qualification. The actual
infrastructure must satisfy the installation and qualification boundary below;
no runtime success, stock-host compatibility or production readiness is claimed.
Existing R15/R16 physical hold and VMGroup custody remain mandatory.

## State and ownership

The running guest consumes the same current state files after a host failure.
There is no restore from a stopped backup, generation rollback, NVRAM template
copy, new TPM initialization, saved-memory restore or replacement TPM secret.
File and directory durability, actual runtime compatibility and independent
compute/storage exclusion are prerequisites, not inferred from a VM tag.

Native SystemDB stores `ONE_DRS_SHARED_SECURITY_V1_<VMID>_<STIME>`. The native
material guard serializes exact previous-body comparisons and replicated
writes. A boot transition preserves only its own current native action lease;
other material changes retain ordinary admission invalidation. Uncertain
persistence closes admission and requires observation of the original record.

Each writer attempt retains its host ID, host boot ID, original History
sequence/time and native DEPLOY token. A separate current History cursor can
advance only for the existing authenticated, never-dispatched cancellation
lineage. The original physical token is never changed by that rebase.

Attempts progress through RESERVED, STARTING, RUNNING, STOPPED, FENCED or
EXCLUDED. Native DEPLOY preparation persists RESERVED before writing its MAD
payload. Its host boot is initially unbound; BEGIN binds the actual qualified
host boot, or an independent physical claim binds the excluded boot. Prior
attempts are retained. A target that has not reached observed RUNNING retains its
predecessor fence dependencies. Another target must exclude every unresolved
writer, including those predecessor dependencies, before authorization. Holds
are released only by the existing independent authority after native
reconciliation; this host program never releases one.

## Supported guest and host profile

The profile has these source-enforced properties:

- An existing native VM with its original explicit OS UUID, unchanged owner,
  creation time, hardware template, machine, CPU, firmware and device graph.
  Placement policy and VMGroup membership are not hardware identity and remain
  subject to their independent native checks.
- Concrete x86-64 q35 machine, explicit pflash loader and Secure Boot mode, raw
  current NVRAM, and an emulator TPM 2.0 with original PCR banks. The CPU model is
  concrete and checked in full. A generation ID, if present, is retained.
- The exact source firmware and every observed executable mapping of QEMU and
  swtpm are SHA256-bound. Every eligible target must contain those same guest
  runtime assets, in addition to its own independently qualified host runtime.
- File-backed raw/qcow2 disks without backing graphs, internal snapshots,
  external data files, shareable disks or transient overlays. Writable disks
  use synchronous cache policy and stop on write errors. The original context
  ISO is retained. Hardware hotplug, snapshot/backup restore, live migration
  and runtime resizing are denied while enrolled.
- Libvirt 12.10.0 or later with the explicit TPM fsync/backup XML controls, and
  swtpm with `tpmstate-opt-lock`, directory fsync and directory backup controls.
  TPM state uses an explicit directory, locking, fsync, persistent state and
  disabled backup rollback. Successful version checks alone do not qualify a
  runtime: its exact binaries, mapped libraries, kernel, machine identity,
  daemon identities, mounts and independent qualification are also checked.
- R44 requires the EL9 dynamic SELinux and DAC labeling profile: both
  drivers must be explicitly dynamic with relabel enabled. Original
  observation retains the actual source labels; the prepared deployment
  contains only the unchanged dynamic policy, not source-allocated
  labels. Source and live target QEMU/swtpm must share the actual
  domain's sVirt MCS category pair, its image-label categories must match,
  DAC must match the enrolled QEMU UID/GID, and global SELinux must be
  Enforcing. Process start identities, command/executable and context
  are bracketed across the existing process asset checks. Static labels,
  relabel suppression, duplicate/foreign drivers and per-device label
  overrides are refused. These observations do not replace independent
  installed policy, per-domain permissive-mode, NFS file-label and
  cross-guest device/disk isolation qualification.
- System libvirt at `qemu:///system`, Python with libvirt bindings and Linux
  pidfd support. The entry point is a root-owned regular executable at
  `/usr/libexec/onedrs-shared-security`, not a writable remotes script.
- All current disk/NVRAM/TPM paths are on the qualified NFSv4.1 mounts, using
  hard TCP, synchronous I/O, `sec=sys` and server-side locking. Native datastore
  IDs, mount sources and mount roots must match. Root squash is supported:
  state access uses the exact QEMU/swtpm UID, GID and supplementary groups.
- Original NVRAM and TPM destination directories are provisioned in advance by
  the storage administrator with the qualified daemon ownership. The helper
  does not create a replacement storage layout or change export permissions.
- Native controller and host catalogs, credentials and local journals have
  protected ownership and no writable ancestry or symlinks. The local journal
  is on durable ext4/XFS and is separate from shared guest storage. Libvirt
  autostart is prohibited for the original enrolled guest.

The observed development hosts have libvirt 11.10 and swtpm 0.8. They do not
satisfy this profile and were not upgraded or enrolled in this code-only phase.

## Configuration schemas

All JSON inputs are bounded, canonical ASCII JSON with sorted keys and compact
separators; one final newline is permitted. SHA256 pins cover the exact file
bytes, including that newline. Do not supply invented qualification receipts,
asset hashes, identities or credentials.

Native daemon configuration names are `ONE_DRS_SHARED_SECURITY_CONFIG` and
`ONE_DRS_SHARED_SECURITY_CONFIG_SHA256`. The file must be root-owned and
readable by the native daemon without writable ancestry. Configuration is
loaded once per native daemon process.

The catalog schema is `onedrs.shared-security-catalog/v1`:

| Field | Required meaning |
| --- | --- |
| `fence_configuration_sha256` | Exact currently configured native C3 authority file digest |
| `valid_until` | Independent qualification expiry, Unix seconds |
| `hosts` | Ordered unique native host IDs, physical UUIDs, incarnations and distinct host agent UIDs |
| `vms` | Ordered immutable VM profiles generated from actual original source observations |

Each host has `id`, `uuid`, `incarnation`, `agent_uid`, `runtime`. The agent is
a distinct native user with HOST ADMIN on that host. Native additionally checks
the exact user ID; HOST ADMIN on a different host cannot acknowledge its writer.
The physical UUID/incarnation must match the native C3 configuration.

The runtime object contains `qualification_evidence_sha256`, `qualified_until`,
`machine_id`, `kernel_release`, `kernel_notes_sha256`, `libvirt_version`,
`assets`, `mounts`, `opennebula_uid`, `qemu_uid`, `qemu_gid`, `qemu_groups`,
`swtpm_uid`, `swtpm_gid`, `swtpm_groups`. `assets` maps absolute protected file
paths to their actual SHA256 digests. `mounts` is an ordered collection of
objects with `datastore_id`, `path`, `root`, `source`. Supplementary group arrays
are sorted and unique. UID/GID choices must match actual daemon processes.

Each VM profile contains `vm_id`, `vm_stime`, `uid`, `gid`,
`vm_material_sha256`, `uuid`, `datastore_id`, `source_host_id`,
`source_history_sequence`, `enrollment_id`, `state_generation`, `host_ids`,
`domain_base64`, `domain_sha256`, and `state`.

The state object contains:

| Field | Contents |
| --- | --- |
| `nvram` | `path`, `source_path`, `format` (`raw`), `maximum_bytes` |
| `tpm` | Current shared `path` and original `source_path` |
| `disks` | Ordered `path`, `format`, `readonly`, `virtual_size`, `datastore_id` for every disk |
| `secrets` | Original optional TPM passphrase: `uuid`, protected `path`, `sha256`, original `usage` |
| `guest_assets` | Source firmware and observed QEMU/swtpm executable mapping digests |
| `source_domain_sha256` | Original observed domain bytes after removing only libvirt's runtime domain ID |
| `source_observation_path`, `source_observation_sha256` | Durable original source observation identity |

The native catalog rejects overlapping writable state paths and TPM directories
across VM generations. Read-only media may be shared. Physical mount aliases
and all out-of-band writers are also part of independent storage qualification.

The root-only host configuration path is
`/etc/one/onedrs-shared-security-host.json`. Its schema is
`onedrs.shared-security-host/v1`; fields are `host_id`, `catalog_path`,
`catalog_sha256`, `native_url`, `native_ca`, `native_session`, `journal_dir`.
The session field names a private credential file, not an inline secret.
The endpoint requires verified HTTPS with a pinned root-protected CA file.
XML-RPC mutating requests are not automatically retried by the transport.

## Actual source enrollment workflow

After independently qualifying the infrastructure and runtime, install the
native/host code and a host-only catalog. An empty VM list allows source
observation without granting a shared-state boot.

1. Run `capture-source` for the existing RUNNING VM on its original host. The
   program reads native material/history twice, verifies the actual domain,
   QEMU/swtpm processes, their socket relationship and executable assets, and
   preserves a root-local immutable observation. It does not stop the VM.
2. For an encrypted TPM, the source capture reads system libvirt's original
   root-protected persistent secret definition/value. The secret is passed to
   swtpm by libvirt as a passphrase FD; the helper does not consume that FD or
   attempt an unavailable private-secret API export. It saves the original
   bytes privately and emits only custody paths and digests. Provision those
   same original bytes and UUID/usage on qualified targets through protected
   administrator custody.
3. Prepare a root-owned `onedrs.shared-security-enrollment-input/v1` object with
   `host_ids`, `nvram_path`, `tpm_path`, `nvram_maximum_bytes`, `secrets`. Run
   `prepare-profile` with the source observation, that input, and a new output
   path. This writes a reviewable VM profile; it does not install a catalog or
   authorize boot. Hardware is derived from the observed source. Only current
   state locations, explicit durability policy and host-local tap allocation
   change. Firmware, CPU, devices, TPM PCR banks, UUID and original secrets stay
   bound to the observation.
4. Publish the reviewed profile into the identical protected catalogs and
   exact pins on the native authority and qualified hosts. Qualification,
   publication and restart are administrator operations outside code-only
   development. Keep the source on the same original boot/history.
5. Power off the original VM using native lifecycle control. Run `enroll` on
   the original source. Enrollment requires native POWEROFF, no unresolved
   predecessor or driver, the exact observation, and complete process/file
   closure. The original current state is copied once, as the daemon identity,
   into the preprovisioned shared paths and synced before native ENROLL.
6. Complete the first normal native resume on the same source boot. Its first
   DEPLOY consumes the exact original enrollment digests. Protection cannot be
   advertised before a current-state writer has actually reached RUNNING.

The enrollment intent is journaled before copies. Deterministic temporary files
permit repair of an interrupted original copy. NFS publication uses a
no-clobber hard link followed by directory fsync and removal of the one original
temporary; an interrupted two-link window is reconciled by exact inode identity
before normal single-link validation. Existing current state is never replaced.
Local journal publication uses atomic no-replace rename and directory fsync.

R43 verifies the exact bytes, owner, private mode, link count and inode identity
of both original publication names, and syncs the file and directory before
removing the deterministic temporary link. Missing, corrupt or unrelated link
partners are held without replacement or cleanup. A separate temporary beside
a published single-link file is unresolved, not safe to remove. Repeated
ENROLL acknowledgement and first boot share the exact original enrollment
evidence validator (profile, VM incarnation, source host/boot, history,
generation, observation and native evidence digest). An acknowledged
enrollment without a writer is checked against current NVRAM/TPM bytes and
local writer closure; a changed receipt or changed state cannot acknowledge
enrollment or authorize first boot. Original catalog hash remains in the
receipt across an independently verified catalog renewal.

## Boot and recovery operations

Native RPC is `one.host.onedrssecurestate(session, host_id, vm_id, action,
canonical_request)`. Request fields are `catalog_sha256`, `host_boot_id`,
`history_sequence`, `driver_token`, `evidence_sha256`. Native-generated status
includes the VM incarnation/material, current history, current driver token,
enrollment/attempt record and, for authorization, a short expiry.

| Action | Effect |
| --- | --- |
| `MATERIAL`, `INFO` | Coherent read, including reconciliation after uncertain acknowledgement |
| `ENROLL` | Persist original stopped-source enrollment, once |
| `BEGIN` | Consume the original native dispatch reservation and bind its host boot before physical creation |
| `AUTHORIZE` | Recheck the current native request/lease and every unresolved writer's fresh fence |
| `AUTHORIZE_STOP` | Bind shutdown, force-stop or deploy rollback to its original pending MAD token and current writer; grants no start or outcome acknowledgement |
| `RUNNING` | Acknowledge the actual original runtime after verified resume |
| `OBSERVE_RUNNING` | Record actual original runtime after an uncertain reply or native restart; grants no new start authority |
| `STOPPED` | Acknowledge original local process/file closure and current-state fsync |

The native renderer emits only the protected original domain. Its namespace
marker routes KVM deployment directly to the root helper before ordinary disk
resolution, NVRAM initialization, TPM backup restoration or virsh creation.
The MAD worker passes its original `ONE_DRS_REQUEST` token separately from
the immutable domain. The host helper requires that exact token to match the
pending native reservation; it never selects a newer token from `INFO` or
from a deployment-side VM snapshot. A delayed old command cannot consume a
replacement reservation on the same host.
Shared-state cold transfer issues no disk move or context rebuild: target
storage is the same current graph and is independently checked before creation.

The host helper writes INTENT, CREATE_ATTEMPTED, PAUSED_VERIFIED,
RESUME_ATTEMPTED and RUNNING to its fsynced local journal. Creation is paused.
Actual XML, devices, firmware, process assets, daemon identities, TPM command
options and mount namespaces are verified before native reauthorization and
the original resume. Lost responses are reconciled against this token and
actual state. A create or resume with an uncertain outcome is not replayed.

Normal shutdown, force-stop and deploy rollback carry their original MAD token
into the root helper and hold the same VM lock as boot. A rollback retains its
DEPLOY token instead of borrowing a newer CANCEL or SHUTDOWN request. Native
authorization checks the exact pending request, daemon owner, current history
and writer boot. A durable stop sidecar records INTENT before authorization and
ISSUED before the one physical call; a repeated command observes closure and
does not repeat an uncertain shutdown or destroy. Graceful shutdown observes
closure for 120 seconds, and force-stop for 30 seconds. An unresolved command
requires explicit original-attempt abort or physical fencing. Only actual
process exit, current-state fsync and original-host acknowledgement can close
custody. These operations do not create a legacy TPM backup for the enrolled domain.
Root CLI operations `observe-running` and `observe-stopped` require the
original token. A fresh observation permits only the corresponding native
recovery result; generic recover-success/retry/delete cannot invent it.
Previous-daemon driver tickets can be retired after that exact observation,
without authorizing a new driver dispatch or claiming a completed reserve plan.

`abort-start` is an explicit root operation on the original current token. It
journals the abort before destroying its exact domain. If a transient definition
is missing, it can close that original QEMU UUID or TPM directory using a
verified executable/daemon identity and pidfd signal. Each signal has an
immutable original intent and is not repeated after uncertainty. The helper
then proves closure and publishes STOPPED; it does not restore old files.
If the native DEPLOY ticket exists but no host journal was ever created,
`abort-start` performs no destroy or process signal. It proves actual local
closure and current-state durability, persists a closure-only journal, and
acknowledges that exact native ticket. This also reconciles a crash between
native ticket publication and reservation publication. A missing journal for
an already STARTING/RUNNING writer requires independent physical fencing.

Running enrolled residents are separately pinned for live optimization. Their
qualified cold destinations remain in failure-reserve calculations. Both the
optimizer and independent serialized-outcome verifier enforce the pin, and
native APIs/driver entry points enforce it again. VMGroup constraints remain
native placement authority.

## Unsettled recovery targets and cascading failures

R18 adds a native-owned `ONE_DRS_SHARED_CUSTODY` projection to the existing
operator VM read. The projection is bracketed by native material tokens and
bound to the same VM material digest. It contains the custody-record digest,
exact current/immediate-source capacity commitments and required original
writer histories. User templates cannot supply any of these fields.

Platform `CaptureFencingInventory` consumes this projection for physical hold
acquisition, NFS recovery readback and C3 issuance. It can account for an exact
native handoff with both source and provisional target commitments, and for
pending native drivers. The ordinary `CaptureInventory` retains its strict
ownership and driver checks. A fencing-only inventory cannot become C2
admission evidence. Native C3 registration independently reconstructs the same
complete source writer set from SystemDB; the projection is not an authority
substitute. All attached writable datastores remain covered.

An original source history stays in fresh signed claims while an unsettled
target retains it as a dependency. A source can leave that scope only after
actual local stopped acknowledgement, an observed successor RUNNING boundary,
or the canonical no-driver target cancellation described below. Every required
ancestor must have a fresh physical claim for the exact next survivor at native
admission and again immediately before creation/resume.

A fresh registered physical claim for the current target permits native
reconciliation of the exact original writer reservation, DEPLOY ticket and
open History. Native persists FENCED with the physical-claim digest before
retiring the ticket and publishing UNKNOWN. The original token and any actual
reply remain tombstones; fencing does not fabricate a driver SUCCESS. Target
capacity stays charged until the next ordinary native recovery transition.
Original plan failure notification occurs after object and authority locks are
released. Leader maintenance resumes interrupted queue publication using the
same record and current claim.

The earlier gap after shared cold-transfer bookkeeping but before DEPLOY is
also represented. Native immutable source/target History identifies that
placement even when no guest ticket exists. If independently fenced, its
record uses a separate `placement_id` with an empty `driver_token`; it never
pretends that a guest operation was dispatched. Its ancestor barriers remain
required until a later observed RUNNING boundary.
The same physical reconciliation covers an original first enrolled resume or
a new resume after acknowledged STOPPED, including a durable DEPLOY ticket
whose reservation was not yet published. The exact enrollment or closed
predecessor and native boot History identify that scope. A signed physical
claim records FENCED and retains every unresolved ancestor without fabricating
a host BEGIN, local journal or guest success.

For a failed target that has no transfer or guest ticket and no target writer
reservation, the existing native capacity cancellation can restore the
original UNKNOWN source bookkeeping. This applies to the shared transfer only,
which performs no disk move, context rebuild or guest action. A native
`ONE_DRS_SHARED_NOP_CANCELLATION` marker records that distinction without
erasing the already-published bookkeeping timestamps. The source cursor
advances only through the acknowledged +2 cancellation lineage and the next
fresh signed REFRESH. Bounded leader maintenance scans the configured enrolled
VMs to repair these exact failed-target handoffs even when the source's physical
claim is absent or expired. It does not replay a driver or grant a new lease.
An original target claim racing with this cancellation can be released only
after native verification of that exact closed no-driver History.

Original shutdown/retirement intent is preserved as described below. Unsupported hardware or changed custody remains an explicit
refusal, and no VMGroup, reserve, survivor or physical exclusion check is
removed. A stopped or independently fenced predecessor retains historical
runtime identity; a powered-off ancestor is not required to renew a runtime
execution qualification. Every host allowed to execute still needs a current
qualified runtime and the exact original guest assets.

## R19 lifecycle intent and physical power-off closure

Writer ownership and the latest native lifecycle ticket are distinct. A failed
SHUTDOWN or CANCEL leaves its actual FAILURE tombstone in the same History,
while the original DEPLOY token continues to identify the writer. Fenced
recovery accepts this combination only after the stop intent was cleared and
the native VM returned to RUNNING or UNKNOWN. The request must be settled, have
its original token/owner and name the original SHUTDOWN_POWEROFF state. The
writer, boot, physical claim and current History must still match exactly.
The failure ticket is retained; it is never replaced with a DEPLOY result.

For an existing SHUTDOWN_POWEROFF intent (power-off, force power-off or the
native monitor's original powered-off transition), physical fencing finishes power-off
instead of publishing UNKNOWN or RESCHED. Native verifies fresh registered V3
compute/storage closure for the current writer and every required ancestor,
with each exact boot and History. This closure check grants no destination.
All evidence is checked before one custody CAS. An unavailable or expired
ancestor proof leaves the record unchanged and retains the original intent.

Physically closed attempts retain their original driver token or no-driver
placement identity and gain `phase=STOPPED`, `closure_source=PHYSICAL` and the
actual registered claim digest. The optional native `poweroff_closure` binds
the VM generation/profile, current History, writer, power-off action, original
request fields, native plan/action/generation, closure time and every consumed
physical-claim digest. Its canonical SHA256 is the completion identity. It
does not manufacture a host observation or a MAD SUCCESS. Root STOPPED and
generic recovery cannot overwrite or reclassify this physical evidence.

Native retires the original pending request without changing its token,
operation, owner or actual result. After releasing the original authority
locks, DispatchManager receives the closure identity. The R20 native
\`poweroff_accounting\` continuation binds the same identity, original UID/GID,
and exact running-quota template digest. Its phases are:

1. INTENT: the original active shutdown and quota delta are durable.
2. QUOTAS_APPLIED: each non-administrative owner quota row contains the
   operation receipt and the decrement in one Raft-replicated SQL write.
3. VM_PUBLISHED: original POWEROFF/LCM_INIT and fixed closure-time History
   are durable. Both owner receipts remain held through plan reconciliation.
4. PLAN_RECONCILED (R21): exact-generation native plan outcome and any
   original move journal have been reconciled. The original owner receipts
   can now be retired without replaying the delta or revisiting the plan.
5. COMPLETE: both receipt retirements are acknowledged. Pending custody
   prevents subsequent guest operations until this final phase.

A retry at PLAN_RECONCILED does not acquire a plan lock or re-run the original
plan action. If an owner was legitimately deleted after its receipt was
removed, retirement requires a successful canonical database read proving
both the owner and quota row absent. A missing or unreadable pool object
alone is never proof of retirement. R20 VM_PUBLISHED records remain
compatible: the prior version might already have retired their receipts,
but still requires original plan reconciliation before COMPLETE.

Owner-row mutations are serialized by existing pool locks, compare exact
prior row bytes, and verify the resulting row. User and group are independent
writes; receipt identity makes partial completion replayable. Running CPU,
memory, VM, PCI and configured generic metrics are released, without releasing
basic VM, disk or network quota. No owner lock is acquired while holding the
low material guard. Owner quota-limit recomputation/deletion and offline
quota fsck cannot discard an outstanding receipt. Existing administrative
owner exemptions are retained.

Plan reconciliation preserves genuine historical DONE, fails an incomplete
original action, invalidates only the exact original reserve generation and
never publishes a synthetic MAD success. An exact dispatched explicit move
whose target History is physically closed is terminal PHYSICALLY_CLOSED,
distinct from SETTLED (successful move) and REJECTED (no dispatch). The
native move journal archives that immutable closure evidence. R21 verifies
the exact physical-closure proof on repeated terminal reconciliation and
refuses conflicting no-dispatch evidence. Current placement compliance is
separate from the original outcome: a later settled running History may
prove a recorded placement exception healed without rewriting the physical
closure as move success. A newer plan generation is not overwritten. No subsequent guest operation or physical
hold release is authorized while the continuation remains pending.

A R19 closure already published as POWEROFF without a running-quota receipt
cannot prove whether its old non-idempotent decrement happened. It is
retained fail-closed for independent accounting reconciliation, not replayed.
Source-only implementation is not a runtime, database or crash-injection
qualification result.

The bounded leader scan resumes a durable closure after restart, including a
crash before native ticket retirement, between quota owner writes, after
History/VM publication, or before native plan or journal acknowledgement. It needs the
already-recorded physical fact, not a renewed proof or a second physical
command. A later DEPLOY reservation removes only the completed power-off
continuation; original writer and closure tombstones remain. The qualified
profile's existing prohibition on independent guest autostart remains required.

## R19 powered-off placement and retained-writer cleanup

An enrolled VM that remains POWEROFF after an offline move has a real current
native placement but no new guest writer. Fencing inventory projects that
exact History alongside any retained original writers. It does not invent a
driver ticket, reservation, runtime observation or running workload. Physical
claim registration can therefore cover every capacity resident of this host.
These guests are not queued for restart. Existing native power-off intents
may complete even for nonproduction residents; this grants no production tag
or restart eligibility.

For a settled powered-off placement whose earlier failed start still guards
ancestors, registered fresh physical claims can close every required original
writer. The entire closure is validated before custody publication; no guest,
capacity, driver or quota action occurs in this reconciliation. Retirement,
cleanup and epilog authorization require all original writers to be closed,
including ancestors. The original clean enrollment, before any first start,
can also be retired without inventing a writer. Existing first-start and cold
movement qualification rules remain in force.

After an offline placement is moved away, native release verification requires
a settled later powered-off placement or exact observed RUNNING successor,
unchanged VM/UUID/datastore identity and no pending request, capacity admission,
cleanup, open predecessor or required writer on the old host. The independent
host-wide release still refuses any remaining current or open previous native
placement. Signed claim refresh/removal uses these same native facts.

R19 adds optional fields only to native replicated custody. The external C3
proof and shared inventory wire versions are unchanged. Deploying this source
requires the updated native consumers together; this code-only increment does
not assert native compilation, crash testing or runtime qualification.

## Installation and qualification boundary

System installation copies the root entry point into `/usr/libexec`, enforces
root ownership and mode 0755, and excludes it from writable remotes. Even a
development symlink installation copies this entry point. Custom ONE_LOCATION
trees do not install a sudo entry point. The node sudo policy permits only
`boot`, `stop` and `observe-stopped-uuid`; enrollment, secret capture, abort and explicit
recovery observations require an administrator. The RPM/node package must carry
Python/libvirt bindings and the independently qualified libvirt/swtpm versions.
No RPM was built and no package dependencies were installed here.

Independent outer compute control, whole writable-storage fencing, identity
anti-spoofing, exact quorum/survivor observations, daemon/config custody and
current source enrollment must be established for the actual infrastructure.
The observed nested lab hosts, general-purpose subnet NFS export and existing
runtime do not provide those qualifications. The code must not be enabled with
invented receipts or by relaxing the refusal paths.

## R22 isolated physical power-off material writes

The existing replicated material-admission record now supports one optional
canonical EXACT_WRITE intent. Only the original physical power-off continuation
may create it, from a coherent STABLE material epoch. The intent binds the
closure identity, a whitelisted existing custody/VM/History/user-quota/group-quota
row identity, and SHA-256 of its complete original and intended row bytes. The
previous admission record is compared byte-for-byte. The intent is replicated
and read back before issuing the native canonical update. The update is itself
conditional on both the original row bytes and the exact persisted intent at
SQL application time. The epoch acknowledgement likewise compares the original
intent. A late former-leader write cannot consume a removed intent.

No second material write is permitted inside an unresolved isolated write.
The leader/process-change or exact-intent reconciliation path first commits a
replicated ordering barrier and re-reads the record. Only the exact original
or intended row hash allows a new STABLE epoch, with any old lease invalidated.
A missing row, third row hash, unknown ordering, malformed marker, or unrelated
ambiguous mutation remains quarantined. The next attempt must reload the
native objects; quota writes also compare the exact original custody body.
The VM/History publication path checks incarnation, lifecycle, original
driver tombstone and allowed field changes so a stale active snapshot cannot
undo a committed power-off. No recovery path issues a second driver command,
repeats a receipt-backed decrement, or creates physical authority.

Terminal SHUTDOWN_POWEROFF reconciliation may proceed under the matching old
action marker, without acquiring a placement lease. Another action, unsettled
capacity or cleanup, an unqualified shared-state profile, or changed history
remains held. Even a nonselected shutdown request cannot fall through into
restart placement. Request retirement reconciles both original History and VM
rows; QUOTAS_APPLIED resumes the later publication instead of reverting it.

Upgrade boundary: all native writers must use this version before enabling
this continuation. An older writer cannot interpret the optional marker.
The pre-existing general-purpose material guard retains its conservative
UNKNOWN behavior; this is not a generic repair for arbitrary old SQL or
unrelated fence-registration/plan persistence ambiguity. R19/R20/R21 closures
without an exact intent do not acquire invented evidence retroactively.
The current source-only delivery has not been compiled, fault-injected,
database-backend tested, packaged or deployed. Validate exact SQL predicates
and log ordering on supported SQLite and MariaDB/MySQL versions, both solo
and HA, before promotion; repeat all physical custody and owner-lock checks.

## R23 fence and native plan/journal write recovery

R23 extends the existing exact intent to signed fence contexts, explicit move
journal rows, immutable nonce archives and native plan rows. All of these use
the same canonical material guard, intent comparison at SQL application time,
exact readback and Raft ordering barrier. A first insert or plan deletion
distinguishes a missing row from an empty or malformed row; the absent version
is represented by the digest of the empty string, not a fabricated database
row. Actual SELECT callbacks determine absence, independently of SQLite's
affected-row count. Plan rows also check the duplicated SQL state column
against their canonical XML.

Fence CLAIM, REFRESH and REVOKE continue to require the original signed
configuration, complete validated inventory, event/sequence lineage and
freshness. The leader checks the expiry again before submitting the conditional
write. No recovery path generates or repeats a physical command. A read-only
fence receipt reports MATERIAL_READY only when the material token brackets
the original record read. The platform's existing exact proof/readiness checks
remain required, especially before releasing a physical hold.

Plan and move-journal rows are metadata rather than placement material. On
successful same-term exact publication they restore the already reviewed
stable admission state; this does not acquire a lease. If any acknowledgement
is lost, the original before/after row digest and ordering barrier govern
reconciliation, and the old lease is invalidated. Even when the final
acknowledgement had restored a prior ACTIVE lease, the ambiguous caller cannot
reuse that lease. The next attempt must reload its source objects. Every
runtime plan INSERT, UPDATE and DELETE uses this explicit boundary, including
the original loaded SQL body on updates/deletes. Direct raw plan-table writes
are refused after admission initialization. Ordinary admission-state updates
also compare the previous exact XML. A same-process unacknowledged
STABLE-to-STABLE control update can reconcile only its exact before/after bytes
after the barrier, with a new invalidated epoch; arbitrary material UNKNOWN
remains quarantined.

The scheduler's bounded recovery scan may run when placement admission is
BUSY, so an original terminal physical closure does not wait for its own
busy marker. Ordinary recovery still checks its own placement gate and the
scheduler rechecks admission before new placement. Plan completion does not
treat a reload-required result as proof the old lease vanished, and placement
is not woken on failed terminal plan persistence.

This increment requires a uniform R23 native writer upgrade. The persisted
exact-intent extension is not consumable by R22 writers. General unrelated
multi-row canonical mutation ambiguity and a pre-existing unproven old
closure remain fail-closed; the R23 exact protocol does not retrospectively
invent evidence. Native SQL backend behavior, lock ordering, term transitions,
marker replay, capacity accounting and lifecycle compatibility still require
compilation and targeted crash-injection qualification. No build, runtime
test, RPM or deployment is claimed by this source delivery.

## R24 abandoned explicit-move pre-dispatch reconciliation

The PlanManager leader timer now scans a bounded batch of VM IDs for an
unresolved, unexercised PREPARED or AUTHORIZED explicit move. The scanner
shares the checked admission per-VM owner and takes the existing plan/VM,
journal and material locks in that order. A current, unexpired AUTHORIZED
READY action owned by the current term/instance is not canceled by the scan.
An abandoned PREPARED publication, expired or superseded authorization, or
failed original plan is eligible only if the original reviewed source can
still be proven.

The canonical VM projection must match the original review digest, the
adopted identity and source placement must match, the VM must remain
ACTIVE/RUNNING with its original open History and no pending driver,
capacity, cleanup or reschedule operation, and an actual SELECT must prove
absence of the next History row. Source and target membership must be
consistent with no placement transfer. For a retained matching reserve,
the single-step action must be unused, its exact identity and sequence
must agree, and the original source capacity must remain accounted.

The scanner validates these conditions before persisting ERROR for the
matching original plan, then revalidates and retires only the matching
unused reserve. It publishes a REJECTED move record last, with a
no-dispatch proof bound to the original request, generation, owner, term,
review, VM/host material, observed plan and post-retirement material token.
A newer unrelated plan is never overwritten. Interruption leaves the
original PREPARED/AUTHORIZED journal available for another bounded scan;
no dispatch or replay is issued. The existing REJECTED readback shape
is retained; AUTHORIZED rejection now follows this reconciliation path.

This path does not settle DISPATCHING, DISPATCHED or UNKNOWN attempts, or
infer no-dispatch from an absent original cluster plan, changed VM material,
ambiguous canonical writes, a conflicting History or incomplete accounting.
Those cases remain fail-closed and require their applicable authoritative
reconciliation. The scan batch and inter-item time budget are bounded;
individual native lock/database waits are not given a hard latency bound.
R24 has been reviewed at source/interface level and not compiled, tested,
packaged or deployed.

## R25 separate pre-History authorization and observed API refusal

The original explicit move now progresses PREPARED -> AUTHORIZED ->
DISPATCH_PENDING -> DISPATCHING. DISPATCH_PENDING permits synchronous native
API validation only. The final original VM-locked CPU/network, caller and
placement-exception checks bracket the unchanged material token and re-read
the exact journal before committing DISPATCHING. Only an acknowledged
DISPATCHING transition permits the original API to publish target History.
A nonterminal or unacknowledged journal cannot acquire new dispatch authority.

A synchronous API failure with the original unexercised source observation
can record API_REFUSED. It is not a terminal no-effect receipt. Only the
actual API return boundary, never a generic planner failure, can supply that
observation. The bounded R24 owner scan now handles DISPATCH_PENDING and
API_REFUSED in addition to PREPARED/AUTHORIZED. It requires the original
separately persisted open History, its exact source placement and no pending
driver, a count of zero for *all* higher History sequences, and consistent
source/target membership and source demand. Only then may it fail the exact
matching plan, retire the unused matching reserve and publish REJECTED last.
Other DISPATCHING/UNKNOWN attempts retain custody; a lost acknowledgement
is not evidence of zero effect. Readback does not label a mere source-side
DISPATCHING intent as dispatched. Existing terminal receipt format is retained.

R25 deliberately protects retained evidence against the legacy unrestricted
SQL maintenance APIs. Both one.system.sql and one.system.sqlquery are
refused in a configured OneDRS realm or when durable original custody,
an active action/lease, or unresolved material exists. The latter RPC's
legacy backend call is not guaranteed read-only. Use the supported native
information/readback APIs or independently controlled read-only database
access for managed realms. This is an explicit maintenance compatibility
restriction, not a claim to constrain a privileged administrator with direct
database or filesystem access. Offline generic fsck refuses before its first
fix when custody records, running-quota receipts or nonterminal admission
state exist. Dry inspection remains possible subject to existing checks.
Do not purge or renumber original native History, edit custody records,
or bypass the guard to make a recovery appear successful. A custody-aware
maintenance/migration procedure is required for such data.

The native move-journal and selected real-SQL source fixtures now cover the
new phase transitions, nonterminal API refusal, replay prohibition, source
reconciliation reload boundary and legacy SQL guard. These are test sources
only; no compiler, backend execution or automated qualification was run.
Uniform R25 native writers are required. Earlier writers do not understand
the new intermediate phases. Arbitrary multi-row mutation ambiguity, old
unproven dispatch intent, changed original custody and actual external
authority/runtime/enrollment prerequisites remain fail-closed.

## R26 typed JSON custody and recorded membership recovery

Canonical shared-security JSON now persists through its typed generated-key
LogDB path. The generic SystemDB insert/update writer validates XML and cannot
store this JSON; passing the JSON through that writer prevented initial
enrollment. Original-row and material-intent predicates now cover first
insertion and subsequent custody transitions. Isolated custody writes retain
an exact recovery intent. Existing compound native lifecycle writes retain
their entire material scope and cannot be cleared by a one-row proof.

The operator membership journal also has typed first-insert and exact
previous-body update semantics. A prepared original publication authorizes
only its recorded VMGroup and VM rows, each with an exact intent; both canonical
after-images are read back before the journal is retired or reconciliation is
acknowledged. Lost acknowledgement forces ordered recovery and fresh readback.
Root VM STIME now participates in material identity. Uniform R26 writers and
fresh reviews are required; old unresolved records keep their original custody.

See [R26 source review](onedrs-source-review-r26.md) for the complete defect
list, static verification, regression-source inventory, compatibility boundary
and exact remaining source/external acceptance work. No compiler or tests were
run and no package, runtime configuration or guest was changed in this phase.
