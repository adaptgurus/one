# OneDRS R32 — exact logical offline SQLite-to-MariaDB custody staging

Parent published native R31: 9cbe39ae01fbc47b5dbbe6d2ac0d8d925d3e4dc9.
Parent native tree: 813b152ba390870209ddce08bc682b632daf18e3.

## Supported source profile

The new native_mariadb_custody_stage.py utility supports exact logical
data transfer into an independently prepared empty MariaDB staging schema.
It does not run DDL or replace an existing database, and it does not use
the generic destructive sqlite2mysql maintenance path.

- Source is an independently closed, byte-pinned SQLite snapshot using
  R30 private-file custody and integrity checks. Its exact bytes are
  reverified before target commit and after target verification.
- Destination must be a dedicated local MariaDB server with no other
  application schema, disabled network listener, binary log, Galera,
  replicas and event scheduler. Direct global staging administrator
  metadata visibility is required; absence of hidden objects is not
  inferred from a restricted account. External exclusive offline
  authority is an operator prerequisite, not a claim made by the tool.
- A dedicated onedrs_custody_stage_* database with independently reviewed
  server/socket/account and schema SHA-256 pins is required. All target
  objects must be transactional InnoDB tables, with no triggers, views,
  routines, events, foreign keys or generated/auto-updated columns.
  Source and target logical table and column layouts must agree exactly.
- Only INSERT into an empty target is supported. Original values are
  parameterized and hashed by typed, length-framed row material. The
  multiset digest preserves duplicate rows and distinguishes NULL,
  text, binary, integer and floating-point values. Warnings, lossy
  representation, unsupported types or altered rows abort the transaction.
- All rows are compared in the staging transaction, then independently
  reread in a fresh consistent read-only transaction after commit.
  Uncertain commit produces no receipt; verify is a separate operation.
  Existing targets are never overwritten, and no replay is inferred.
- Receipt includes only pins and aggregate counts/digests. Passwords
  are prompted locally, and native record bodies and raw database
  errors are not printed.

## Operator contract and limitations

Prepare the dedicated isolated MariaDB instance and compatible empty schema
independently. Use describe to obtain server and schema fingerprints;
review the complete DDL and source custody independently before approving
those fingerprints. Stage requires explicit confirmation of isolation,
the reviewed server and schema hashes, the original SQLite file and its
independently approved SHA-256. Verify uses the same pins against a retained
candidate. PyMySQL is a required runtime dependency of this utility.

This is a restrictive same-logical-schema transfer profile. It does not
translate schemas, rewrite original nonce/History/custody data, normalize
unsigned sentinel values, or claim that every native SQLite database is
representable by MariaDB. Non-representable databases remain held until
an exact reviewed translation contract exists. SQLite engine-specific
statistics are not logical application tables; the original file remains
unchanged. There is a one-million-row-per-table and 32-MiB-cell bound.
No production activation, restore, physical recovery or runtime authority
is conferred by a matching row manifest.

## Verification

Python AST parsing and git diff checks; authored source regressions for
typed equality, duplicates, table/column mismatch, unsupported source
objects and autoincrement custody, nonempty-target refusal and altered
target evidence. No Python regression execution, MariaDB connection,
database transfer, native compilation, RPM, deployment or runtime
qualification was performed under the source-only directive.
