# CPU-owned execution queues

## Design status and accepted input

This design was recorded before runtime changes and now describes the working
implementation. The accepted input is
`e01b948d4288ed9439540a40b7a78c09731146bc`; its task-state, registry, accounting,
topology, clock and memory guarantees remain requirements. Only queue ownership
and the synchronous compatibility bridge are being implemented. New IPIs,
remote wake lists, affinity, topology policy and periodic balancing are excluded.

## Current validation closure — 2026-10-29

The current complete native aggregate passes all 131 checks (86 composed
obligation rows and 45 native population rows) for
build `ddaedd3bf082189e4c3312df2610aafd46d7642aca2728d171b8402ab7a23790`.
The 39 ordinary boots / 13 conditions / 1,014 commands, seventeen native
families, scheduler positive/negative inventories, selected-TSC workloads and
production candidates are current evidence, not inherited boot credit.
Six queue focal boots execute 72 commands; six prepared local focal boots
execute 66 commands. Readbacks and terminal controls are separate roles.

The runtime protocol described here is unchanged by the final fixture and plan
repairs. The inherited source adapter recognizes the exact local queue/task
handoff, while retaining the accepted legacy branch. Migration record fixtures
retain the pressure witness consumed by the unchanged decoder. Two stale parent
command arrays were reconciled with the already frozen actual preparation;
only those arrays changed, with original harness provenance and raw captures
preserved. Source/record controls and rejected attempts are separate from the
compiled C population and from successful guest boots.

The definitive isolated replay and archive receipts are external to the source
and ZIP. They must pass before commit/delivery; source documentation does not
serve as its own replay approval. The finite local emulator qualification and
its six ordinary boots do not establish a cause or repair for earlier host
aborts. Optional comparative timing and physical validation remain separate.
Approved progress is still 6/13, without any later scheduler mechanism.

## Validation interface

`scripts/test-per-cpu-runqueue.sh MODE --evidence DIRECTORY` implements `plan`,
`host`, `build`, `focal`, `regression`, `production`, `fixtures`, `verify`,
`report` and `all`. `--role` selects one of the six planned focal roles only in
`focal`; `--scratch-parent` selects an existing owned compiler/replay scratch
directory through the native resource helper. Evidence must live under the
actual repository's `backups/` directory. `plan` freezes the finite roles and
source closure before collection. A failed role is preserved and stops its
population; a diagnosed correction requires an explicit finite successor.

The primary hosted population compiles the real queue, observation, validator
transfer and scheduler callers. Retained task-state and registry/accounting
producers remain separate obligations with current queue-boundary adapters.
`regression` includes the previous task-state focal/terminal population before
the inherited registry, topology, clock, memory and ordinary/native families.
`verify` recomputes all obligations from candidates and raw inputs; `report`
records missing or rejected obligations without presenting them as complete.
The two-queue oracle checks mutation/reservation conservation and simultaneous
ownership; individually locked queue rows are not a global atomic snapshot.

## Ownership inventory

`T` is one task-state lock, `Q` a permanent CPU runqueue lock, `S` the retained
scheduler coordination lock, and `R` the task registry. Combined blocking order
is object -> identity-ordered T -> slot-ordered Q -> S -> R. S has a closed
transitional purpose: class-admission authority, shared wait-list links,
global lifecycle/statistics groups and laboratory controls. It does not wrap
ordinary NORMAL enqueue/dequeue or every task-state transaction. No path waits
for T while holding Q, S or R. Registry lookups release R before state access.

