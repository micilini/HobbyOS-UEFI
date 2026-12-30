# Task registry and CPU-local accounting

## Scope and pre-edit findings

This design continues the accepted descriptive topology. The two class queues
remain global, with the existing interactive-first policy, 5/20 tick quanta,
CPU slots, tick-debt handling and physical scheduler-lock handoff. Topology does
not select a CPU. There is no task lock, per-CPU runqueue or remote wake facility.

The received scheduler contains a per-CPU state array linked from the existing
CPU-local area. Its accounting helper is called by scheduling, exit and global
snapshots under the scheduler lock. The separate public accounting function has
no external caller. The live LAPIC epilogue records tick debt, but accounting is
skipped when preemption is deferred or the scheduler trylock fails. A snapshot
can write another CPU's baseline and make a previously captured local timestamp
stale. Removing the lock without changing that protocol would be incorrect.

Registry add/remove, ID and lifecycle allocation, all list walks, mutable task
state and terminal claim currently share the scheduler lock. Published tasks
reach external code through handles or copies. The remaining raw pointers are
current-task pointers, protected wait tokens, queue/list members, exact switch
handoffs and claimed reaper batches. Each needs its own stated lifetime after
the registry is separated.

## Implemented ownership table

This table records the implemented protocol. Candidate-bound validation receipts
remain necessary; this document does not by itself establish a PASS.

| Fields / population | Owner and synchronization | Readers and lifetime |
| --- | --- | --- |
| Registry list, count, generation, next ID/lifecycle | Dedicated registry ticket lock | Registry-only identity operations; bounded references or locked views for consumers |
| Task ID/lifecycle, immutable creation flags/class, stack owner | Initialized before publication; immutable thereafter | Registry protection, current-task lifetime, synchronous reference, or claimed terminal ownership |
| Task name | Registry lock after publication | Copy under registry protection; never expose a live string |
| Registry membership, reference counters, terminal acquisition gate | Registry lock; publication/claim also serialize scheduling state | New references only while registered and unclaimed; acquire/release/in-flight conservation |
| Task state, queue links/membership, on-CPU/current slot, quantum, schedule count | Existing global scheduler lock | Scheduling snapshots and operations revalidate under that lock |
| Current/idle, physical switch handoff | Existing per-CPU storage plus scheduler lock; local IF=0 | No CPU-local pointer survives a switch return or restored migration eligibility |
| Wait fields, deferred ready, cancellation/cleanup/notification, zombie fields | Existing scheduler protocol and immutable exit ownership | Object-to-scheduler order; asynchronous users retain handles and timer references |
| Timer reference counters | Existing scheduler protocol | Separate from the new synchronous registry references |
| Saved RSP and stack guards | Existing physical switch / stack lifetime | Reaper retains all off-CPU, handoff, guard, ACK and quarantine requirements |
| Task accumulated runtime | Atomic scalar; only the current owning CPU writes while active | Closed totals after handoff; exact-time projections for a running interval |
| Accounting interval identity/start/base totals | Owning CPU under IF=0; owner transitions under scheduler lock | Global task snapshot fixes owner transitions under the scheduler lock and projects to one sample time |
| Published CPU accounting counters | Owning CPU; three complete buffers with atomic ownership transfer | Remote readers copy, never advance another CPU's baseline |
| Pending/received/charged/deferred tick counters | Existing local IRQ and scheduler protocol | Quantum debt remains separate from elapsed nanoseconds |
| Global scheduler/reaper/kill/wait statistics | Existing scheduler lock | Copy-only public diagnostics; new registry statistics have separate ownership |

## Intermediate lock order and references

The new edge is `scheduler -> task registry`. Existing object-to-
scheduler edges remain unchanged. Registry-only lookups acquire a synchronous
reference while holding the registry lock, release it, then acquire the
scheduler lock when mutable state is needed. Such consumers revalidate state
under the scheduler lock. The reference prevents terminal removal during this
gap. A reference is not a preemption reference or a timer-node reference.

