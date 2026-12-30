# Task state serialization

## Design status

The design below was recorded before caller integration. The implementation
now follows these transactions. See [validation](validation.md) for the test scope.
The accepted registry, CPU-local accounting, two global queues, classes and
physical handoff are the baseline. Only task state serialization is in scope.

## Ownership inventory

`R` is the existing registry lock, `S` the existing global scheduler lock, and
`T` the embedded ticket lock of one task. The simultaneous blocking order is
object -> T (immutable identity order) -> S -> R. All task locks exclude local
maskable interrupts. Lifetime admission precedes touching an embedded lock.
Neither preemption exclusion nor a lifetime reference serializes remote state.

| Fields | Accepted baseline authority | Current authority and lifetime |
| --- | --- | --- |
| `id`, `lifecycle_generation` | R allocation, immutable after identification | Unchanged; the pair also identifies a task lock instance |
| `name`, `registry_list`, `registry_registered`, `registry_references`, `registry_ref_acquires`, `registry_ref_releases` | R | Unchanged; no T/S acquisition while R is held |
| `flags`, `task_class`, `quantum_default`, `cr3`, `stack_base`, `stack_owner`, `kernel_stack_bytes`, `kernel_stack_guard_bytes`, `kernel_stack_canary`, `kernel_ctx_bytes_est` | Private initialization, then immutable | Unchanged; current ownership, registry reference, locked registry view, or exclusive terminal claim protects storage |
| `state`, `on_cpu`, `current_cpu_slot`, `last_cpu_slot`, `schedule_count`, `quantum` | S | T + S for transitions; current-CPU reads require a pinned non-switching context; global S snapshots remain coherent because every transition still owns S |
| `list`, `queue_membership`, `deferred_ready` | S | T + S; queue choice and membership are still global |
| `wait_generation`, `wait_kind`, `wake_reason`, `wait_active`, `wait_object_key`, `wake_count`, `duplicate_wake_count` | S, with object-before-S preparation | Object -> T -> S for preparation; reference/current lifetime plus T -> S for completion and wake |
| `kill_pending`, `exit_started` | S writers and atomic current reads | T + S writers, matching atomic stores for the existing atomic reads |
| `cleanup_fn`, `cleanup_ctx`, `cleanup_started`, `cleanup_done`, `exit_reason`, `kill_requested_ns`, `kill_request_count`, `cancellation_points`, `cleanup_invocations` | Private initialization, then S transitions | T + S; callback/context ownership moves to an immutable local copy before releasing locks; callbacks run outside locks |
| `lifecycle_notify_started`, `lifecycle_notify_completed`, `lifecycle_notify_failed`, `lifecycle_notify_count`, `exit_started_ns`, `cleanup_completed_ns`, `zombie_entered_ns`, `zombie_since_ms`, `zombie_generation`, `reap_defer_mask_last`, `reap_claimed_ns` | S | T + S; notification is copy-only, outside locks |
| `reap_claimed` | S + R terminal gate | T + S + R claim, with explicit conversion of the reaper's sole synchronous reference; foreign references still prevent claim |
| `task_wake_timer_refs`, `timer_ref_acquires`, `timer_ref_releases` | S | T + S; timer references remain distinct from synchronous registry references |
| `rsp` | Physical switch under S, private initial stack | Physical switch under transferred T + S; no live task lock is freed |
| `kernel_stack_low_watermark`, `kernel_stack_guard_valid`, `kernel_stack_guard_failures` | Private setup and S observation | T + S for mutable diagnostics; guard bytes retain the stack ownership protocol |
| `runtime_ns_total` | Atomic total, local owning CPU writer | Unchanged. Tick accounting takes neither T nor S. Interval anchors remain fixed by the S-protected handoff |
| `test_ready_hold`, `test_cpu_plus_one` | Private setup and S, laboratory restrictions | T + S for mutation; existing laboratory restrictions remain; no production affinity |

The conservative field-site inventory includes all arrow accesses, including
same-named fields in other structures; the exact external `task_t` consumers
are inventoried separately. Current-task consumers read immutable identity,
stack ownership or the frozen exit reason. The synchronization test's direct
mutable-state observation must use a copied snapshot. Timer preparation uses
the exact prepared token, not an independent borrowed task pointer.

## Selection before physical handoff

The voluntary path must not wait for T while holding S. A bounded scheduler
reservation records a selected identity in the existing per-CPU scheduling
state, under S, without changing task state or moving its queue node. Another
selector treats this identity as already assigned to that CPU. This is a
synchronous selection transaction, not affinity or another runqueue.

