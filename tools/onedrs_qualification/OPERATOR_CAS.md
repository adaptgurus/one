# Native OneDRS operator conditional API

This source slice adds native conditional VMGroup and reasoned VM-block operations. It does not add a placement database or scheduler. Existing native API signatures remain unchanged. Actual daemon RPC, persistence interruption, native ACL and populated-role qualification remain required before deployment; linked component tests do not establish these claims.

## Contract

The authenticated `one.vmgroup.operatorcapabilities(session)` response is `ONE_DRS_OPERATOR_CAPABILITIES`, version 2, with these exact values:

- GROUP: NATIVE_LOCKED_SNAPSHOT_CAS
- MEMBERSHIP: NATIVE_VM_GROUP_CAS
- MEMBERSHIP_RECOVERY: NATIVE_RECORDED_DELTA_CAS
- BLOCK: NATIVE_VM_SNAPSHOT_CAS_REASON
- CREATE: NATIVE_ALLOCATE_NONCE

`one.vmgroup.operatorinfo(session,id)` returns canonical VM_GROUP plus OPERATOR_SHA256 (native SHA-256 of its unextended XML), OPERATOR_CAS=NATIVE_LOCKED_SNAPSHOT_CAS_V1, and an optional native OPERATOR_PUBLICATION record. These added fields are not persisted in the group template.

`one.vm.onedrsoperatorinfo(session,id)` returns canonical VM plus OPERATOR_SHA256 from the existing native VM material projection and OPERATOR_CAS=NATIVE_VM_MATERIAL_CAS_V1. The projection deliberately excludes ordinary nonmaterial telemetry; current unresolved driver/capacity/placement state is independently refused before changes.

All mutation nonce arguments are lowercase 64-hex values. Reasons are nonempty, trimmed and at most 2048 bytes. Role and group templates use a bounded closed XML shape, validated before the legacy parser can collapse duplicate vector keys. VM IDs, role IDs, membership lists, permissions, receipts and arbitrary template fields cannot be injected through this shape.

| Method after one. | Arguments after authenticated session |
| --- | --- |
| vmgroup.allocatechecked | template, nonce, reason |
| vmgroup.updatechecked | group_id, group_sha, policy_template, nonce, reason |
| vmgroup.deletechecked | group_id, group_sha, nonce, reason |
| vmgroup.roleaddchecked | group_id, group_sha, role_template, nonce, reason |
| vmgroup.roleupdatechecked | group_id, group_sha, role_id, role_template, nonce, reason |
| vmgroup.roledeletechecked | group_id, group_sha, role_id, nonce, reason |
| vm.vmgroupaddchecked | vm_id, vm_sha, group_id, group_sha, role, nonce, reason |
| vm.vmgroupdelchecked | vm_id, vm_sha, group_id, group_sha, nonce, reason |
| vm.onedrsblockchecked | vm_id, vm_sha, blocked_bool, nonce, reason |
| vm.vmgroupreconcilechecked | vm_id, vm_sha, group_id, group_sha, original_action, original_nonce, new_nonce, reason |

Create uses the native UNIQUE(name,uid) boundary. It never chooses a new name or retries an ambiguous allocation. Other operations compare exact native hashes under the existing object locks and recheck current native authorization. Native populated-role/policy restrictions, peer consistency, host affinity and anti-affinity remain authoritative. Group deletion explicitly refuses any assigned VM.

## Membership publication

The lock order is native VM, native VMGroup, operator publication mutex, material MutationScope. No new native object lock or ACL lookup is acquired beneath the material scope. Fresh canonical verification uses get_ro/DB reads.

Membership has two canonical rows. Before either is written, the daemon durably records the original actor UID and group-authority fingerprint, original nonce/action/reason/role, VM and group IDs, and exact pre/post SHA-256 values in one bounded native SystemDB record. Active entries cannot be overwritten by another operation for the same VM or group. The limit is 256 entries; only completed reconciliation receipts may be evicted.

The original operation publishes the group and then VM, checks every persistence result, and removes the journal entry only after both rows are acknowledged. A failed or ambiguous write produces no success. Forward/reverse inconsistency remains excluded by the native placement guard. New checked operator changes for either affected object refuse an active publication.

A separate, manually reviewed reconcile request binds both current hashes and the original action/nonce. It accepts only the exact recorded pre/post hashes, the same native actor authority, current ACLs, settled placement and valid other-member state. It reconstructs and verifies the exact recorded post-state, writes only missing rows, verifies fresh canonical readback and records the distinct reconciliation acknowledgement. It never replays an uncertain original RPC or turns a different resource state into the original approved mutation.

Reconciliation creates no plan Context and does not bypass native material interception. It may finish the proven missing ordinary row when reserve metadata is UNKNOWN, but it cannot restore a reserve lease or publish protected placement success. The UI must describe this as membership repair and retain the requirement for fresh native reserve qualification.

Changed resources, changed authority, unavailable/corrupt journals and unrelated pending transitions remain refused. Legacy/admin edits may make the recorded hashes stale; no blanket retirement or automatic repair of such changed state is exposed in this slice. A future metadata-only abandonment would need separate approval, current hashes and authorization, complete current native consistency, no unresolved placement, and an explicitly unknown/abandoned original outcome.

## Validation boundary

`native_operator_journal_test.cc` links the actual journal and XML validator against native libraries. It covers malformed XML, duplicate role keys, field injection, namespaces/DTD, host-ID bounds, journal roundtrip, duplicate nonce exclusion, competing publication exclusion, unavailable/ambiguous writes, durable readback and explicit acknowledgement. Its in-memory storage callback is a component fixture, not an actual database fault test.

The wrapper translation units pass the native C++ syntax check. Complete vendor builds and actual authenticated RPC cases, including both sides of the group/VM write boundary, must be run on an isolated owned daemon before this feature is qualified. No original lab service or workload was changed by this source work.