Combined publication, global state snapshots and reap may take scheduler then
registry. The registry critical section cannot acquire the scheduler lock or
perform allocation, printing, clock reads, cleanup, blocking or cross-CPU waits.
Its class participates in the same validator graph as every other product lock.
The registry lock must not cross the physical switch handoff. A synchronous
reference belongs to the active caller operation and is released on every exit.
It may survive preemption or a synchronous yield and migration, with no held
registry lock or CPU-local pointer. It is not placed in a future callback. This
independence is exercised by retaining a reference over an actual switch return. Current-task and wait-token lifetimes keep their existing
execution protection and do not acquire a general asynchronous pointer right.

Terminal claim checks all existing scheduling, lifecycle, timer, stack and grace
conditions plus the new references. It closes acquisition and removes the
identity atomically under registry protection before resource release outside
both locks. Failed creation cannot expose a partially initialized task or free
a published object still referenced. IDs remain monotonic, with no boot-local
reuse. Identity, generation and reference exhaustion must fail explicitly.

The registry generation advances once on successful publication and once on
successful removal, including removal during a creation rollback after
publication. Lookup, reference acquisition/release and rename do
not advance it. Failed identity allocation is never reused; exhaustion is an
explicit refusal rather than a wrapping generation or ID. Registry membership
generation and a task lifecycle are distinct authorities.

## Local intervals and copy-only observations

The active tick path charges elapsed monotonic nanoseconds on the current CPU
before the nonblocking scheduling attempt, including deferred and contended
ticks. It neither acquires the scheduler lock nor changes queue policy. The
outgoing interval closes on its owner before the arriving task is published;
wait commit, no-switch, first dispatch, idle, exit and migration use the same
interval rules. A terminal task stops accumulating at zombie publication.

Global task snapshots retain the existing scheduling-state synchronization,
capture one monotonic sample time after acquiring it, and project each current
task from its stable interval start and closed base. Tick publication cannot
change those interval anchors. Off-CPU totals remain closed. This avoids both
remote writes and double addition of an open interval. Runtime and CPU totals
must not wrap; zero elapsed time is valid and a true local regression is an
explicit error. No cached clock floor substitutes for a valid deadline clock.

Remote CPU statistics use three complete buffers: writer-owned, reader-owned
and an atomic front. Release/acquire exchanges transfer exclusive ownership of
the front buffer in both directions. The writer never touches the reader's
buffer and never waits. A dirty bit prevents a reader from consuming a previously
returned buffer when no new publication exists. A writer paused partway through
its next private payload does not prevent reading the preceding complete record.
Plain payload fields have exclusive ownership and a happens-before edge; this
is not a sequence number around racing plain fields.

Concurrent consumers acquire a reader role with at most four bounded attempts,
fixed before collection; refusal preserves output. Kernel statistics callers
serialize that short role using the existing scheduler lock for one CPU copy,
restoring interrupts between copies. Writers never acquire that lock for a tick,
and the reader never needs writer progress. Aggregate statistics are sums of
complete per-CPU publications, not a simultaneous cross-CPU sample. Global task
snapshots instead project fixed interval anchors to their single sample time.
No IRQ masking is added around a global accounting scan. No new lock enters the
clock reader. The established global task-state snapshot locking remains.

The initial atomic-scalar version protocol passed its hosted tests but could
legitimately refuse all four reads while a remote writer was paused. Before any
guest collection, it was replaced with buffer ownership transfer so writer
contention does not itself exhaust an observation. Its source and test receipts
remain in the development evidence; they do not certify the revised protocol.

## Finite validation and resource admission

Development compiles the actual registry/accounting C in normal, UBSan and ASan
with controlled privileged boundaries, deterministic intervals and real threads.
The independent oracle computes identity membership and sums from operations,
not from the product decoder. Cases include stale/reused identities, partial
publication, acquisition versus claim, reference conservation, overflow,
snapshot refusals, open/closed intervals, skipped ticks, migration and debt.
Compiling causal mutants must fail the expected property; compilation errors
and host timeouts receive no negative credit.