The selected task is pinned through R before S is released. Current execution
and IF=0 protect the outgoing task and CPU identity. Both task locks are then
acquired in `(id, lifecycle)` order, followed by S. The transaction revalidates
the owner CPU/APIC, current task, reservation, queue membership, state and
class priority before detaching or publishing anything.

Reservations are bounded to one per discovered CPU. Priority can only advance
from idle to normal to interactive: at most three candidate acquisitions per
decision, fixed before testing. A newly eligible higher class replaces a lower
reservation; equal-class arrivals append behind the already selected node.
No normal task is committed because an interactive lock is difficult to obtain.
The source inventory must corroborate that an unexecuted reserved READY task
cannot become blocked or zombie: cancellation is cooperative, membership is
reserved, and its lifecycle reference prevents removal. A violated invariant
is a typed structural refusal, never an unbounded retry.

The IRQ/deferred path cannot leave a reservation requiring a blocking cleanup.
It instead performs one closed nonblocking pair attempt while S remains held.
The pair is ordered by immutable identity. Failure releases every acquired T,
leaves queues/state/debt unchanged, retains `need_resched`, and releases S.
The validator must admit this exact try-only surface, verify its held set and
reject a blocking task acquisition under S. A successful try creates no reverse
blocking edge. No other caller receives this exception.

These two paths received actual-C causal tests before caller integration. The
reservation path specifically covers a new interactive wake, competing CPU
selection, stale reservation/identity, and all priority promotions. The try
path covers first/second-lock misses, IF/count restoration, no lost request and
continued CPU-local accounting. Neither path skips a busy interactive task.

## Typed lock transfer

A physical switch owns exactly S and the distinct outgoing/incoming T locks.
The transfer records both task identities, lock instance generations, owner
CPU/APIC, physical sequence and stage. The preemption count is derived from
this verified set; increasing an assertion alone is insufficient. The validator
must corroborate the same complete set, without clearing held entries.

R, object locks and external preemption references never cross `switch_context`.
The destination validates the physical token before state publication, closes
the outgoing accounting interval on its owning CPU, publishes the incoming
identity, transfers diagnostic contexts, and releases exactly the certified
locks. IF remains off until all local work ends. A returning task never uses a
CPU-local pointer or guard from the CPU on which it previously departed.

## Wait, cancellation and terminal ownership

Prepare owns object -> current T -> S. Its token explicitly owns T and S after
the legitimate non-LIFO object release. Abort balances both. Commit transfers
those protections into the selection protocol; the existing timer node,
absolute deadline, generation and pending wake are never replaced by a retry.
An on-CPU prepared wait during reservation remains represented by its exact
current task and wait generation. Wake sets the existing `deferred_ready` state;
finish consumes it once. A reader must distinguish this certified transition
from an impossible off-CPU or unowned wait. No artificial spurious timer result
or sleep/deadline restart is permitted to solve selection contention.

Registry lookup pins a task, releases R, then obtains T and S. Mutable flags
are revalidated there. Reap walks a bounded registry population using references,
checks all existing safety/grace conditions under T + S + R, and converts only
its own final reference into a terminal claim atomically. It then releases S/T,
retires the lock instance and frees resources outside locks. Failed claim keeps
the ordinary reference to be released normally. No task lock survives free.

Global copy-only snapshots may retain S + R as a coherent observation barrier:
every mutable state writer still owns S in this intermediate implementation.
Individual snapshots and transitions additionally exercise T. Accounting totals
and complete CPU buffers retain their separate atomic/local protocol. There is
no remote accounting writer and no blocking task acquisition in a tick writer.

## Validation and resource plan

`task_state_result_t` distinguishes invalid input, stale identity, closed
admission, a busy try, missing ownership, overflow, a live instance and invalid
transfer. Failed acquisition preserves the output. A failed second try releases
the first lock and its preemption reference before returning. Lease and registry
generation overflow are explicit failures. Production uses the same ticket
lock; validator metadata is additional debug authority. Its bounded instance
capacity is 1,024 existing object instances plus `STACK_TASK_SLOTS` plus
`HOBBYOS_MAX_CPUS`, currently 2,592, rather than a new task admission limit.

