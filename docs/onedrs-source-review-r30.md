# OneDRS R30 — pinned offline native SQLite custody staging

Parent published native R29: fe2db92a0fddc07d7e6177bcf9d75c3e736118f6.
Parent tree: 83026147eabdf59689463a8d8c41381415957e38.

## Implemented supported maintenance profile

The new native_custody_stage.py utility stages or independently verifies
an exact pinned offline SQLite snapshot. This is a same-engine,
evidence-preserving staging procedure, not an in-place database repair.

- Source must be a regular private single-link file in an owned 0700
  directory with trusted no-follow ancestors. Its expected SHA-256 must
  have been independently approved. WAL, SHM and rollback-journal
  sidecars are refused; the source must already be independently offline.
- Source inode, size, metadata, digest and directory identity are checked
  across inspection and copying. SQLite is opened read-only/immutable
  through the already opened descriptor for integrity, native table
  presence and 7.x schema version checks.
- Copy uses exclusive private temporary-file creation, bounded streaming,
  exact byte verification and fsync. The independently checked stage is
  published with Linux renameat2(RENAME_NOREPLACE), never replacement.
- Destination must be a separate private directory named
  onedrs-custody-stage-* with a .stage.sqlite filename. Existing destinations
  are never overwritten. A later verify operation independently checks
  original and staged files against the same source pin.
- No raw custody data or secrets are printed. Receipt carries file hash,
  size, version/table counts and explicitly false activation, physical
  qualification and schema conversion flags.

Example invocation (only after independent offline preparation and approval):

    python3 tools/onedrs_qualification/native_custody_stage.py stage \
      --source /private/original/snapshot.db \
      --source-sha256 APPROVED_64_HEX_SHA256 \
      --stage /private/onedrs-custody-stage-review/copy.stage.sqlite

Use the same arguments with verify instead of stage to review an existing
stage. The approved hash must be obtained from independent original
custody, not generated from an unknown or substituted copy.

## Boundaries

The byte pin preserves all native database contents, including historical
XML/JSON, original nonce receipts, admission uncertainty, quotas, SQL
indexes and Raft data. Table presence and integrity checks do not qualify
the schema or runtime. The utility does not independently establish
whether a source writer has stopped; this is an operator-supplied
prerequisite. It never starts a database, changes daemon configuration,
restores or activates a VM, or grants fencing authority.

A failed or interrupted publication returns no success receipt. A
published candidate must be independently verified before any later use;
private abandoned temp artifacts are not installation authority. Generic
historical migration/restore, especially SQLite-to-MariaDB conversion,
requires exact schema and representation contracts and remains blocked.
No older admission format or historical multi-row ambiguity is rewritten.

## Verification

Python AST parsing and git diff validation performed. Regression source
covers exact copy, independent verify, refusal of overwrite, bad pin,
sidecars, symlinks, hardlinks, missing tables, changed stage, separate
directory and unrelated temp collision. Regression execution, native
compilation, actual database staging or conversion, deployment and
runtime qualification were not performed under the source-only directive.