| Fields or domain | New owner and readers | Lifetime, publication and release |
| --- | --- | --- |
| CPU `slot`, `apic_id`, queue identity and lock generation | Private boot initialization, immutable after release | Existing discovered slots; initialize every bounded queue before AP admission |
| CPU `current`, `idle`, handoff and transition token | Local Q; participating task transitions also own ordered T | Existing CPU state is extended, never duplicated; remote reads use its protocol |
| Queue heads, counts, membership, reservation, mutation generation | Owning Q; task movement also owns T and both ordered Q | No publication before initialization; permanent queue storage, no hotplug |
| Task execution-domain slot and membership generation | T plus old/new Q during movement | Slot remains explicit while blocked/off-list; it is not APIC ID or affinity |
| `state`, `on_cpu`, `current_cpu_slot`, `last_cpu_slot`, `schedule_count`, `quantum` | T + owning Q for writers | A reference/current execution/exclusive claim precedes access to embedded T |
| `list`, `queue_membership`, `deferred_ready` | T + Q; wait-list insertion/removal additionally S | A task has one list membership; a reserved READY task remains on its source list |
| `wait_generation`, kind, reason, active flag, object key, wake/duplicate counters | T + Q; object precedes T during preparation | Wait identity stays stable while linked; no future task pointer or deadline restart |
| Kill, exit, cleanup and notification fields | T + Q; aggregate statistics use short S sections | Cleanup/notification copy their inputs and run with no spinlocks held |
| `rsp`, mutable stack diagnostics | Existing physical switch/observation, T + Q | Existing stack ownership, guards, retirement ACK and quarantine remain |
| `runtime_ns_total`, accounting live state and complete buffers | Existing atomic total and CPU-only writer | Tick takes neither T, Q nor S; current execution protects storage |
| Accounting interval identity, base and start/end | Owning CPU transition under T + local Q | Readers copy fixed anchors, never write a remote baseline |
| Pending/received/charged/deferred tick debt | Existing pinned local IRQ protocol; scheduling consumes under local Q and T | Not elapsed nanoseconds; never moved with an outgoing task |
| Registry list, count, public generation, ID/lifecycle, references, names | R, as in the accepted input | Reference acquisition before dropping R; terminal claim converts only the reaper's own reference |
| Class availability and committed handoff assignments | S, with the relevant Q already held for updates | Reservations are still pending work, not execution; NORMAL admission checks exact authority |
| Zombie generation/backlog, kill/reaper/wait statistics | Short S transactions at corresponding state linearization points | No unlocked read of mutable task fields through an R-only list view |
| Boot phase/readiness | Existing boot barrier and release/acquire flags | No early queue or AP readiness, no extra CPUs |
| Test holds, watch/fault owner and terminal injectors | S or the specific CPU's Q, stated by each control | SELFTEST only; no laboratory scheduling restriction in production |

Immutable task flags, class/default quantum, stack allocation identity and
creation options keep their accepted publication contract. Registry identity
and state consistency are distinct. A name change needs an observation version
for coherent snapshots; it must not change the public membership generation's
existing definition. Timers retain their own references, distinct from registry
references and preemption references.

The conservative field-site inventory and function-site map are retained with
the implementation plan. External raw-task consumers are current-task stack
observers, synchronous APIs, prepared timer tokens and the registry laboratory
observer. They cannot acquire a new right to retain asynchronous pointers.

## Selection and movement

Each permanent queue publishes a two-bit atomic class-availability hint after
enqueue, dequeue and movement update the protected membership and counts.
Initialization publishes an empty hint before the initialized flag. Release
stores and acquire loads avoid a C data race; readers touch no task or list
through this API. A rejected query leaves its output unchanged. Reservation
does not remove availability: reserved READY work is still pending work.

The finite selection scan skips a class whose hint is empty, avoiding a ticket
on an unrelated empty queue. A positive hint is only permission to attempt the
existing Q/T transaction, which revalidates membership and priority. Concurrent
removal may make it a false positive. Publication after an empty read may be
observed on the next existing tick; there is no new polling or notification.
Exact INTERACTIVE authority under S still prevents a NORMAL commit after a
late interactive publication. The hint neither replaces that authority nor
permits a reservation to count as physical execution. Movement publishes both
queues while their ordered locks remain held; a concurrent scan may defer its
attempt but cannot obtain membership from those unprotected hint reads.

The stopped readback uses compiled layout schema 4, including the hint offset.
For an unlocked queue it reconciles the hint with the protected class counts.
A stopped owned queue remains an explicitly incomplete transaction. Public
task snapshot schema 3 is unchanged. The actual-C availability regression
checks a stale positive, remote publication, held empty queue and 32 empty
scans; the existing concurrent movement and reservation populations also check
class availability. These hosted observations do not establish the initiating
cause of the retained SMP24 command timeout.