Snapshot schema 2 appends a transition kind/generation. A current task may be
in the narrow prepared-wait or completed-exit interval only when the same CPU's
token identifies that task/lifecycle and its corresponding generation. A
foreign, incomplete or inconsistent token yields `TASK_TRANSITION_INVALID`;
the invariants and selftest consumers reject it. This does not make an arbitrary
on-CPU zombie or sleeping task valid. A bounded reap scan reports the observed
population; it does not claim a simultaneous global membership snapshot.

The gate interface is `plan|host|build|focal|regression|production|fixtures|verify|report|all
--evidence DIRECTORY [--scratch-parent DIRECTORY]`. Only `focal` accepts
`--role`, whose choices are the frozen named inventory. The six principal roles
execute migration, local CPU/lock checks, `taskdiag task-state`, topology, `ps`,
clock and lock statistics. Seven separate KVM/SMP8 terminal roles reject inverse
order, missing lock, wrong lifecycle/task, missing/extra reference and duplicate
finish. Failed roles remain failed; a runtime correction creates a successor
population. `report` exposes incomplete obligations and `verify` requires every
current obligation plus the inherited native gates.

The duplicate-finish fixture injects one switch. Its outgoing task can resume
on another CPU after its state ticket is released and before the original
finisher reaches the injected duplicate. The caller therefore allows one fixed
one-second drain with IF enabled and no protection held before declaring a
missing rejection. It does not retry the switch, change a production deadline
or inhibit the original finisher. A controlled actual-C two-thread interleaving
reproduces the former premature caller panic in all three compiler modes; the
current fixture reaches the intended duplicate-finish rejection. Separate
scalar-clock cases prove the drain budget, and a compiling omission mutant
reinstates the premature rejection.

The current task-state focal has three observed CPU roles: probe, remote holder
and ticket contender. It requires an actual queued ticket, eight accounted
ticks with quantum debt retained, state-try misses and registry lookup progress.
Eight separate lifetime rounds reconcile external references through kill/reap
and physical return migration. Class-wide lock statistics and that causal ticket
observation are separate populations. The predecessor registry focal continues
to hold the global queue lock and has its own unchanged authority.

Allocation completion alone does not establish that a worker waiting on a
timer has resumed. Before the holder can mask IRQs on the BSP, the contender
publishes a separate readiness acknowledgement with preemption disabled and
IRQs enabled. Its lifetime reference and observed CPU remain stable through
the subsequent ticket wait. This avoids depending on a BSP timer wake after
the holder masks that timer. The three-second experiment budget is unchanged;
no task placement is imposed. The contention receipt is schema 2 and requires
this acknowledgement as well as the actual queued ticket and three distinct
observed CPUs. The predecessor failed receipt retains schema 1.

Before guest collection the gate must freeze a complete launch inventory, not
just an aggregate estimate: six principal focal boots (three KVM/SMP8, three
TCG/SMP4), separate controls and terminal roles, the 39/13/1014 ordinary matrix,
all seventeen native families, eleven scheduler positive/soak roles, 43 existing
negative/control roles, the selected-TSC SMP8 eleven-command role, inherited
topology/GS/locks/memory/snapshot tests, and production/readback. Shared roles
count as one VM. Added terminal commands require explicit plan entries.

Hosted tests compile actual task-state, validator, registry and scheduler code
with only privileged seams replaced, in normal/UBSan/ASan. Real threads test
lifetime and selection races. Compiling mutants must fail named properties;
compile errors, timeouts and resets are not causal credit. The independent
state model does not import the production transition implementation.

A reaper invocation stops admitting task tickets after claiming the existing
sixteen-object batch. It releases and destroys each embedded state lock before
retiring the claimed stack and task storage. An unrelated later task ticket
cannot delay an already full batch. The remaining zombie count is a copy-only
S/R observation: S serializes every state writer and R protects list lifetime.
It takes no task ticket and calls neither the clock nor cleanup. The batch
bound does not waive any lifetime, grace, guard, handoff, timer or ACK condition.

The hosted batch regression publishes eighteen actual terminal tasks, retains
an external reference to the last, and observes real ticket admission. Sixteen
must be freed before the seventeenth ticket; the unexamined backlog remains
visible, and the external reference still blocks the last claim. Mutants that
delay batch release or lose the unexamined backlog fail those exact predicates.
This deterministic boundary test is distinct from guest scheduling progress.

The laboratory reaper snapshot observer sizes its ID storage from the central
stack-owner bound, not one creator's target. It rejects a larger reported total
and checks capacity before every comparison or append. Its actual C worker is
tested with independently generated unique, duplicated, oversized and
understated populations in all three hosted modes. The preserved earlier
out-of-bounds reproducer establishes an observer defect; it does not identify
the guest's uncaptured task-allocation failure branch.

