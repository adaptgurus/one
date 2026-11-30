# OneDRS R37 — targeted compilation and regression closure

Parent published native R36:
82b7c01c956ec1ed9a5d5d631d168b19083f66ef.
Parent tree: f7328c4692fdf5461b963af6fcd544c396ae987e.

## Confirmed defects corrected

- The native operator publication serializer emits CDATA. Its exact-write
  persistence boundary incorrectly refused every XML declaration-like
  sequence, including that legitimate serialization. The boundary now
  admits complete CDATA spans, refuses declarations/comments/processing
  instructions outside them, checks bounded root/version/children, and
  parses the proposed XML before installing its exact-write marker.
- Real-source SQLite regressions formerly matched noncanonical bare XML
  state fields. The fixtures now match the actual canonical CDATA encoding
  (including refusal/acknowledgement injection, exact state replacement
  and readback). They retain the actual original custody predicates.
- The existing read-only VirtualMachine::is_resched accessor is const,
  allowing native immutable VM evidence checks to compile without casting
  away const or changing runtime state.

## Executed isolated qualification

The user authorized targeted compilation and source regression execution.
The work ran only in private scratch directories; no package construction,
daemon installation, live database connection, physical provider operation,
guest operation, or replicated Raft qualification was performed.

- R30/R32 Python custody utilities: 16/16 isolated unit tests passed.
- Selected production admission and journal source linked against real
  SystemDB and SQLite: 270 checks passed. The harness uses explicit
  leadership/transport doubles; it is not daemon/consensus qualification.
  Receipt: /root/ls-onedrs-r37-native-check-tdlE1BD0/source-sql/result.json.
  SHA-256: da8117caaa9ed7273d9962dca5c07ed03bcfec3cdb49a360ca97fc5e3c278d24.
- Actual production OneDRSAdmission, LifeCycleActions, LifeCycleStates and
  OneDRSOperatorJournal translation units compiled to private objects.
- All 20 selected native OneDRS, native driver, Plan/PlanManager, VM and
  VMGroup API translation units passed C++17 syntax/type checking.
- The selected contiguous original R27/R31/R36 material/evidence test
  section linked with actual OneDRSMaterial, ObjectXML and NebulaUtil
  source and passed 46/46 checks. This is a targeted pure-validator
  executable, not the entire broader material or daemon test suite.
- Native material test source also passed syntax checking. The focused
  source scan returned no TODO/FIXME/not-implemented marker in the
  selected OneDRS source patterns; this is not an exhaustive logic audit.

## Remaining boundaries

Historical partial multi-row recovery without independent original proof
and incompatible database transformations remain unsupported. Actual
independent outer compute fencing, NAS writer revocation, compatible
libvirt/swtpm runtime qualification and original guest enrollment still
require the corresponding real installation and evidence.
