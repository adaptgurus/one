# OneDRS source review R27 — canonical terminal evidence

R26 native local tree: 2cd60cee873c5a23edd5980c7aa88c5226c0054a.
The authorized native GitHub branch was independently fetched before editing
and matched that tree and its recorded published commit.

## Resolved source defects

- An unresolved DISPATCHING/DISPATCHED/UNKNOWN record could be reported as
  successfully settled from a DONE plan and a running target without
  independently checking the persisted plan index, source and target History
  rows or host capacity membership. The same incomplete predicate was used
  by preflight. R27 routes preflight, readback, plan replacement and durable
  journal settlement through one canonical terminal evidence verifier.
- The verifier is read-only, runs under the existing recursive native
  material guard, requires the exact opening and closing token, independently
  reads persisted plan, VM, History and host rows, and checks their material
  and lineage. Source membership must be absent, target membership unique
  and original capacity accounted. Missing/third-version rows, higher
  sequences, changed adopted ownership, open predecessor or closed target,
  invalid numbers and duplicate membership refuse new settlement.
- Signed integer overflow at the upper History sequence bound is avoided:
  target lineage compares in widened arithmetic and new preflight refuses
  an exhausted cursor. Existing journal records are not deleted or rewritten.

## Verification and qualification boundary

Manual source/interface/lock-order review and git diff validation only.
Regression source for canonical history and host row validation is added to
native_material_projection_test.cc. The code-only instruction defers C++
compilation, fixture execution, SQL/leader fault injection, optimizer execution,
RPM, deployment, live migration and physical qualification. No new pass is
asserted for those activities.

The material guard does not create physical fencing or guest evidence. The
same source/native host membership proof is not a substitute for actual
power-path or storage-writer exclusion. Unknown records without canonical
terminal evidence remain held. This increment does not implement a universal
multi-row uncertainty repair or historical custody conversion. Existing
external controller, storage, runtime and original guest enrollment
dependencies and the R26 source-review limitations remain in effect.