The initial durable free space was below 100 MiB. Native retention may retire
only explicit temporary duplicates after byte-exact archived reconstruction
proof and open-user checks. Accepted ZIPs, parts, Git, raw failures and essential
inputs remain. A fresh storage admission precedes builds, guests and packaging;
the established four-GiB scratch and 64-MiB durable reserve are not reduced.

## Historical consumer receipt and AST representation

The workload revision serializer explicitly includes optional empty AST fields
when the installed Python interface supports `show_empty`. Older parsers retain
their original complete representation. Function signature, decorators, exact
source and plan bytes, and the permitted function-body changes remain checked.
The receipt format is named separately from the installed parser version.

The original registry/accounting receipt and its exact before/after inputs are
retained under `history/registry-accounting-consumer`. Replaying that accepted
change grants no current workload credit and does not require inventing its
historical calibration failure in a fresh campaign. Missing, additional or
changed historical inputs are rejected. The current selected-TSC workload must
still complete its own eleven-command plan.

The formatting tests execute the installed Python parser and a separate model
of the newer omission default. They reproduce both historical projection hashes
and detect omission, signature and unauthorized source changes. A formatting
interface model is not an execution of a second Python interpreter; the receipt
records that limit explicitly.

Runtime clock diagnostics are whole `serial_write_all` records. Fragmented
reaper text can precede them on the same physical line. The decoder admits
only the known reaper fragment grammar before the three runtime record kinds;
the command envelope, complete field sets, provider/epoch and numerical
predicates remain mandatory. It does not join split records, remove suffixes,
accept unknown prefixes or hide duplicate markers. Synthetic framing controls
are separate from the raw guest replay and provide no boot or clock authority.
The original beginning-of-line refusal and its unchanged capture remain
available; correcting this consumer does not require a new runtime candidate.

## References and limits

Consulted on 2026-10-24: Linux 6.6 [reference lifetime rules](https://www.kernel.org/doc/html/v6.6/core-api/kref.html)
and [lock validation concepts](https://www.kernel.org/doc/html/v6.6/locking/lockdep-design.html),
and GCC 15.1 [atomic operations](https://gcc.gnu.org/onlinedocs/gcc-15.1.0/gcc/_005f_005fatomic-Builtins.html).
These support acquiring a reference before losing lookup protection, tracking
one logical class across instances, and avoiding C data races. The actual
protocol must be proved against HobbyOS producers and callers. No Linux code is
copied. Comparative timing and physical execution remain separate authorities.

## Bounded workload recorder

The measurement-only accounting buffer holds 65,536 intervals per CPU. This
is the smallest power of two covering the existing 30-second completion
budget plus three-second work window at the unchanged nominal 1-ms tick.
It is a finite storage bound, not a qualification of interrupt cadence or a
permission to extend a deadline. Overflow still increments `dropped` and
rejects export. Event and reference capacities remain unchanged. Production
does not allocate the recorder.

`concurrency-recorder-host.py` compiles the real recorder and exporter under
normal, UBSan and ASan builds. Controlled IRQ, CPU, clock and serial boundaries
exercise the preserved SMP24 counts, the independent 33,000-interval budget,
exact capacity and overflow for HPET, KVM and TSC identities. An independent
decoder checks every exported interval. Three compiling mutations test small
storage, lost overflow accounting and accepted incomplete export. These are
36 hosted cases and nine causal mutant executions, with no guest or clock
qualification credit. The task-state gate composes collection and raw replay.

## Calibration refusal and finite continuity

The current clock decoder can reconstruct a global rate-selection refusal
from every exported local interval. It checks complete participant coverage,
the pre-publication stage, the unchanged error bounds and the absence of a
common admissible integer frequency. A reason code alone is insufficient.
Feasible intervals labeled as a global rate refusal are rejected by controls.

An explicit schema-2 successor applies only to an attempted native-boot prefix
with at least one qualified boot followed by a fully proved rate refusal. It
binds each original VM/boot/candidate and raw capture, retaining the complete
prefix with zero credit toward the new series. Exactly three new boots must
qualify source 4 with the same candidate, CPU count and commands. Only one
successor population is admitted; no automatic retry, relaxed qualification
or changed host placement is permitted. The historical schema-1 contract
remains distinct. This harness protocol changes no clocksource implementation.
