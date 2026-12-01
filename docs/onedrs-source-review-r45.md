# R45 — separate ordinary DRS from abrupt host-failure recovery

Root cause: the explicit checked move collector invoked the crash-only
fenced recovery security predicate for a stable RUNNING source. That
incorrectly refused ordinary unenrolled UEFI, Secure Boot and TPM VMs.
Ordinary managed movement can use the existing native lifecycle; it must
not pretend that a failed source remains healthy or that a protected
continuous-state guest has relinquished its original custody.

R45 removes the crash-only gate from the explicit managed move collector,
and uses the common native VirtualMachine::checked_migration_supported
predicate. That predicate includes the existing shared-security MIGRATE
action guard, read-only exact monitored source and destination host
snapshots, source membership and absence of duplicate target accounting.
An invalid or unreadable original custody record still refuses. The
ordinary protected-plan preflight and unchecked native plan action API
path for stable RUNNING VMs now use the same predicate. Checked plan/API
callers already consume it. No separate scheduler or placement authority
is introduced. Existing native enforced UNKNOWN recovery still consumes
security_supported and known_source, and the underlying fenced recovery
and shared-security implementation is not weakened. This changes
OneDRS-managed movement, not all legacy administrative migration APIs.

Specific hardware dependencies are not whole-module prerequisites:
the generic independent provider protocol accepts any qualified conforming
authority. The existing Redfish/PDU and dedicated Linux NFS providers
are concrete supported implementations, not universally required.
No new outer-hypervisor or NAS-vendor adapter was implemented. Actual
independent exclusion and the original security-state preservation
requirements remain essential to the corresponding abrupt-failure
recovery capability. Native managed live/cold migration compatibility
and exact guest-state preservation still need actual runtime qualification;
this source increment does not establish successful VM migration.

## Executed validation

- Four actual changed native production translation units compiled with
  C++17, SQLITE_DB and native headers. Objects in
  /root/ls-onedrs-r45-final-compile-riVUvZGV:
  OneDRSMove.o e116ea7a197a6c37a94b5f1d06bc9cf5d31300dac71013c4d5d0f7ee811608fe
  PlanManager.o 84612ba25dbc023bae80f7269f3a3f64e7647e9cf025f35b3ffeef485824f837
  VirtualMachine.o 1135b17b039f9df4893ca6fd123db3ff56e83162b563bd9a2773b88d1c95061f
  VirtualMachineAPI.o 367baef8432ab2fda5fc1e21812f6a7e05e3bff942343beca72f0e4e618d24b7
- Exact production checked-migration, existing shared-state action guard
  and driver crash-only security function bodies compiled/executed with
  explicit native VM/pool/SystemDB and catalog fixtures: 37/37 checks and
  6 source call-site assertions passed. Evidence:
  /root/ls-onedrs-r45-managed-regression-nFZYqusv/result/result.json
  SHA256 7c1ec1096c027101a42d4875b2f27927af040b77ffb426138f490c1a82f08914.
- Selected actual CBC scheduler regression suite: 219/219 PASS. Existing
  enrollment/security-label/payload suite: 59/59 PASS.
  /root/ls-onedrs-r45-final-regressions-hTEwwnR8/scheduler.log
  SHA256 2362b40ccd128e03f3ffed79aac6820471bce7ae36b0e080c743925c0ffe93b8.
  /root/ls-onedrs-r45-final-regressions-hTEwwnR8/custody.log
  SHA256 32d53605aeb229238d400b8704241c8da8d7f9156f214714e945d014a57bd9f7.

No full daemon link, live workload operation, RPM install, fencing,
NAS write or guest enrollment performed. No claim of complete source
audit or full release qualification. R44 actual infrastructure evidence
remains applicable only to its specific advanced recovery profile and
actual lab capabilities, not the ordinary managed migration predicate.