New tasks are assigned mechanically to the creating CPU's initialized queue.
Wake retains the task's last execution domain. Neither rule is affinity:
an idle or scheduling CPU may synchronously obtain eligible READY work from
another discovered online queue. Search visits the local queue, then other
slots in deterministic cyclic order; it never uses cache, core type or APIC
arithmetic. Each class retains FIFO list operations within its owner.

There are two class passes and at most one INTERACTIVE revalidation pass after
a NORMAL candidate becomes inadmissible. The scan budget is therefore at most
`3 * online_cpu_count + 1` queue probes, including the local idle fallback.
This replaces the former three-rank bound; it is fixed before guest collection.
Failure leaves `need_resched` and uncharged debt pending. A running task may
continue after a refused decision; a prepared wait or terminal exit must instead
complete a certified local idle handoff. It must not return to its caller as
if the wait completed. IRQ/deferred selection never waits for a task ticket.

When the selected idle is already the current task, Q stabilizes its identity
and execution lifetime. This is an observation with no reservation or T writer,
not a physical transfer. The commit validates the exact local Q/S set, current
idle, state and empty membership, consumes only owner-local tick debt once,
then releases the guards. The bounded search and class authority are unchanged.
A running non-idle task, prepared wait/exit or genuine idle-to-task switch cannot
use this path. A no-op idle IRQ must not change a task-state revision merely
because a previous implementation admitted a writer before discovering that
there was no transition. Real state mutations still increment that revision.

```text
preview under source/local Q in slot order
    -> try ordered outgoing/candidate T through the certified window
       success: retain the already stabilized Q/T set
       BUSY in IRQ/deferred: release Q and retain the scheduling request
       BUSY in voluntary selection:
           pin candidate through R; reserve source membership
           release Q; acquire T by identity; reacquire Q by slot
           revalidate reservation, identities and membership
    -> revalidate candidate and exact global class admission
    -> commit source dequeue and destination execution ownership
    -> release remote Q
    -> transfer only local Q and the two T across the physical switch
```

The reservation owns a synchronous registry reference and records source queue,
source generation, target slot/APIC, task identity and transaction sequence.
It does not decrement eligible INTERACTIVE work. A competing selector cannot
consume that membership, and the reference prevents reap. Cancellation is
cooperative; it cannot turn an unexecuted reserved READY task into a zombie.
No-switch, promotion and refusal cancel exactly that reservation and balance
the reference. No partial move survives a failed validation.

Both entry paths use a closed try-only window over exactly one or
two ordered Q instances and the ordered pair of T instances. The local queue
must belong to the executing slot. Failure cannot enqueue a ticket, retain a
partial lock set or erase a scheduling request. The validator recognizes this
specific window without adding a reverse blocking edge. Blocking acquisition
of T under any Q remains an error. A successful remote selection drops the
remote Q before physical handoff.

While Q remains held, current execution ownership stabilizes the outgoing
task, and source membership stabilizes a READY candidate. An idle task has
permanent boot lifetime. The successful try therefore opens no lifetime gap
and needs no registry pin or reservation. A BUSY voluntary attempt uses the
unchanged pinned transaction before releasing Q. The existing finite probe
budget includes both outcomes; this adds neither a spin loop nor a blocking
T acquisition under Q. Only failed IRQ/deferred tries increment the existing
IRQ contention counter. A newly eligible INTERACTIVE task still invalidates a
NORMAL candidate at the global admission point, including after a successful
try. Hosted controls exercise local/remote success, the real contended fallback
and a publishing peer in the successful-try admission window.

NORMAL admission checks S at the actual decision point. INTERACTIVE pending
work includes temporary reservations. Only an irreversible, exact physical
handoff can change pending work into a valid CPU assignment; assignment and
execution are separate counters. Arrival during a reservation forces class
revalidation. Refusal is preferable to committing an invalid class decision.
The existing periodic tick provides eventual remote discovery; immediate IPI
wake latency is neither implemented nor claimed.

