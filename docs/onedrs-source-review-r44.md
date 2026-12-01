# OneDRS R44 — root-cause review and dynamic security label recovery

The source observation was correctly immutable, but the prepared domain
retained its allocated source sVirt and DAC labels. The live verification
then compared those labels as ordinary enrolled hardware. This could either
reject a legitimate target's newly allocated labels or carry a source
host's allocation into a different host. The host helper also lacked an
explicit SELinux enforcement/context check on the QEMU and swtpm writers.

R44 preserves the exact original captured XML and validates the source's
actual dynamic SELinux/DAC profile. It strips only the allocated label and
imagelabel children from the prepared deployment policy. The two dynamic
drivers and relabel=yes remain mandatory, and static/foreign/duplicate
drivers or per-device overrides are refused. New target allocations are
permitted only under that same exact policy; target live XML, sVirt process
and image MCS category pair, QEMU and swtpm process contexts, DAC and global
SELinux enforcement are checked before acknowledgement/resume. Process
start ticks, executable and command identity bracket the existing loaded
asset checks; the resulting local evidence includes each writer's process
incarnation and context digest. New helper bytes and evidence format
require reviewed new runtime pins. Old unverified receipts must not be
silently adopted. Independent qualification of actual installed SELinux
policy (including per-domain permissive state), NFS file labeling, and
cross-guest disk/device isolation remains necessary.

## Verification

- 11 new security-label/process identity fixture tests and the prior 48
  enrollment/payload tests: 59/59 PASS, no real guest mutation.
  Evidence: /root/ls-onedrs-r44-security-labels-S1RIRswo/tests.log
  SHA256 557fd60c5564a73444ee827f89c0f939aac8340cc22f3499a4cbd4744b635cd8.
- Previously pinned libvirt 12.10.0-rc1 tarball, SHA256
  4dad52bfaecbc5045a72448ee48d4fd5e3ca07fb4793ed9c3a175b0907bf9498,
  supplied the upstream TPM XML fixture and candidate domain RNG. The
  two dynamic security driver policies without allocated labels, explicit
  TPM fsync=yes and backup=no passed candidate schema validation.
- The new read-only label/process identity functions verified 8/8 actual
  DC3 running TPM domains with exactly one QEMU and one swtpm matching
  the domain SELinux context, under global Enforcing. This was a narrow
  live observation, not full runtime asset/mount/guest qualification.
  Evidence: /root/ls-onedrs-r44-runtime-preflight-6mi7RGpa/result.json
  SHA256 955f59d9ca5e90e9503b07467516cce1f434c9eec5b979ab714685e20a89c511.

## Actual fleet RCA

Read-only fleet recheck: all 19 connected Linux systems responded.
All 10 DC/DR compute systems are KVM guests, with no local IPMI and no
exact outer domain UUID match on connected Linux systems. All 62
DC/DR NFS mounts supplied their actual mounted server address; three
distinct addresses were observed, none matching a connected Linux
system's global interface address. Protocols: NFSv4.2 60, NFSv4.1 1,
NFSv3 1; none passed the complete qualified client option profile.
All ten hosts still run libvirt 11.10.0, swtpm 0.8.0, libtpms 0.9.1,
with two of five required TPM capabilities, SELinux Enforcing, no
protected installed shared-security executable and no host catalog.

No external independent controller or NAS credential/enrollment was
established. Private runtime candidate builds remain prequalification.
The fleet needs actual independent controller/NAS authority and verified
compatible installed runtime before original guest enrollment. No RPM,
live service, storage or guest changes were made.
