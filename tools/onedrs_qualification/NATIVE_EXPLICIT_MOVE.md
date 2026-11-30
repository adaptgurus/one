# Native explicit destination move

This successor extends the existing native checked PlanManager/OneDRSAdmission
owner. Generic migration remains a separate closed control-plane boundary. It
does not add a second scheduler, accept caller-supplied reserve proofs, lower K,
remove group constraints, or waive storage, state, identity, security, device,
capacity, protection or disruption checks.

## Original request and dispatch

`one.vm.onedrsmovepreflight` captures actual adopted VM/native caller/host/group/
cluster/shared-datastore material and invokes the existing native matcher. The
read-only fixed target branch changes exactly one allocation and calls the
unchanged complete reserve proof producer. Its process-local cached plan expires
after 300 seconds; loss, failover, expiry or changed material never recomputes an
approved plan. Native placement findings may be waived only by exact IDs under
the explicitly enabled cluster administrator policy and a finite expiry; the
unchanged reserve proof remains mandatory where protection is enabled.

`one.vm.onedrsmovechecked` consumes that exact cache and publishes a durable
original nonce claim before the existing native plan/VM admission owner can
dispatch. The private explicit plan marker prevents ordinary APPLY, legacy
execution and background plan replacement from providing a second authorization.
The native VM API rechecks the original request immediately before normal group,
capacity, history and driver admission. The native plan lease and one-shot VM
transition are unchanged.

`one.vm.onedrsmovereadback` is read-only. A durable terminal receipt remains
terminal after later legitimate placement changes. Its `CURRENT` section reports
present placement independently. `TERMINAL_PROOF_SHA256` is emitted only for
SETTLED, from original native plan/action DONE, exact original VM history and
generation, actual running destination with open target History, closed
predecessor History, no pending driver/capacity/cleanup, and a coherent native
material token. For a newly inferred or published settlement (R27), the
original adopted realm, resource, tenant, grant and owner must still match.
Under that token the independently persisted plan XML and SQL state index,
VM material, both canonical History rows, absence of any higher sequence and
both host accounting rows must agree. The target must retain original CPU and
memory demand and exclusive native host membership; missing or contradictory
rows leave the original attempt UNKNOWN. This is native accounting evidence,
not independent physical exclusion or guest/runtime qualification. Existing
immutable terminal journal receipts are not rewritten. REJECTED requires the
separate original no-dispatch proof. Ambiguous states stay UNKNOWN. A native
PlanManager recovery pass may durably settle an already proven DONE plan; it
does not retry a provider effect. Normal mutation ownership is released only
after the journal is durably terminal. Generate, replacement and deletion must
retain an unresolved original plan witness.

## Refusal and history retention

A strictly validated request refused before claim because its reviewed cache is
lost/expired/stale creates a distinct `ONEDRS_MOVE_REFUSAL` tombstone. Only after
verified durable persistence does checked RPC return `ONEDRS_NO_DISPATCH`
(0x20000). Readback returns the same separate refusal arm, without fabricated
history or current-placement assertions. Any existing nonce or uncertain write
prevents that definite result. Native request SHA hashes native canonical request
XML. Refusal proof hashes the prefix `one-drs-preclaim-refusal-v1`, one NUL byte,
and canonical refusal XML with its proof field empty.

The per-VM hot journal is bounded to 256 records and 16 MiB. Terminal records are retained
permanently in native SystemDB keys `ONE_DRS_MOVE_V1_<vmid>_NONCE_<nonce>` before
they leave the hot index. An archive write and exact readback must complete before
the hot index changes. Existing archive rows are never overwritten. A crash
between archive and index update leaves byte-identical copies which are safely
recognized later. Active and uncertain claims cannot be archived. Every fresh
nonce checks the exact archive key; old nonces remain consumed. Readback retrieves
hot or archived original evidence. Archive/index failures hold new work. Storage
growth is one bounded immutable record per original request; operational backup
and capacity management must retain these native history rows.

## Native CPU and network authority and packaging

The fixed root-owned executable is `/usr/libexec/onedrs_cpu_preflight`, sourced
from `src/vmm_mad/remotes/kvm/onedrs_cpu_preflight`. The normal `opennebula` package
must include it with `%attr(0755,root,root)` and protected root-owned ancestors.
It is deliberately excluded from oneadmin-writable remotes. The normal source
installer declares this mapping; an isolated `ONE_LOCATION` install only stages
a copy under its own `libexec` and does not make a global CPU probe available.
Private source tests exercise parsers/fixtures without invoking SSH/libvirt.

The native runner rejects wrong file custody and invokes that fixed executable
without a shell, with a minimal environment and no inherited native descriptors.
Input/output/stderr and elapsed time are bounded. All variable identities come
from native VM/Host objects, including actual deploy UUID, explicit OS UUID and
the separate `one-<VMID>` domain name. The collector uses existing strict oneadmin
SSH authority and fixed read-only libvirt/QMP operations. It binds source domain,
boot, CPU, runtime/binary versions and target exact hypervisor CPU comparison;
unresolved or host-passthrough CPU modes refuse. Child parent-death signals and
process-group deadlines prevent detached probes from outliving their owner.

Both cold and live moves bind each actual native NIC to its current VNET, address
range, allocated VM lease, cluster membership and effective bridge/MTU. The
authoritative VNET must be ready, unlocked and usable by the actual VM owner, with
no pending update. Only the reviewed dummy driver with a Linux bridge is supported.
NIC aliases, physical devices, VLANs, unsupported drivers and unresolved leases
are nonwaivable refusals. The collector verifies the exact source domain NIC set
and rereads the actual source and destination Linux bridge identity, UP/carrier
state and MTU under stable boot/domain/version observations. The bounded inventory
and observations are part of the semantic digest; generic host bridge readiness
cannot substitute for the VM's actual networks. These checks establish native
admission evidence; application reachability is verified separately with real
guests. Cold moves retain the reviewed custom CPU model and required features,
so both live and cold admission require the actual target hypervisor CPU
comparison. Both receipts require CPU_CHECKED=1 and the comparison digest. LIVE
remains an exact request and semantic-proof field; a receipt for one mode cannot
authorize the other.

C++ independently validates the exact receipt and length-framed semantic SHA.
The original preflight records that SHA. Immediately before history publication,
native reruns the collector and requires the identical semantic material with a
fresh challenge/time. No caller boolean or model-list compatibility inference is
accepted. The live proof/guest migration gate remains distinct from source tests.