The bounded preview uses the existing atomic per-queue class hints, without a
global class precheck. A hint only prunes an empty queue; it never authorizes a
NORMAL assignment. Q/T revalidation and exact S admission remain mandatory at
commit, including all reserved and concurrently woken INTERACTIVE work. A real
peer control consumes an INTERACTIVE candidate before Q acquisition and verifies
that the next class scan remains possible. Another wakes INTERACTIVE after
successful T acquisition and verifies refusal of the NORMAL commit. No scan
budget or class ordering changes.

The scheduler entry samples physical APIC identity after local IRQ exclusion and
before selection. Its single-use departure witness contains outgoing ID/lifecycle,
slot, physical APIC and the previous handoff sequence; it contains no pointers.
IF remains clear throughout selection, any bounded reservation/revalidation and
commit. No switch or return to an interruptible context occurs in that interval.
Current-task ownership protects the outgoing identity; the usual references and
T/Q locks still protect candidates. The caller validates the previous sequence
before membership or handoff publication. Typed begin checks the next sequence,
identity, local slot, exact task/queue protection and consumes the witness.
The enclosing handoff shares that physical observation within this same scope.

Arrival independently reads physical APIC in typed finish, before the enclosing
owner/pair comparison and accounting/current publication. A failed check is
fatal. Generic typed begin retains its own fresh physical read for callers that
do not supply the narrowly scoped witness. No resumed caller uses the old local
pointer or witness. Cached entry/arrival identity, stale sequence, wrong slot,
wrong task/lifecycle, reused witness and missing/extra protection are rejected.
This removes a duplicate departure MMIO read, not the independent entry/arrival
checks. Operation counts in hosted C are not a qualified timing comparison.

The laboratory preemption watch takes S only for an owner-local IRQ or deferred
switch reason. That reason is protected by IF=0 and the transferred local Q;
a voluntary switch cannot publish the existing preemption-event predicate.
Shared watch identity/event fields remain under S, and the local reason is
cleared for every handoff. IRQ/deferred event checks still cover lifecycle,
sequence and the exact transferred lock set. Hosted operation counts distinguish
the single exact class admission from the additional preemption observation;
they do not claim a timing improvement or a measured comparison against another scheduler.

## Wait, wake, exit and reap transactions

```text
object -> T -> owning Q -> S (wait links only)
    prepare: publish wait identity and on-CPU transition token
    object unlock: legitimate non-LIFO release, T/Q token stays owned
    commit: release T/Q, select with the same current-task lifetime
    finish: publish off-CPU and consume deferred_ready once
    resumed task: reacquire its current Q; never use the old CPU pointer

R lookup/ref -> release R -> T -> owning Q -> short S when needed
    wake/kill: revalidate lifecycle, wait generation and winning reason
    reap: verify all existing conditions -> S -> R exclusive claim
          release R/S/Q/T -> destroy task-lock instance -> retire stack/free
```

Shared wait-list links retain S because signal, timeout and kill can withdraw
members through different task queues. S is released before waiting for a task
lock. A waiter chosen under S is referenced and then revalidated under T/Q;
the scan consumes only the initial finite waiter population. No object lock,
registry lock, remote queue or coordination lock crosses a switch.

Reaper backlog and timer-reference statistics become explicit conserved
aggregates at publication/claim and acquire/release. An R-only scan may no
longer read arbitrary state or timer-reference fields. Reap keeps the existing
sixteen-object batch and frees it before attempting another task ticket.

## Coherent task snapshots

Reaper classification is a read-only T/Q observation. Merely visiting a live
member must not admit a task-state writer or invalidate an otherwise coherent
snapshot. A zombie candidate retains its registry reference while releasing
that observation and acquiring the existing write T/Q/S transaction. The
reference preserves storage only: state and every reaper mask/claim condition
are rechecked before mutation. The registry lock still never waits for T/Q,
and neither the reference nor any embedded lock survives destruction/free.
This introduces no lock upgrade or new order exception. Actual-C threaded
tests distinguish an unchanged reaper scan from real prepare/abort transitions;
the latter still invalidate observation within the unchanged four-attempt budget.

