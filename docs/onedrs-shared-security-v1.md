# OneDRS continuous shared security state, version 1

## Delivery boundary

R17 implements native enrollment, replicated writer custody, a root host
authority, deployment and shutdown integration, and original-attempt recovery
for a fixed KVM guest whose current disks, raw UEFI variable store and TPM 2.0
state reside on independently fenced synchronous NFSv4.1 storage.

This source increment is unbuilt and unqualified. No runtime operation, RPM
build, automated test or deployment was performed during its development.
It does **not** close the complete OneDRS module acceptance criteria. The
remaining native/platform protocol work is described under **Unsettled
recovery targets** below. Existing R15/R16 physical hold and VMGroup custody
remain mandatory.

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

Attempts progress through STARTING, RUNNING, STOPPED or EXCLUDED. Prior attempts
are retained. A target that has not reached observed RUNNING retains its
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
| `BEGIN` | Persist the original pending native DEPLOY writer before physical creation |
| `AUTHORIZE` | Recheck the current native request/lease and every unresolved writer's fresh fence |
| `RUNNING` | Acknowledge the actual original runtime after verified resume |
| `OBSERVE_RUNNING` | Record actual original runtime after an uncertain reply or native restart; grants no new start authority |
| `STOPPED` | Acknowledge original local process/file closure and current-state fsync |

The native renderer emits only the protected original domain. Its namespace
marker routes KVM deployment directly to the root helper before ordinary disk
resolution, NVRAM initialization, TPM backup restoration or virsh creation.
Shared-state cold transfer issues no disk move or context rebuild: target
storage is the same current graph and is independently checked before creation.

The host helper writes INTENT, CREATE_ATTEMPTED, PAUSED_VERIFIED,
RESUME_ATTEMPTED and RUNNING to its fsynced local journal. Creation is paused.
Actual XML, devices, firmware, process assets, daemon identities, TPM command
options and mount namespaces are verified before native reauthorization and
the original resume. Lost responses are reconciled against this token and
actual state. A create or resume with an uncertain outcome is not replayed.

Normal shutdown and force-stop acknowledge shared writer closure after actual
process exit. They do not create a legacy TPM backup for the enrolled domain.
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

Running enrolled residents are separately pinned for live optimization. Their
qualified cold destinations remain in failure-reserve calculations. Both the
optimizer and independent serialized-outcome verifier enforce the pin, and
native APIs/driver entry points enforce it again. VMGroup constraints remain
native placement authority.

## Unsettled recovery targets: remaining source work

The existing platform `CaptureInventory` rejects driver-pending VMs and a VM
appearing in both source and provisional target host commitments. The C3 issuer,
physical hold acquisition and native `exact_affected` registration require
settled UNKNOWN histories. Native refresh additionally rejects an open source
predecessor. These restrictions remain unchanged in R17.

Consequently, an original source hold cannot yet be renewed through every
in-flight recovery state, and a target lost before native settlement cannot
yet be automatically fenced, reconciled and handed to another target by this
protocol. Durable physical holds and original writer journals are retained;
the module refuses new execution. This is an **unresolved source integration
gap**, not a completed feature or an external infrastructure qualification.

Remaining implementation must carry exact original/pending writer identities
and both host commitments in a separate fencing inventory, retain original
signed source membership through in-flight refresh, and atomically reconcile
the excluded target's original driver/history/capacity state before a new
native recovery plan. It must preserve the current admission inventory's strict
checks and prove every ancestor hold; removing DriverPending/previous-history
guards globally is not an acceptable implementation.

## Installation and qualification boundary

System installation copies the root entry point into `/usr/libexec`, enforces
root ownership and mode 0755, and excludes it from writable remotes. Even a
development symlink installation copies this entry point. Custom ONE_LOCATION
trees do not install a sudo entry point. The node sudo policy permits only
`boot` and `observe-stopped-uuid`; enrollment, secret capture, abort and explicit
recovery observations require an administrator. The RPM/node package must carry
Python/libvirt bindings and the independently qualified libvirt/swtpm versions.
No RPM was built and no package dependencies were installed here.

Independent outer compute control, whole writable-storage fencing, identity
anti-spoofing, exact quorum/survivor observations, daemon/config custody and
current source enrollment must be established for the actual infrastructure.
The observed nested lab hosts, general-purpose subnet NFS export and existing
runtime do not provide those qualifications. The code must not be enabled with
invented receipts or by relaxing the refusal paths.
