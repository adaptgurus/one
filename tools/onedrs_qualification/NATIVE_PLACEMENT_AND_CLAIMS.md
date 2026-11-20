# Native placement observation and reviewed VM claims

These APIs extend the native OpenNebula authority. They do not select migration targets in the control plane or establish physical resilience certification.

## Placement compliance

`one.cluster.onedrscompliance(session, cluster_id)` requires native cluster ADMIN permission and performs no writes. Support is advertised independently of checked migration v4:

```xml
<ONE_DRS_COMPLIANCE_CAPABILITIES>
  <VERSION>1</VERSION>
  <SCOPE>NATIVE_VMGROUP_CURRENT_PLACEMENT</SCOPE>
  <HEALING>NATIVE_CHECKED_GENERATE_REVIEW_APPLY</HEALING>
</ONE_DRS_COMPLIANCE_CAPABILITIES>
```

The report is specified by `share/doc/xsd/onedrs_compliance.xsd`. It binds the native cluster policy, group definitions, membership, current history, owner, host labels and pending native identities to a read-only material snapshot. It reports `COMPLIANT`, `VIOLATING` or `UNKNOWN`. Unresolved work, inconsistent membership, unavailable owners, foreign-cluster dependencies, invalid labels, bounded-resource limits or concurrent material mutation cannot become a healthy empty report. Limits are 4096 resident or reverse-inventory VMs, 256 groups, 512 members per group, 4096 inspected members, 32 MiB scanned material and 8 MiB serialized report. Role names and failure-domain labels reject ASCII controls; role names are not normalized. Failure-domain labels use the same outer-whitespace trim and precedence as the native optimizer.

Healing uses the existing checked native GENERATE, review and APPLY flow. The observer never returns a proposed target or directly migrates a VM. A compliant report certifies only the stated native group-placement scope; it does not prove host fencing, N+K resilience, physical failure-domain independence or application health.

## Reviewed maintenance request

```text
one.vm.reschedchecked(session, vid, expected_native_sha,
    source_host, source_cluster, datastore, history_sequence, nonce, reason)
```

Read `OPERATOR_SHA256` and the exact VM placement from the same `one.vm.onedrsoperatorinfo` response. Require `OPERATOR_RESCHED_CAS=NATIVE_DISABLED_SOURCE_VM_MATERIAL_CAS_V1`; legacy absence is unsupported.

The native VM lock binds current authorization, material SHA and exact settled ACTIVE/RUNNING source history to the request. A source Host lock retains its DISABLED state and cluster through the VM write. The VM must have RESCHED=0, no placement/driver/cleanup work, no native lock, and no pinning, NUMA or PCI passthrough. The current owner must exist and be enabled; a native OneDRS block is honored. Ordinary automatic requirements are recalculated. One persisted VM row sets RESCHED and the `USER_TEMPLATE/ONEDRS_OPERATOR_REQUEST` nonce, `ACTION=VM_RESCHED` and reason. Only a successful write triggers the existing native placement engine. There is no target input. An accepted request is queued work, not completed evacuation; completion requires exact subsequent native history, driver and host-accounting readback.

## Reviewed adoption of an unclaimed VM

Configure a unique, canonical lowercase nonzero UUID in `ONE_DRS_INSTALLATION_UUID` in `oned.conf`, identically on all members of one native installation. Missing, malformed or nil configuration refuses adoption. `one.vm.onedrsoperatorinfo` advertises `OPERATOR_ADOPT_CAS=NATIVE_UNOWNED_VM_MATERIAL_CAS_V1` and publishes `OPERATOR_ADOPT_REALM_UUID` only for a valid configured realm.

```text
one.vm.onedrsadoptchecked(session, vid, expected_native_sha,
    expected_uid, expected_gid, expected_os_uuid, expected_deploy_id,
    source_host, source_cluster, datastore, history_sequence,
    resource_id, tenant_hash, environment, realm_uuid, grant_sha256,
    nonce, reason)
```

There are exactly 18 parameters including the session. VM ID, source IDs and history sequence are nonnegative. Expected UID/GID are positive, preserving the reviewed nonprivileged native owner; that owner must be enabled and belong to the existing group. The VM must be settled ACTIVE/RUNNING, have open current history, RESCHED=0 and no native lock or pending placement/driver/cleanup work. OS UUID is `TEMPLATE/OS/UUID`; DEPLOY_ID is the opaque top-level driver identity. Both must match exactly. The native material SHA also binds CPU, disks, scheduling restrictions and the complete native/user template projection. Source-host cluster identity is locked through the claim.

Resource ID and environment match `[A-Za-z0-9][A-Za-z0-9_.:-]{0,127}`. Tenant hash is 16 lowercase hexadecimal characters. OS and realm UUIDs use canonical lowercase nonzero UUID form, and the realm must match startup configuration. Grant SHA, base SHA and request nonce are 64 lowercase hexadecimal characters. DEPLOY_ID is 1–256 ASCII printable bytes (spaces preserved); reasons are nonempty and bounded to 2048 bytes. The control plane is responsible for validating the protected grant; native code binds its digest and exact realm to the atomic claim and does not independently attest external grant issuance.

Any existing `LAYERSENTRY_*` element anywhere under the native or user template refuses adoption, including empty, repeated and vector-shaped values. A single VM-row write appends:

- `LAYERSENTRY_RESOURCE_ID`, `LAYERSENTRY_TENANT_HASH`, `LAYERSENTRY_ENVIRONMENT`
- `LAYERSENTRY_AUTONOMY_RESOURCE_CLASS=NORMAL_VM`
- `LAYERSENTRY_QGA_REQUIRED=NO`, `LAYERSENTRY_WORKLOAD_AGENT_REQUIRED=NO`
- `LAYERSENTRY_ADOPTION_REALM_UUID`, `LAYERSENTRY_ADOPTION_GRANT_SHA256`
- `LAYERSENTRY_ADOPTION_BASE_SHA256`, `LAYERSENTRY_ADOPTION_NONCE`
- the generic operator nonce/reason receipt with `ACTION=VM_ADOPT`

Adoption-specific fields survive subsequent checked block, membership or maintenance receipts. Adoption never changes UID/GID, power, disks, networking or RESCHED and never triggers a scheduler action. This metadata claim does not assert workload-agent or QGA readiness. Stale material, previous claims, concurrent requests, unconfigured realms and failed persistence are refused; uncertain results require native readback before any retry.

## Qualification boundary

Private native daemon suites use loopback-only namespaces and inert hypervisor drivers. They exercise the actual daemon, persisted native state and production CBC placement/optimization entrypoints. They do not certify real guest migration, application continuity, fencing, K2 reserve behavior or physical failure domains. The signed lab pair must still pass those gates in the owned realm. Hard-fenced recovery remains explicitly limited to BIOS guests without TPM or RAW security-state requirements; durable TPM/NVRAM recovery is unsupported and refused.