The old S + R observation is invalid once independent Q writers exist. The
first replacement used protected row copies, one common timestamp and a second
revision pass. That optimistic protocol remains an identified hosted control:
a genuine peer transition can exhaust all four attempts without corrupting
anything. Its guest refusals are preserved, with no retrospective attribution
to a particular writer. It is no longer the production task-snapshot path.

The current collector retains one preimage per member for a common cut. A
single permanent workspace contains bounded saved rows and an immutable sorted
handle/index table; it retains no task pointers or callbacks. The collector
first acquires finite registry references and prepares this table outside
spinlocks. It then acquires initialized Q instances in increasing slot order,
reads the qualified monotonic clock once, activates the epoch, releases the
queues and restores IF. This marker traverses the admitted CPU slots.
No row copying, T/R acquisition, allocation or output occurs while the whole
Q set is held. The sole collector owns permanent guard storage. The validator
keeps 32 regular entries per context. Only the IF-clear ordered runqueue
marker can extend that depth using the single shared extension. No extra
lock is carried into that set.

A writer that already held a Q finishes before the marker can activate. A
writer admitted afterward saves its task's preimage before mutation, under the
T/Q protection and lifetime it already owns. A reader that reaches an unchanged
task first saves that same preimage under read-only T/Q. Later transitions do
not replace the saved row. Readers restore IF between rows; peer CPUs and
local IRQ accounting continue throughout the copy. The caller remains pinned
against its own scheduling, preserving pending tick debt and deferred requests.

| Writer surface | Observation admission | Other protection |
|---|---|---|
| Task transactions: wait, wake, kill, cancellation, exit, timer references, cleanup and reaper metadata | `scheduler_task_enter_mode`, after T and owner Q, before mutation | Optional S follows Q; R remains last |
| Selection, charge of quantum debt, move, dequeue and physical handoff | Successful paired selection, after ordered T/Q reacquisition or certified try acquisition | Both task preimages precede state/queue writes; local Q spans physical handoff |
| Bootstrap and dynamic creation | Initialized identity/state precede registry publication; a new task cannot be an existing observed member | Q excludes publication at the marker; R observation validation detects membership change |
| Names and membership | Registry observation/version validation | R-only rename does not enter T/Q; it invalidates the attempt if relevant to the capture |
| Owner-local accounting tick | No observation hook or new lock | Fixed interval identity/base is unchanged by charging; remote readers project a copy only |
| Private ownership fixtures | Outside published membership | Actual T/Q primitives and real inactive-workspace admission; no invented exported rows |

Each saved running row carries its fixed accounting interval. Projection to the
single cut timestamp therefore neither charges an interval twice nor uses an
arriving task's later baseline. A stopped or off-CPU row uses its coherent
closed total. Clock, identity and arithmetic errors remain explicit failures.
The row source is a copy-only internal interface; public snapshot schema 3 and
compiled task/queue layout schema 4 remain unchanged.

Workspace lifetime does not depend on versions alone. A writer reads the active
epoch, increments an atomic in-flight count, rechecks that epoch, accesses only
permanent storage, then decrements the count. These operations are sequentially
consistent. Retirement clears the epoch before releasing workspace admission.
A successor refuses BUSY if admitted old users remain. A late user that had not
yet incremented must fail its epoch recheck, including if a new epoch has begun.
No observer waits for a writer while preventing its progress; no row storage or
saved task pointer is freed beneath a writer. Each row is accessed under its
subject's existing T/Q, avoiding data races on plain C row fields.

After the protected copies, the collector checks row epochs/identity and the
registry membership/name observation, then projects all intervals. It retires
the session and releases every reference before publishing the entire output.
Failures preserve output and first cause. Four attempts remain the fixed limit,
only for CHANGED/BUSY. Registry churn or a busy observer can still exhaust that
budget; an empty registry remains distinct from refusal. The optimistic hosted
control still checks that real version changes are rejected by that historical
protocol; current callers additionally prove progress using preimages while
real peer state changes continue.

