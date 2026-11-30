# OneDRS R28 — database maintenance custody refusal

Parent native published R27: 59ba549930f1e88a7bd87b0885e766aba0591a0e.
Parent native tree: 6ae1ad57e141ce2e463ef924609a0a406de291e0.

## Source corrections

- FSCK previously raised a generic exception before the first repair when
  original custody existed. Its CLI treated the refusal as a failed repair
  and automatically forced backup restoration. A typed custody refusal now
  prevents that restoration path. Preflight runs before backup and again
  inside the actual repair method. Read-only dry FSCK remains available.
- The common database backend now guards generic upgrade, patch, SQLite-to-
  MySQL conversion (source and destination), and existing-target restoration.
  Force does not authorize destruction of original custody. Unknown admission
  format, unresolved action/cleanup, exact-write intent, quota receipt marker,
  or unavailable custody read refuses the operation.
- Legacy arbitrary live SQL now checks both user and group quota receipt
  tables, in addition to existing realm, material and journal restrictions.
  Missing/unreadable live quota tables are not evidence of absence.
- Added isolated Ruby custody regression source and extended the real-SQL
  native fixture source with standalone user/group quota receipt cases.

## Boundary

This is a conservative refusal implementation, not a historical custody
migration or original multi-row reconstruction tool. It assumes authorized
database schema visibility and the existing stopped-daemon requirement for
offline operations. It does not confer exclusive control over external SQL
clients, prove an incoming backup's historical authority, or authorize
overwriting existing original receipts. Direct restoration into a genuinely
empty destination remains a generic restore, not native custody recovery.
Original evidence must be retained and independently reconciled; no fabricated
proof, arbitrary nonce reset, or replay is introduced.

Ruby syntax checks for all four changed/added Ruby files and git diff
validation passed. C++ compilation, fixture execution, SQL fault injection,
live repair/upgrade/restore/conversion, deployment and physical qualification
were not run under the source-only instruction.
