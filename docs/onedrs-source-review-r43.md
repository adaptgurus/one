# OneDRS R43 — original enrollment publication and scheduler regressions

R43 resolves a local enrollment publication recovery defect. The two-link
crash window previously removed the deterministic original temporary before
validating the bytes, and a missing partner could fall through to new temporary
creation. It now verifies the exact current inode, original named partner,
private mode, enrolled daemon UID, bytes and stable metadata before the
file/directory durability barrier and unlink. A foreign or absent partner,
unrelated hard link, separate leftover temporary, symlink or nonprivate file
is refused without adopting or overwriting current state. The original
single-link incomplete temporary is the only repairable file. No-clobber link
publication and both directory barriers remain required.

The acknowledged enrollment retry and first boot use a common exact canonical
receipt validator. Original VM/profile/history/source boot/state generation
and source observation identity are verified, as are the evidence preimage
and native acknowledgement. An unconsumed acknowledged enrollment requires
current NVRAM and TPM hashes and local writer closure before retry success.
No catalog renewal fabricates an old receipt or relaxes the original boot.

## Executed targeted validation

- 18 new original-state publication and enrollment receipt tests plus 30
  existing payload tests: 48/48 PASS. Real private local filesystem operations
  and injected unlink/fsync failures; receipt inputs are test fixtures, no
  native RPC or actual guest used. Evidence:
  /root/ls-onedrs-r43-enrollment-XOtFZTOE/tests.log
  SHA256 a02794928de24f57bdc2b950224b43c24c8866e014a7ec7c52a25722ef5769f5.
- Actual CBC 2.10.3 (binary SHA256
  7b104a78d8fe8c19ab1be02a10fd9ac8429341cddae132cc74b53980d654896e),
  Python 3.12, installed PuLP 3.3.2 and xsdata 26.2 executed the previously
  authored R26 resource/result/publication boundary tests: 21/21 PASS.
- Expanded targeted scheduler suite initially exposed four stale fixed-move
  fixture errors and two obsolete diagnostic expectations. The fixture now
  uses the real NativeReserveInput type and the current exact fixed-resident
  refusal. Two added regressions prove that enrolled live-pinned residents
  cannot move even under explicitly disabled reserve policy.
- Expanded selected scheduler suite: 219/219 PASS (includes the 21 above).
  Evidence: /root/ls-onedrs-r43-final-scheduler-pTKYQNjx/tests.log
  SHA256 511dad246fcb0950ef8966df8bb134754e324ef3e9f6471e1d3797cc5da6598d.
  Real CBC model execution is distinct from actual native daemon integration,
  replicated Raft, qualified startup and physical guest recovery.

No installed runtime or actual guest state changed. The four external
qualification gates remain open. Neither private filesystem tests nor the
isolated optimizer tests establish real NAS durability, actual independently
controlled fencing or original guest enrollment. Nonrepresentable database
transformations and unproven historical multi-row custody remain explicitly
unsupported. Full source/function and production closure are not certified.
