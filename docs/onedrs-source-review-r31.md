# OneDRS R31 — exact source-cleanup terminal retirement

Parent published native R30: 1302947355c9c0e8fa2ce2151af582b9ab3c4d18.
Parent tree: 1c4c8cbc3887e7c29806d2e243952f566c618738.

## Implemented source corrections

- Original source cleanup now checks exact canonical VM and History row
  identities, original source/failed-target sequences, datastore and
  cluster lineage, driver failure receipt, and the absence of later
  History. Source and target host rows must agree with the exact native
  host identity, cluster, membership and original demand.
- The original plan row and its SQL state index must agree. The restored
  source History must retain the original generation, action, nonce and
  cleanup owner. Duplicate and noncanonical identity fields are refused.
- The source-cleanup VM and separately persisted History may differ only
  in the original cleanup-pending flag. This handles the narrow case of
  interrupted two-row marker retirement without treating other partial
  native changes as a successful restoration.
- The actual locked native VM and its History material must agree with
  the canonical pre-write pair. Terminal retirement requires independent
  post-write readback of both cleared flags and equality of all other
  projected material. An ambiguous scope acknowledgement must pass a
  current-term ordered barrier before readback; unrelated uncertainty,
  a different generation, or a changed original identity cannot be
  cleared.
- Exhausted History sequence arithmetic is rejected before source
  cleanup accounting changes.

The regression source exercises the production cleanup marker validator:
coherent original rows, interrupted marker retirement, both retired rows,
missing or duplicate flags, a changed source host, substituted nonce and
changed VM incarnation. The existing verified driver outcome is mandatory;
no physical evidence, guest execution or provider result is inferred.

## Verification and remaining gates

Manual source/interface and caller review, plus git diff validation.
Native compilation, regression execution, fault injection, RPM, deployment,
database operations and external runtime qualification are deferred.

This supports original same-process cold-source restoration retirement
with matching evidence. It is not arbitrary historical multi-row repair,
cross-backend conversion, or authority to replay an unresolved operation
after leader or process changes. Physical fencing, storage writer revocation,
qualified runtime and original guest custody remain external dependencies.