`ps` emits a bounded `[PS][SNAPSHOT_REJECT]` after protection is released. The
laboratory summary similarly emits `[TASKDIAG][SNAPSHOT_REJECT]` schema 1 with
first status/stage/task, attempts, caller phase (0 probe, 1 page, 2 final probe),
offset and expected/observed registry generations. Its existing summary receipt
is unchanged. The runtime checker preserves the typed collector result in its
bounded `SCHEDULER_REJECT`/`CHECK_REJECT` diagnostics. No rejected row or partial
summary is exported as successful.

## Validation and storage admission

Before runtime caller integration, hosted normal, UBSan and ASan tests exercise
the actual queue, selection, task-state and validator producers. They cover
ordered/aliased queues, opposite-direction moves, two selectors, priority
arrival, stale reservation, incomplete acquisition, reference versus reap,
snapshot consistency/refusal, exact handoff and independent queue progress.
Compiling mutants must fail the named property; build errors and host timeouts
receive no negative credit. Real thread concurrency is separate from a small
independent state model and from guest execution.

The focal population is three Q35/KVM/SMP8 and three Q35/TCG/SMP4 boots, plus
separate named fatal controls frozen before collection. Inherited current
obligations remain 39 ordinary boots, 13 conditions and 1,014 commands, all
17 native families, eleven scheduler positive/soak roles, 43 negative/control
roles, the seven task-state terminal roles, registry/accounting, topology,
GS/preemption, memory/clock and production readbacks. The selected-TSC SMP8
role keeps all eleven commands and all three workloads. No baseline ELF earns
current runtime credit.

Existing collectors, retention, transport and offline replay remain the
framework. Native four-GiB admission and the 64-MiB durable failure reserve
remain unchanged. Cleanup uses exact native replacements and explicit closed
duplicate lists; accepted logical packages, Git, candidates and failure bytes
remain available. Commit and final review ZIP follow complete functional
validation. Approval remains 6/13; this preparation does not authorize the next
remote scheduling mechanism or physical execution.

## Queue observation and admission debt

`scheduler_queue_snapshot` returns one copy under the selected Q. Invalid slots
and invalid queue ledgers preserve output. The laboratory `taskdiag runqueues`
receipt explicitly states `PER_QUEUE_LOCKED`; rows printed sequentially are not
a global atomic census. The independent decoder reconstructs membership,
reservation and generation sums from the raw counters and binds slots/APICs
to the boot inventory. Production contains the copy API and real queue state;
the verbose laboratory commands and prepared private members are excluded.

The two-worker independence fixture prepares all worker storage before release.
Each worker pins CPU identity with interrupts enabled, then uses a try-only
local Q admission with at most eight rendezvous rounds within the same fixed
three-second deadline. Each round publishes both admission outcomes. A BUSY
round releases every T/Q before its release barrier and the next admission;
it cannot wait for a Q ticket while holding the peer barrier hostage. Only a
round with both Q instances held may perform 32 enqueue/dequeue pairs per
worker. Both remain held until the two workers complete those pairs. A bounded
ADMISSION record reconciles attempts and BUSY refusals; exhaustion is failure,
and compare-exchange preserves the first error. Private members never
escape their Q and are destroyed only after full withdrawal. Failure is explicit
and quarantines fixture storage; five-second setup/cleanup bounds are fixed.

Class coordination is admitted before consuming quantum debt. This includes
the late-contention window after T/Q selection. A failed IRQ try preserves the
request and debt; a successor consumes it once. The coordinated selection-entry
check includes S, whereas the physical-transfer check still requires exactly
local Q and two T with no S. A deterministic real-C threaded test owns S at the
late window and rejects the mutant that charges first.

## Subject-specific local wait admission witness

The SELFTEST `cpulocal locks` command holds a preemption reference while it
checks that semaphore and timer waits reject the caller. Remote CPUs remain
active. A global count of prepared waits is therefore diagnostic information,
not an oracle for whether this caller was admitted. The command snapshots its
own ID/lifecycle before and after both actual wait calls. Both copies must be
running, on the same CPU/queue generation, with no active wait, membership or
transition. The unchanged wait generation rules out even a prepare/abort that
incorrectly returned ERROR. Scheduling count, IF and preemption ownership are
also checked. No task pointer escapes the copy-only API.

