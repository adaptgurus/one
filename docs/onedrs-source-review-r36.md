# OneDRS R36 — exact original-source capacity restoration

Parent native source R33:
37bc6bf032857cb9ef6edd9035e505fa44dc6a28.
Parent native tree: a71c8daf2ade78bb47228491a8ca8ecff762085f.

## Implemented source corrections

- HostPool's explicit restore-source entry now receives the already locked
  original VM and the exact capacity demand. A generic positive demand
  request cannot acquire source restoration through a cleanup Context.
- Only an original pre-dispatch cancellation with its durable cancellation
  marker and no driver ticket, or the original acknowledged running
  cold-transfer failure with closed failed-target History, is eligible.
  Ordinary explicitly unprotected cancellation remains a separate path.
- A protected restoration requires the current canonical admission record,
  exact original action/plan identity, invalid original lease, matching
  source and target sequences, original CPU/RAM demand, current process
  and leader term, and no unrelated unresolved material or pending exact
  acknowledgement. A stale or replacement action cannot authorize it.
- The original VM incarnation, deployment identifier, current material
  and both independently persisted History rows must agree with the
  locked VM. The embedded VM History may lag only forward cancellation
  markers (including original shared no-driver cancellation) or the
  newly closed original History end time. No arbitrary field is ignored.
- No higher History row may exist. Both host accounting rows must match
  exact source/target identity and cluster, target VM membership must be
  absent, and a preexisting source membership is recognized idempotently
  only if its canonical accounted CPU/RAM is sufficient. Running cold
  restoration additionally requires the original source to be monitored.
- Migration cancellation rejects exhausted History sequence arithmetic
  before modifying host accounting. No new placement or driver dispatch
  is granted by an original accounting rollback.

The pure production evidence validators are exercised by additional
regression source covering zero start time before dispatch, wrong source
sequence/target cluster, forward versus reversed cancellation markers,
changed VM demand/incarnation/deployment identity, and independent
History close publication.

## Qualification boundary

Manual source/interface and call-site review and git diff validation only.
No compilation, regression execution, database repair, RPM, deployment
or live VM/host mutation was performed. The source is not an arbitrary
historical repair mechanism; missing original evidence, incompatible
schemas, actual external fencing and storage authority, qualified
libvirt/swtpm runtime and original guest enrollment remain unresolved.
