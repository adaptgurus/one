# Native optimizer decision evidence

Ordinary `SchedulerManagerDriver::optimize` now retains the exact native
scheduler input before inserting `ONE_DRS_ADMISSION` or dispatching the MAD.
The optimizer may prepare a recommendation only after it has durably retained
the configuration bytes it parsed, its actual decision clock, runtime and
solver observations, objective report, placements, and exact response bytes.

This private record is evidence. It cannot authorize a Plan, satisfy native
admission, execute an action, establish release qualification, or grant an
automation capability. Existing native proof checks, generation/readback,
Manual fallback, signed release and independent review remain authoritative.
Authorized lab qualification remains separate from production qualification.

The machine-readable interface is
`quality_decision_evidence_contract.json` beside this document.

## Custody and lifecycle

The production root is fixed at `/var/lib/one/onedrs-quality`. Neither the
wire protocol, a template, CLI arguments nor environment variables can select
another location. The package tmpfiles entry and systemd
`StateDirectory=one/onedrs-quality` provision a persistent `0700`
`oneadmin:oneadmin` directory. The producer and optimizer use their actual
service UID, descriptor-relative paths, protected ancestors, no symlink
traversal, exclusive filenames, `0600` single-link regular files, file fsync,
and directory fsync.

Each record is named by the native admission nonce. `input.bin` is the exact
pre-insertion input; `input.json` binds its digest, checked request nonce when
present, epoch, native instance, cluster, template digest, native build, member
machine-id/boot-id, historical native PID and capture clock. `input.complete`
seals the metadata bytes. No private VM/context bytes enter public Plan fields
or new public log messages.

The Python consumer verifies the native record and reproduces the exact native
insertion against the received bytes. It cannot create missing native input.
It creates one permanent `optimizer.claim`, retaining its actual member,
process-start ticks and PID. Reboot/foreign-member records are refused. Native
PID is historical metadata, not a claim that a process is still alive; existing
native instance and admission semantics remain the restart authority.

The shared lock is nonblocking. A contended, unsafe, unavailable or full store
refuses the affected optimization. The C++ failure path abandons only its exact
unused process-local input correlation before dispatch. No lease, action,
existing record or native state is cleared, retried or replayed.

## Decision stages

| File | Retained meaning |
| --- | --- |
| `input.bin`, `input.json`, `input.complete` | Native input bytes and binding, created only by C++ |
| `optimizer.claim` | Once-only optimizer claim and actual invocation/member identity |
| `config.bin` | Exact bounded bytes returned by the single read and passed to YAML |
| `decision.json` | Actual cooldown decision clock, effective knobs and observations, solver/runtime identities |
| `solver-report.txt` | Full native objective expression/value, solve status and constraint report |
| `placements.json` | Actual current/proposed allocations and optional native benefit decision |
| `result.xml` | Exact response prepared before stdout publication |
| `failure.json` | Original private failure type/reason/stage, when custody remains writable |
| `complete.json` | Exact stage membership, hashes and sizes; `RESULT_PREPARED` or `FAILED` |

The optional `native_benefit_decision` is copied from the native optimizer's
actual `benefit_decision` property. A missing property is represented as null.
The recorder never computes or invents a benefit score or policy result.

Every present stage must match the bytes successfully retained by this
invocation, including on failure. Clean optimizer errors may finish as
`FAILED` without later stages. A partial write, failed fsync, unexpected file,
changed stage or interruption leaves incomplete/UNKNOWN evidence; no success
response is emitted. Once claimed, the record is never resumed or replayed.
Private failure evidence is preserved if possible; public failures remain the
existing correlated generic error or a sanitized unbound error.

`RESULT_PREPARED` describes private response preparation only. It never claims
that native acceptance, Plan publication or an action happened. Interruption
after preparation requires authoritative native readback, not a second solver
run. Readers must verify exact record membership and stage hashes, rather than
trusting the presence of a completion filename alone.

## Runtime observations

