# OneDRS R41 — protected runtime payload closure

R41 completes the unfinished R40 source packaging changes. It freezes both
scheduler-root context modules, both system-layout OneDRS host executables,
and all three correlated KVM lifecycle drivers. The packager derives allowed
library changes and the lifecycle driver digests from the reviewed immutable
source tree rather than obsolete historical single-file constants.

Protected helpers are required to be regular single-link executables with
root:root RPM metadata, mode 0755 and full verification. Symlink ancestry,
package-owned writable/non-root parent directories, unexpected remotes aliases,
missing files, source mode drift and content drift are refused. The two
scheduler-root context modules use the existing reviewed oneadmin module
ownership. Unknown top-level runtime modules still require explicit mapping.

## Executed evidence

- 30/30 private Python manifest and package-overlay regression tests passed.
- Exact R38 functional source tree staged 117 payload files. All 117
  independently verified against the source bytes; zero differences.
- Evidence directory: /root/ls-onedrs-r41-final-source-TWsWYiTz
- Regression log SHA256:
  6406b959b011cc3de61eb5ed9e18dfe4852cb70b142a0cf7d18027c5e8466022
- Verification receipt SHA256:
  dfb94dc321e84ff892dccb6cc88a8433dc660e0c3122c60f8e0bcaf259a452c8
- Staged manifest SHA256:
  d8799a853ecba1356c063a62b509e9bba44e4373c0f6083ad55405c22d6506b7

No RPM was built or installed by these tests. The matched server/library
packaging recipe does not establish node package installation, actual node
sudo policy, SELinux labels, independent runtime qualification or original
guest enrollment. Independently verify the system-owned parent directories
and actual protected host helper/policy on each qualified compute node.

The pinned libvirt 12.10.0-rc1 private build completed on DC1, with QEMU,
remote, network, storage, secret, node-device and SELinux support. Both
daemon artifacts report 12.10.0; linkage and four upstream schema/QEMU/secret
unit-test programs pass. These are prequalification results for a release
candidate and selected private build profile, not production deployment.
Independent compute fencing, NAS writer exclusion and original guest
enrollment remain mandatory and unproven.
