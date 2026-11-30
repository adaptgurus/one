# OneDRS R33 — recover exact compound boundary acknowledgements

Parent published native R32: 7cb08ac1f83f212e9fe41308fdc4cb9f4d2bfa59.
Parent native tree: 52c4f4740815672b0d6c4cc2f211f34175c91abc.

## Source correction

A failed acknowledgement of the first compound intent or of the
successful terminal compound state could previously leave admission
poisoned even when the original process retained sufficient proof that
no material writer ran, or that every material write had completed.

The native guard now retains exact original and proposed control bytes
before either of these narrow boundary CAS writes. The opening boundary
is eligible only before material dispatch. The closing boundary is
eligible only after the compound owner has acknowledged every canonical
write and readback, with no failed nested scope or unrelated hold.

On later access, the existing replicated ordering barrier must succeed
and the canonical record must match one of the original exact versions.
Only then may the guard establish a new coherent material epoch, with
all previous reserve leases invalidated and any original action retained
as recovery-required. The original caller must reload; no canonical
material or driver dispatch is replayed. A changed record, unresolved
barrier, pending exact write, or loss of the original process evidence
continues to fail closed. Historical compound failures cannot be inferred
from an UPDATING cause or replaced with this local acknowledgement proof.

## Qualification boundary

Regression source covers refused opening/closing CAS, lost
opening/closing acknowledgements, material-write counts, token retirement,
and process restart with the interrupted intent still present.
Manual source and caller review, Python AST validation and git diff
validation were performed. Native compilation, regression execution,
real Raft fault injection, RPM generation, database operations and
deployment were not performed under the source-only scope.

This does not close historical multi-row recovery without original
evidence, incompatible schema transformation, independent compute
fencing, independent NAS writer revocation, actual runtime qualification
or original protected guest enrollment.