The recorder hashes `/proc/self/exe`, the actual entrypoint, the configured
solver executable, and the selected imported `lib`, `pulp`, `xsdata`, `yaml`
and `typing_extensions` module files. For an already-loaded COINMP library it
binds an existing symbol to one executable kernel mapping and the same
undeleted file's device/inode and bytes. It does not load another DLL or run a
solver version command. Module membership, file identities and solver/runtime
identities are rechecked after solving and before completion.

The running Python API image is retained separately as
`runtime.python_runtime_image`. The existing `ctypes.pythonapi.Py_GetVersion`
symbol is resolved into its executable kernel mapping without calling it or
loading another library. This binds the actual loaded `libpython` file by
device, inode and digest; on a static interpreter it identifies the executable
image instead. The same observation is repeated after solve and before
completion. A missing, deleted, ambiguous or changed image refuses the
recommendation. A small interpreter launcher's hash alone is insufficient.

These are observations of protected files. They do not attest to historical
Python code objects loaded before measurement. Package versions supplement
the file identities; they are not a replacement for the protected signed
runtime manifest. Runtime qualification must bind the actual installed
interpreter, libpython, standard library, dependency payload, solver and
configuration.

`optimize` sets `sys.dont_write_bytecode = True` immediately after importing
`sys`, before native or dependency imports. This prevents import cache writes;
it does not disable reading existing valid caches. Source qualification
includes an exact-script child without `-B` or
`PYTHONDONTWRITEBYTECODE`, checking that native/dependency imports create no
cache artifacts. Its cache prefix is redirected solely to keep interpreter
startup and the baseline negative within a disposable fixture.

## Bounds and retention

Input, report, placements and result files are individually bounded to
16 MiB; configuration and metadata to 1 MiB. A store permits at most 4,096
records and 12 files per record. Before every file creation, locked accounting
enforces the smaller of 512 MiB and 5% of the member filesystem's total space,
while preserving the larger of 64 MiB and 1% as available free space. These
limits use the member filesystem and service-user availability, not an outer
management-host free-space assumption.

Imported module observation is bounded to 256 files, 16 MiB per file and
64 MiB total. The retained fresh source test observed 127 modules and
3,701,878 bytes; future release qualification must establish its own tuple.

There is no automatic evidence pruning. Collection, archival and any eventual
retention removal must preserve custody and follow the release/operator
workflow. Store exhaustion deliberately blocks new ordinary recommendations;
it never silently disables evidence capture. Capacity/retention over the live
soak and across member failover remains a deployment qualification gate.

## Source qualification and deployment boundary

`native_quality_fixture.cc` exercises the real C++ producer without a daemon
or RPC. `tests/test_decision_evidence.py` uses it with protected temporary
stores, actual optimizer parsing and CBC solving, clean/no-op/error paths,
source/module mutation, once-only concurrent claims, member/reboot checks,
quota/custody failures, write/fsync failures, and SIGKILL interruption.

The original optimizer's recommendation without native custody is retained
as a failing baseline. The original entrypoint's bytecode writes are retained
as a second failing baseline. Source regressions also preserve PLACE,
explicit-move, native eligibility, reserve, resilience and request correlation
behavior. The native hook is confined to ordinary optimize; those other
producer bodies and wire schemas remain unchanged.

The initial private source suite ran on management DC3 Python **3.12.14**.
The separately observed installed member interpreter is **3.12.16**. These
are distinct evidence tuples; an exact retained-runtime capsule successor
must state its own interpreter/dependency identities. Private capsule tests
also retain the distinction between management-host OS shared libraries and
the deployed member OS.

Offline package qualification covers the exact systemd-tmpfiles 252 rule,
service UID/GID 9869 access, idempotent setup, and preservation of the existing
0750 parent and unrelated bytes. Source pins the systemd StateDirectory
setting. No actual service start, production sandbox, native RPC, signed
release, live optimizer generation, failover or soak credit follows from
these component tests. The active deployment owner must qualify those gates.