The new focal population is exactly three Q35/KVM/SMP8 boots and three
Q35/TCG/SMP4 boots, with explicit workload commands and terminal roles frozen
before collection. The current regression remains 39 ordinary boots across 13
conditions and 1,014 commands, all 17 native families, the eleven scheduler
positive/soak scenarios and all 43 negative/control roles. Native selected-TSC
SMP8 requires its full eleven-command, three-workload role. Current topology,
GS/preemption, locks, waits, memory/snapshot and production readbacks remain
dependencies. Historical boots never receive a new ELF identity.

The existing collectors, candidate manifests, native predicates, retention,
transport reconstruction and ZIP-parts helper remain the infrastructure. The
new gate composes them. It must admit physical storage and keep a durable
failure-receipt reserve before starting VMs. No old archive or essential failure
is deleted. Every failed attempt keeps its source/candidate, first reason and
invalidated dependencies; a diagnosed successor gets its own finite plan.

Comparative timing is optional without authority. Physical execution is
reserved to the maintainer. Completion of this preparation does not advance
the approved 6/13 progress or authorize the following implementation.

## Conceptual references

Consulted on 2026-10-23: Linux [reference lifetime rules](https://docs.kernel.org/core-api/kref.html)
and [sequence publication constraints](https://docs.kernel.org/locking/seqlock.html),
and GCC [atomic builtin semantics](https://gcc.gnu.org/onlinedocs/gcc/_005f_005fatomic-Builtins.html).
They motivate acquiring a reference before losing lookup protection, preserving
writer progress and using explicit atomic ownership transfers. The concrete protocol and
tests are original HobbyOS work; no Linux implementation is copied.

## Current observation schema and gate

Concurrency session schema 5 preserves the earlier schemas as historical inputs.
The CPU record adds `decision_ticks`: eligible ticks reconcile with gate skips,
no-request ticks, queue try misses and completed decisions. `accounting_calls`
now counts the owner accounting call before the queue decision. During admitted
workloads, all eligible participants have completed bootstrap and each eligible
tick has exactly one accounting interval, including a failed queue trylock.
The recorder token drains at a decision or explicit skip, after the accounting
bracket. No new event capacity, workload population, timeout or timing claim is
introduced. Matched empty brackets remain raw and are never subtracted.

The entry point is `scripts/test-scheduler-registry-accounting.sh MODE --evidence DIRECTORY`.
Implemented modes are `plan`, `host`, `build`, `focal`, `regression`, `production`,
`fixtures`, `verify`, `report` and `all`. An optional `--scratch-parent DIRECTORY`
selects the existing native scratch mechanism. The explicit successor contract
binds the accepted topology contract without rewriting it. Its native view
preserves historical source anchors while requiring current runtime candidates
and current guest populations. `verify` recomputes predicates from retained raw
records, source, ELF and compiled layouts; it does not accept a stored PASS flag.

Focals use eight commands on each of three KVM/SMP8 and three TCG/SMP4 boots.
Each condition also has a separate positive control and fatal inverse-order VM.
The local case observes an AP through at most 128 voluntary scheduling returns,
then pins preparation until a different CPU acquires the queue lock. It sets no
affinity and changes no placement policy. The BSP timer path can perform a wake
that needs the queue lock before reaching the accounting epilogue; making that
BSP wait for a probe-controlled holder would introduce an unrelated test cycle.
The AP case therefore isolates local accounting while eight or more real LAPIC
ticks, identity copies and reference acquisitions complete. The actual scheduler
hosted integration independently exercises BSP accounting and a failed trylock.
The three-second hold deadline and eight-tick predicate are unchanged. Eight lifetime
rounds retain a reference across actual switch returns, kill the target, require
reap deferral only for that reference, release it and corroborate removal.
There is no CPU affinity change; the finite yield population must observe a real
migration. Inverse-order faults require the validator's first registry-to-
scheduler cycle record and a complete terminal panic after command dispatch.

Production readback shares the already declared native-clock terminal stop.
It reads five bounded ELF symbols using a layout compiled from the actual
private scheduler definitions. The atomic front always contains a completed
buffer; this readback does not claim that it is the newest publication or a
simultaneous cross-CPU sample. Plain registry counters are corroborated only if
the registry lock is unowned at the stop; a held lock is explicitly reported as
an observation during mutation, not a stable registry snapshot. There is no new
debugger-induced resume, injected call or ordinary-boot credit.