The historical global-counter oracle is retained with its failed guest record.
An actual-C two-thread counterexample supplies a legitimate remote preparation
between its observations. The corrected fixture accepts that interference and
still rejects own admission, stale identity, partial/refused snapshots, wrong
results and overwritten first cause. Host GS/IF and physical stack delivery are
controlled boundaries; this is not guest or physical-machine coverage. Failure
diagnostics name the first stage after all test locks have been released.



## Causal laboratory pressure

The production selector remains local-first with a bounded remote search.
A voluntary yield by itself is not a promise of migration. The migration
laboratory keeps its unbound worker population and samples, and uses one
SELFTEST-only pressure worker constrained by the existing diagnostic dispatch
field. It holds no spinlock, leaves IF enabled and suppresses preemption only
on the source CPU. The subject must actually resume elsewhere while that
pressure is live. Handles, source/destination slots, sample index and ordered
monotonic observations form the new `MIGRATION_PRESSURE` record. The parent
uses its original ten-second deadline across creation and completion; incomplete
workers retain quarantined storage. The record parser independently checks the
subject's sampled mask and rejects incomplete, foreign or inconsistent records.

TLB fixture overlap is separately insufficient to prove admission contention.
The first invalidation from each concurrent fixture participant uses one
caller-owned two-member rendezvous. The owner publishes the real request
identity and waits, with interrupts enabled and no pin/lock held, until the
peer observes a failed actual admission for that generation. Atomic state
updates have sixteen attempts; the request keeps its original one-second
clock/stall budget, with no restart. Completion precedes request retirement;
the fixture closes the pair only after both workers finish and identities and
spin counts reconcile. Epochs cannot wrap or rearm live storage. No pair pointer
enters an interrupt or future callback. All other requests remain unpaired.
The module, extra API and rendezvous are compiled only for SELFTEST; production
uses the unchanged request path. The existing trace schema and admission-spin
oracle remain in force. Hosted controls execute the real producer, wrapper and
fixture operation; privileged delivery is substituted and provides no guest
invalidation credit.

The request safety inventory retains the four common checked-clock sites and
their existing deadline/validity predicates. A schema-2 extension admits only
the exact SELFTEST-guarded paired-wait block and records its one additional
checked read separately. Historical source without that block retains its
original receipt shape. Source controls reject guard removal, unchecked reads,
deadline/regression/stall changes, extra calls and missing common reads; these
controls complement the compiled request tests rather than replace them.

## Transactional laboratory image export

The TLB fixture's image audit previously emitted callbacks directly while the
single-attempt observer could still reject owner/epoch changes. The callback
API retains that provisional contract. The fixture now owns one permanent
SELFTEST staging area under its existing invocation guard, with
IMAGE_WALK_TABLES leaf-run slots and STACK_OWNER_COUNT owner slots. Exhausting
either explicit capacity fails; it never truncates an accepted export.

Attempt callbacks only copy into that area. The existing bounded collector
makes at most four attempts, exclusively for TRANSIENT results. Each attempt
clears both private counts. Between attempts, the request-context check must
permit voluntary scheduling; no paging workspace, spinlock, pin or CPU-local
pointer survives. Stable violations, callback/capacity errors and denied
progress terminate immediately. The first diagnostic remains in the report.

After final validation, the fixture emits owners, leaf runs and RIGHTSSCAN
once using their existing schema. Slow output therefore cannot invalidate or
mix the already copied observation. Transport failure still fails the command.
The separate IMAGE_EXPORT/OBSERVATION schema-1 serial receipt binds invocation,
stage, status, attempts, first/last cause, owner/version/epoch and copied counts.
Current replay requires stages 0, 1 and 2 for SMP, or stages 0 and 2 for one
CPU, and reconciles their counts with the raw trace. It preserves the
historical candidate and its missing internal
diagnostic instead of inventing the specific guest interleaving.

