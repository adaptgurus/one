# OneDRS R29 — monotonic compound material uncertainty

Parent native published R28: 9abbf226bb8247a1d9c7c2c579b2c0c2ac4aceec.
Parent native tree: c8a2a603c7593a7538e558a3a0ea96a17373c494.

## Implemented source corrections

- A failed nested material scope no longer permits a later nested scope to
  report ready or issue another canonical mutation. Failure propagates through
  all ancestors. Invalid or unavailable canonical projections are refused
  before the write, rather than being treated as writable material.
- Compound material intent publication and terminal acknowledgement now compare
  the exact original state bytes. Every change of the retained intent is
  durably recorded before the next row. An intervening or unacknowledged state
  cannot be overwritten with a successful terminal epoch.
- An unresolved material state's legacy health/accounting fallback may mutate
  only after a same-term exact-CAS UNKNOWN marker is durably acknowledged.
  Only an exact typed resource of the original cleanup context can retain
  prior OWNED classification; an unrelated or raw write escalates to UNRELATED,
  invalidates any reserve and prohibits cleanup-based automatic clearance.
  No new placement or driver authority is created. An exact-write marker or
  unavailable control acknowledgement still forbids the fallback.
- Explicit force invalidation synchronizes the successful new state with its
  compound owner. Failed invalidation no longer grants forced demand. An
  unrelated invalidation of a nonstable state cannot leave it classified OWNED.
- The recognized raw SQL table identifier is normalized before the existing
  typed-plan-table protection check, preventing mixed-case names from
  circumventing that check.

## Qualification boundary

The native source-SQL regression fixture has cases for a later nested write
after compound failure, rejected fallback-marker persistence, durable unrelated
uncertainty across restart, explicit same-scope invalidation, terminal CAS
intervening intent and uppercase raw plan-table refusal. Python AST and git
diff checks passed; C++ compilation and regression execution were not run.

This increment prevents new ambiguous writes from hiding unrelated evidence.
It does not infer which rows of a previously ambiguous historical transaction
committed, repair original host/VM/quota evidence, bypass custody checks, or
establish physical exclusion. Historical reconstruction without independent
original evidence, custody-aware migration and the existing external fencing,
storage, runtime and guest enrollment dependencies remain open.