The actual-C gate includes the real observer, walker, legal ownership writers
and current exporter, plus a real writer thread. Its transport/context/CR3
boundaries are explicit. Positive cases and compiling mutants cover rejected
attempt isolation, finite exhaustion, denied progress, stable root/permission/
guard violations, both capacities, transport refusal and post-capture writer
progress. Record mutations are separate from compiled-C and guest executions.

## Atomic diagnostic record boundaries

Local lock observations, lock statistics and timing-control records each use
one `serial_write_all` call including the newline. The existing reaper emits
its human-readable FREE message in separate calls. A complete diagnostic write
may therefore follow a known reaper fragment on the same physical line. The
decoder recognizes only the closed grammar of those fragments before an
admitted marker. It preserves the original stream, rejects multiple markers,
unknown record kinds or fields, and never joins split records or drops suffix
bytes. Command/VM/candidate framing remains independently mandatory. Decoder
controls have no compiled-C, new-VM or timing credit. The original rejected
entrypoint and the later corrected replay remain distinct receipts.

## Concurrent-churn snapshot consumption

The laboratory churn worker consumes typed snapshots without weakening the
collector. Only EXHAUSTED after exactly four attempts, with CHANGED or BUSY as
the first cause, a valid schema/stage/offset and no published metadata, permits
a pagination restart. All other errors terminate the worker. The rejected
page remains untouched and contributes no completed snapshot. Successful
pagination still requires complete coverage, no duplicate IDs and a common
registry generation across its pages.

The whole command permits at most `2 * (N + K) + S` refused calls, including
the terminal refusal. This budget is fixed from the requested finite population
before collection; it is not calibrated from observed duration and does not
claim a one-to-one mapping between events and refusals. It never resets after
a successful page or generation restart. At N=K=S=1000 it allows 5,000 refused
calls and at most 20,000 internal attempts on those calls. The existing
120,000 ms command deadline remains independent and unchanged. The existing
outer `timer_sleep(1)` provides progress after all snapshot protection is gone.

The forced boundary keeps its initial generation and target identity after a
refusal. A pending TARGET_REMOVED event is checked against the next accepted
observation before initializing a new pagination; the target must be absent
and the generation changed. That observation is discarded, and a subsequent
whole pagination must complete. A delivered removal is neither forgotten nor
counted as a completed snapshot.

Only the snapshot worker writes refusal accounting. Its release publication of
`snapshot_done` precedes the command's acquire and bounded atomic serial record.
`[REAPTEST][SNAPSHOT_OBSERVATION]` schema 1 retains first/last typed causes,
first identity, attempt counts, total refusals, retries, limit, exhaustion and
completed snapshots. Legacy CONCURRENT_CHURN output and predicates remain.
Replay requires this new receipt within the current candidate's command
envelope, checks the exact fields and budget, and keeps refused observations
separate from complete snapshots and registry-generation restarts.

`scripts/reap-snapshot-host.py run|verify --evidence <directory>` uses the
existing hosted runner and compiles the real command, scheduler, collector,
registry and queues. IRQ delivery, clock, sleep and privileged storage are
declared host boundaries. A real peer publishes READY tasks during observation.
The pending-removal case supplies an already delivered reaper completion; it
does not claim a full reaper or guest execution. Thirty positive executions
and twenty-four compiling mutants span normal, UBSan and ASan. Stable errors,
output preservation, finite exhaustion, progress, first cause, pagination and
refusal conservation have independent assertions. Record grammar tests have
separate synthetic counts and no C/guest credit. The original guest's missing
typed cause remains uncaptured even after these counterexamples pass.

## Stack-guard observation

The switch and reaper retain their existing complete guard predicates and call
sites. The 512-byte canary is compared using 64-bit integer copies and a bounded
byte tail, with no assumed source alignment or incompatible typed dereference.
Each copied word lies wholly within the guard. Every byte and metadata/idle case
keeps the original meaning. No guard-page mapping or stack lifetime changes.
Canonical code generation uses integer loads only. Hosted controls compare the
real C against an independent byte oracle for every bit at every byte, eight
alignments and both accessible-page edges; omit-tail, truncated-word and ignored
extent mutants must fail. Hosted profiling supplies local operation counts,
not guest performance or an excuse to change the functional deadline.
