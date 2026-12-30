# Task identity through wake, exit and removal

The scheduler already discovers task identities under the registry R.
T serializes mutable task state, Q protects membership and current, and S
owns class admission, wait links and lifecycle statistics. An object lock
precedes T. Multiple T locks follow immutable identity and Q locks follow
slot order. R follows S when nested. A lifetime reference obtained first
under R crosses the gap to T after releasing R. A reference protects
storage. Its owner must still validate mutable state before acting.

## Selection during a common cut

The previous try-only selector called the blocking preimage filler. With
an active cut the first writer copied a name by taking a ticket on R. A
hosted switch from idle with a concurrent observer caught that acquisition
before assignment. Its recorded distance was zero. The observation proves
a blocking acquisition path without measuring a stall.

The marker activates the cut only while holding all initialized Q locks.
The selector already owns the local Q and both T locks when checking the
active epoch. If inactive, a new marker cannot get past this Q until the
decision is complete. If active, scheduler_try_observe_selection tries R
once for both names and preserves the two first rows through the existing
epoch admission and user counter. A cut may finish during this interval.
The epoch recheck prevents stale admission and another activation still
requires the local Q. R is released before class admission under S.
On BUSY the uncommitted pair unwinds, the scheduler retains need_resched,
and idle returns through STI/NOP. It cannot charge pending ticks, move a
task, reserve a candidate or sleep on this refusal. CPU-local elapsed-time
accounting still runs at entry. Voluntary blocking, exact local Q and two
T transfers and mandatory finish remain separate.

The source predicates live in scripts/runqueue_codegen.py. Run
`python3 -B scripts/task-lifecycle-host.py plan` for the finite case list
or use `run --evidence NEW_DIRECTORY` and `verify --evidence DIRECTORY`.
The suite uses the actual scheduler and linked registry, selection,
accounting, state, observation and lifecycle implementations. The original
host supplies privilege, stack, switch, time and allocation boundaries.

## Production and consumer inventory

Source paths in the table are relative to kernel/src. Scheduler helpers are
in core/scheduler.c, registry operations in core/task_registry.c. A handle
means (ID, lifecycle generation). The separate zombie generation identifies
an exit event. A wait generation arbitrates one wait on one handle.

| Operation and actual callers | Identity and lifetime | Protected state and authority | Decision and observable result |
|---|---|---|---|
| thread_create_ex_handle, initial idle setup | Private allocation until publication. task_registry_identify allocates two nonzero monotonically increasing counters under R. | New task and stack owner are initialized before publication. T, Q, S and R serialize publication and READY insertion. | Successful publication exposes a handle. Failed enqueue unwinds publication. UINT64_MAX is the final identity, zero permanently refuses further allocation. Default kernel threads lack KILLABLE. |
| scheduler_reference_id, task_registry_get_id, task_registry_get, scheduler_snapshot_task_by_handle | R searches registry_list, increments registry_references with an exact handle, then releases R before T. | ID-only calls select the registered object at lookup. A handle additionally tests lifecycle. The matching put checks identity and acquisition totals. | Missing or claimed storage cannot be borrowed. STALE rejects another lifecycle. Overflow gives no reference. Direct snapshots return false without publishing on a miss. |
| cmd_kill in shell/commands/cmd_kill.c and modal worker cancellation in core/modal_ui.c | scheduler_request_kill resolves a synchronous ID to a reference. The worker was published with a handle and IDs are never recycled. | scheduler_wake_enter takes T, waker-local Q and S. scheduler_request_kill_locked checks flags, state and exit_started. S covers accepted/request statistics and wait links. | Invalid ID, absent, protected, zombie, exiting, non-killable and already pending are distinct in that order. Acceptance stores kill_pending with release ordering, records time and count once and attempts CANCELLED on the active wait. An undeliverable required wake is fatal. Reference and guards leave before output. |
| task_cancel_requested, task_cancel_point, thread_exit and thread_exit_normal | Current execution owns its task across preemption and migration. No pointer to a CPU is cached by the caller. | Flags are immutable after publication. Acquire reads of exit_started and kill_pending pair with release stores. | A checkpoint exits cooperatively once. Callers include sem_wait, drivers/timer.c sleep, drivers/keyboard.c, core/input_router.c and modal worker/caller paths. A racing normal exit resolves pending kill under T. A task holding resources must release them or arrange cleanup before cancellation. |
| scheduler_wait_admit, scheduler_prepare_block_interruptible, scheduler_prepare_block | Current handle, expected object pin count, synchronous block token. Callers include core/semaphore.c, core/input_queue.c, core/timers.c and thread_block. | The object precedes T, Q and S. IF remains clear. Validate running ownership, object depth, wait fields and generation headroom before changing the generation, state, kind, key and wait link. | Interruptible prepare tests pending in this same transaction. CANCELLED consumes no wait. Generic prepare admits an existing pending request. A newly accepted kill can win an already active generation. Generic thread_block accepts the resulting CANCELLED return. It does not force exit. |
| scheduler_abort_block, scheduler_commit_block, scheduler_begin_wait_selection, scheduler_complete_wait | A prepared token stays synchronous on the owner's stack through commit or abort. | Abort removes the link and restores running ownership under the prepared transaction. Commit releases the object as its caller requires, hands off under the scheduler protocol, then checks current identity and generation on return. | No residual prepared token. Signal, timeout and cancellation map to the winner. The wait is cleared once. A semaphore can restart a spurious result. Preparation errors and refusal do not count as elapsed waits. |
| sem_signal_detailed, scheduler_wake_one_waiter, scheduler_wake_task_by_identity, kill and timeout | Object queue head under coordination or a reference to the exact existing task. Resolve the identity again when T is acquired. | T, local Q and S guard the wait transaction. Check handle, generation, active state and prior reason. Before withdrawal, reserve transport capacity and a registry pin for an asynchronous winner. | scheduler_wake_task_locked commits one wake_reason and wake_count. NO_MATCH records an obsolete/duplicate wake. A refused operation retains the live obligation. A later kill can remain pending after a signal. exit_started alone never rejects a live wait. |
| synctest oom in shell/commands/cmd_synctest.c, timers_test_sleep_oom and timer_sleep_request in core/timers.c | Current handle and stack-local receipt. Only the SELFTEST wrapper passes a receipt to the shared sleep path. Allocations on every other path receive NULL. | A real blockability check and admission precede allocation. Handle snapshots take R for lifetime then T. The timer lock protects the node census and pending list transitions. No timer lock spans a scheduler snapshot. | The failed allocation publishes no wait. A valid refusal needs both the allocation receipt and an error, unchanged wait generation and reference counters, no owned nodes or refs, and conserved global pending count. Receipt and status are both retained. |
| timers_arm_task_wake, timer_sleep_interruptible, timers_cancel and timers_poll_at in core/timers.c | A node holds handle, wait generation and task_ref_held. A scheduled callback retains no task pointer. The task timer reference is distinct from a temporary registry lookup. | Arm under timer ownership and the prepared state or acquire by identity. Cancel and dispatch arbitrate node ownership. Delivery occurs after dropping the timer lock. | timer_release_task_ref_or_panic consumes each node's ownership bit once. Release validates the lifecycle and balanced timer counts. Even a stale timeout returns the old pin. A current-generation check here would strand a reference. A context refusal is terminal and cannot be counted as stale. |
| REMOTE, scheduler_remote_drain and scheduler_wake_consume | The descriptor carries handle, wait and wake sequences, source generation, slots, reason and cell generation. Its outstanding reference remains owned until consumption. | Publication uses the waker's local Q. MPSC release precedes the notice. Consumer briefly tries R to locate its pinned object then tries T, destination Q, S and R in order. Recheck live descriptor and preserve preimage before claiming the cell. | BUSY retains the obligation. The unique consumer publishes READY and releases cell and reference once. Notification coalescing and CPU acknowledgement track service, without extending task lifetime after consumption. No remote Q ticket on the producer. |
| DEPARTURE, scheduler_finish_switch, scheduler_wake_complete | An on-CPU winner owns a reserved cell and delivery reference. No second task pointer travels with the intent. | The physical handoff transfers exactly the local Q and two T locks. Finish establishes off-CPU COMPLETION. After releasing the transferred set the completion transaction reacquires T, local Q and S and verifies the handle and stage. | Local completion publishes and releases the pin. Remote completion transfers it to the descriptor until drain. Completion accounting ends once. A READY publication cannot overlap the old on-CPU owner. Pending eligible INTERACTIVE work still participates in exact admission. |
| thread_exit_with_reason, wrapper return and cooperative cancellation | The executing task owns the lifetime until the physical departure. Each callback may return on a different CPU. | Under T, Q and S fix reason and start, detach cleanup_fn and cleanup_ctx and mark cleanup started. Outside the locks invoke cleanup. Reacquire current CPU and state, record completion, allocate zombie generation, copy the name under R and start notification. | Duplicate exit is fatal. The notification event contains the copied owner, runtime and generation. After returning reacquire and validate the current owner, completed cleanup, running state and absence of wait links. Failure to publish records failure and stops before terminal success. |
| task_lifecycle_publish_exit in core/task_lifecycle.c and modal_ui.c worker_cleanup and lifecycle_listener | Exit event by value, fixed listener slot generation and in-flight count protect callback context. Modal recovery identifies worker and session by owner handle and token. | Listener lock checks the event, recent duplicate generations, snapshots active listeners and increments in-flight counts. It is released before invoking callbacks. Modal session recovery and context completion use their own ownership. | An unregister during a callback retires the slot but reports busy. Slot identity is checked again on return. Primary cleanup and lifecycle recovery cannot both close the same owner. The modal caller waits for completion and resolves cancellation after the worker. |
| Terminal commit and physical finish | The same exiting handle, with cleanup and notification complete. | Close the current accounting interval once and publish terminal state under T, Q and S. Current CPU and on_cpu remain protected until the physical switch. | ZOMBIE can be visible while still executing. A repeated kill cannot start another exit. The outgoing task is never returned to the ready FIFO. Pending ticks belong to the receiving CPU's actual owner. Idle adds no fabricated execution or quantum. |
| reaper_thread_entry and scheduler_reap_zombies | scheduler_registry_population takes a count and ID ceiling under R. scheduler_reference_after chooses the least surviving ID above a moving cursor up to that ceiling, then tries the exact handle outside the enumeration guard. | A read-only T/Q inspection of a live member admits no writer. A ZOMBIE retains its reference across reacquisition of T, Q, S and R and a second state check. | A lost lookup consumes a visit. New identities, later eligibility and unvisited backlog can wait until the next scan. This is a bounded passage, not a simultaneous population sample. Repeated registry searches can take quadratic work. |
| task_reap_mask_with_reference_locked, task_registry_claim_reference | The single scan reference is converted to exclusive ownership under R. The guard checks the exact pointer and handle still in the registry, balanced accounting and precisely one reference. | Check terminal reason and generation, exit times, cleanup and listener completion, no CPU/current/slot, membership, links, deferred state or intent, no other registry or timer reference, valid RSP and guard, no prior claim and adequate uptime in ms. | Grace is an independent policy test. Holds, running/current and outstanding references defer. Impossible terminal combinations cause a structural fault. Success removes the registry entry and prevents further lookups, increments claimed and free_inflight, and clears the scan reference. |
| Final release by the winning reaper | Claimed pointers stay in one private synchronous batch. | Release R, S, Q and T before task_state_destroy. No next task ticket after the sixteenth claim. The batch rechecks terminal invariants, calls kernel_stack_retire on the bound task and lifecycle, then kfree outside those guards. | Stack invalidation and TLB acknowledgements retain their own quarantine and late-completion rules. The FREE text is emitted before retirement and is insufficient evidence of return. Finished frees are debited against free_inflight under S. No CPU notification count substitutes for a task pin. |
| scheduler_snapshot_task_by_id and scheduler_snapshot_task_by_handle, modal_ui and lab consumers | Reference under R, then read-only task transaction, then put. | T and the known Q stabilize one copy. Name copy uses R. Project the current owner's runtime at the sample. | One copied row or false without publication. No reservation, wake, kill or interval charge. The copy carries no task pointer, guard or transferable lifetime. Legacy stack_base is an opaque address field. Neither it, RSP nor wait_object_key authorizes dereferencing an object after release. |
| scheduler_snapshot_tasks and task_observation_collect_at_cut | Registry list order, offset and capped capacity. R prechecks the entire page and takes every reference before returning the count, total, generation and observation counter. | Allocate outside the observer pin. For nonempty pages prepare the workspace, briefly hold initialized Qs in slot order only to activate epoch and sample, then release them before copying. Preserve the first row on writers and read under each T transaction. Revalidate membership including renames, project intervals and close the epoch. | Restore IRQ state between rows while the observer remains pinned. Drop every reference before publishing the accepted rows. Only CHANGED and BUSY retry within four total attempts. First status, stage and handle survive exhaustion. Structural, capacity, clock and release failures never publish a partial page. Zero-capacity probes and out-of-range offsets return the corresponding count metadata. |
| shell/commands/cmd_ps.c and cmd_taskman.c | Each call owns its copied buffer. No task ownership crosses a page boundary. | ps verifies probe versus page generation, total, offset and expected size. TASKMAN model_capture uses taskman_model_capture_from_source with a separate four-iteration growth loop. Each successful page supplies its own count, sample and generation. | On producer failure the consumer refuses the frame. Truncation is explicit, accepted rows sort by PID, and percent CPU uses deltas. USER=Root, AFF=Any and MEM~ retain their meanings. V1 paging, refresh 50–2000 ms and ESC remain unchanged. Selecting a row has no kill action. |

### Which lists are traversed

* Identity lookup, names, publication, withdrawal, the bounded reaper and
  snapshot population use the R list. The reaper's cursor order can differ
  from publication order. TASKMAN and ps sort the accepted copies.
* The object wait list is a list of eligible waiters. A selected identity
  is checked again after acquiring state. The wait link and the ready
  queue link cannot be consumed independently for the same generation.
* scheduler_queue_first and class accounting inspect members of a known
  Q for runnable work and eligibility. The remote consumer visits inbox
  cells with explicit identities. Neither builds a census for kill, reap
  or observation. The common-cut marker visits queue locks, never members.
* CPU scans for current or idle ownership, class targeting, boot census and
  scheduler_validate_runtime_invariants are distinct from discovery.
  scheduler_validate_task_identity checks registry uniqueness. SELFTEST
  holds, bounded test binding and pressure workers are laboratory
  observations and never supply a production lookup.
* The listener slot array, recent generation ring, deferred timer nodes
  and claimed list carry event or timer ownership. None is a task registry.

## Causal validation map

The new group is scripts/task-lifecycle-host.c with its executable plan
in scripts/task-lifecycle-host.py. It uses the inherited CPU-local GS,
interrupt and stack boundary host. CPUs are logical test slots. Every
positive creates a killable task through thread_create_ex_handle and
finishes with one cleanup, notification, claim, retirement and free.
A fixed clock advances 11, 7 and 13 microseconds to distinguish the
18-microsecond notification sample from 31 microseconds at terminal
commit. Those are synthetic accounting inputs, with zero tick injection.
The allocator remembers the live allocation for retirement assertions.
Workers receive a handle or a rendezvous event. No callback gets a saved
task pointer. Physical instruction execution and TLB completion need
the separate guest proof.

| Scenario or retained group | Production boundary and causal predicate |
|---|---|
| normal-pending, pull-kill | STALE leaves the destination untouched. Invalid, absent, protected, non-killable and duplicate requests remain distinct. A real peer obtains a waiting T ticket during a transferred assignment. It can publish only after destination ownership. Normal exit resolves the accepted kill. |
| pre-cancel, uninterruptible, generic-cancel | Compare cancellation before interruptible preparation with generic admission, a timeout after pending and a fresh cancellation while a generic wait is prepared. Verify token, generation and queue link. |
| abort, departure | A peer contends on T after preparation under the object lock. Abort closes links before acceptance. Commit allows exactly one reason, a pinned on-CPU intent and one completed off-CPU publication. Timeout cannot replace cancellation. |
| before-notice | Stop the producer after release publication. Wrong lifecycle misses. Inspect exact cell, owner, generation and pin. A new kill and timeout cannot replace the signal. Drain, retire, deliver the delayed notice and consume one result. |
| callbacks | Actual cleanup and listener block before terminal commit. A peer wakes each wait. The caller returns through two real selections on different logical CPUs. The earlier timer loses wake arbitration but its reference alone prevents reap until the original handle releases it. |
| on-cpu, two-reapers | A real peer attempts a scan before physical finish and observes the exact CPU mask. Another scan distinguishes a shared lookup from grace, challenges a stale claim, then pauses after removal and lock destruction. A second reaper, lookup and page miss the removed task while free_inflight is one. |
| oom-arm, oom-cancel | A second pthread arms or cancels a real callback between wait admission and allocation on the subject. The failing call alone receives an allocation receipt. The actual command checks the owner and the pending list. Forged deltas, missing acknowledgment, cross-task injection and the original global equality have distinct controls. |
| snapshot-exit, snapshot-busy | While an observer owns a common cut, another CPU tries idle selection with R available or held by a third CPU. The latter must refuse without taking a ticket or losing the request. After actual migration, kill, accounting and exit, a pin alone defers free. The original READY row survives removal and a later page observes the changed population. |
| snapshot-churn | A peer renames under R once per activated epoch. Four membership changes exhaust one producer call without replacing any output byte. Stable first, last and beyond-end pages then check generation, truncation and distinct identities. |
| exit-twice, notify-failure, bad-intent, bad-wait | Reentrant exit, a duplicate event generation and two deliberately malformed terminal states must panic at the named guards. No malformed terminal task is used as a successful lifecycle. |
| per-cpu-runqueue-host-current, task-state-host-current, reap-snapshot-host-current | Reader-only reaper, actual full batch of 16 before a contended next task, backlog, owner/lease, workspace reuse, accounting and typed refusal controls. Snapshot report adapters preserve first cause. |
| scheduler-wake-host-current, scheduler-wake-producers-current, scheduler-wake-lifetime-current, remote-wake-host-current | Winner, cancellation, capacity refusal, linked wait, reservation lifetime, producer order, drain contention, cell generation and wake completion. |
| idle-pull-host-current, global-class-host-current, reschedule-ipi-host-current, reschedule-irq-host-current | Class admission, bounded idle probes, assignment, try failures, interrupt return and notice acknowledgement remain independent witnesses. |
| scheduler-entry-host-current, async-completion-host-current, local-lock-witness-host-current, local-migration-host-current, request-pair-host-current, tlb-image-export-host-current | Entry identity, exact transfers, completion, locked local observations, migration, request ownership and teardown export. |

Each compiled mutation has an explicit SIGABRT and a case-specific
assertion or panic. An unrelated signal, timeout or build rejection
receives zero credit. The caller-source controls independently reject a
blocking R entry, ignored BUSY and omitted incoming preimage. The hosted
case for that last omission requires the pre-migration row even after
the peer has left the CPU. Cases are counted once across the three modes,
independently of how many times the same population is replayed.

### Allocation failure under timer activity

The previous global next-allocation flag let an unrelated allocation
consume the failure. The old check also required two unqualified
snapshots of the entire pending list to have equal size. An unrelated
callback could legitimately disappear in between. The rejected guest
only reported the failing command, so neither interleaving is attributed
to that particular boot. The old binary reproduced both in controlled
experiments with real pthreads, the timer list, scheduler and handler.

The new injection is synchronous and belongs to the admitted sleep.
Only the test wrapper supplies a pointer to a local receipt. No pointer
is stored in a timer node or sent to a deferred consumer. The ordinary
entry passes NULL. The receipt is false until the allocation boundary
returns the simulated failure. Other errors cannot substitute for it.
Before and after the call, the current handle must still describe an
on-CPU running task with no active wait, wait kind, wake reason or live
timer reference. Its generation, acquisitions and releases must match
across observations. The separate timer census must find no pending,
claimed or wrongly owned node for this subject. An abort after preparing
a real wait would have changed the wait generation.

The global check compares the two locked pending counts, adding all
admissions and subtracting claims and pending cancellations. It rejects
counter regression, overflow, underflow and an unexplained node. It
requires exact equality in quiescence. The separate ordering fixture,
which can forcibly cancel a claimed test node during recovery, cannot
supply a successful concurrent sample. The original test workloads are
unchanged. The four-CPU scheduler transactions in TCG and KVM bind the
caller record to a validated command CRC, sequence and zero status.

## Scheduler closure matrix

The following rows refer to the accepted commits for design history.
All measurements and controls here use the current build input
`d7b9f82563c11f1b9c355648649f83e92337d0959f8973a7d25fa0eb2705d808`.
The full aggregate and the named readers cover different portions of
the same evidence. A reader adds no guest boots.

| Criterion and accepted design | Current witness and decision | Scope and limits |
|---|---|---|
| CPU-owned queues, state and registry (7ebce606, e01b948d, 3685b292) | The inherited queue and task readers verify independent operations on separate queues, blocked acquisition and exact physical ownership. T stabilizes the selected task. Ordered Q protects current, membership and moves. Only the local Q and two exact T locks cross a physical switch. | Local progress and bounded selection have direct witnesses. S still arbitrates global class admission, wait links and aggregate state. Independent Q operations need no global traversal. |
| Wake, notice and return (5b9e6075, 9592702f, aaa7e889) | Six targeted wake records preserve the winning generation through departure and off-CPU publication. Each of seven delivery boots observes three producer returns and three resumptions. The loaded xAPIC role binds publication, vector D1h, dispatch on interrupt return, unchanged timer and accounting counts, and zero rescue. | These selected subjects did not need the next tick for service. This supplies no universal microsecond deadline or measured speedup. No destination Q acquisition was added to MPSC production. |
| Global demand and accounting (dbce12b9) | Seven guests bind one new settled generation to an all-CPU census, a direct interrupt-return switch and stable timer and accounting counts. C cases cover post-admission debt, FIFO, failed reservations, stale delivery and acknowledgment. The owner closes the running interval. | The 5/20 ms quanta remain unchanged. xAPIC class load proves NORMAL progress before and after its INTERACTIVE window. A census is tied to its observed interval. |
| Migration, wake, cancellation and removal | The independent lifecycle reader joins seven pulled tasks and six departing tasks to a unique complete stack retirement by boot, task ID and lifecycle. Every required CPU acknowledges that request. The hosted tests above force kill while the transport or the assignment owns the task and check exact reference return. | The guest records show real movement and lifetime closure. Deterministic overlap with kill is established by the C cases. No single guest trace is presented as evidence of all interleavings. |
| Quiet idle (66831fad) | Seven boots prove one quiet attempt, actual movement, one new completed handoff and the same task at selection, arrival and resumption. Timer and IPI counters stay unchanged. Busy registry and available registry controls exercise a live observation cut. | A quiet pull has no notification debt. BUSY preserves the service request through STI/NOP. Only quiet exhaustion permits the existing STI/HLT protocol. There is no fairness claim under permanent contention. |
| TASKMAN, lookup, cancellation, cleanup and reap | The inventory and C cases above cover the registry population, claims, reference categories, callback ownership, batch and cut. Each SMP8 scheduler run in KVM and TCG verifies 5,000 timeout races, 100,000 unique creations, 500 timer loops and concurrent churn with 2,000 removals, 1,000 snapshots and a retired boundary target. The native gates cover the V1 consumers. | Pages remain copy-only with a four-attempt producer bound. The reaper pass has its own ceiling and cursor. UI selection has no cancellation authority. No new human visual review is recorded. |
| Lock order and contention | The current validator, terminal controls and source checks enforce object, ordered T, ordered Q, S, R and the closed Q to try-T exception. Both selection preimages use one try-R before taking S. The table below gives the actual ranks and metric. | The functional lock-order gates passed. The comparative criterion and any update of the accepted locking rules remain for review. |
| Production, forced xAPIC and regression | Production readback, role exclusion, stack and protected-byte checks accompany 39 ordinary boots of 26 commands at 2 GiB, 17 native families and all 11 positive and 43 negative or control scheduler roles. Separate xAPIC class and IPI loads use four workers and 4,000,000 iterations. Interrupt bring-up, clockevent, task, scheduler, synchronization, kill, reap, input and modal gates remain in the aggregate. | SMP24 is functional under oversubscription. High RAM exercises placement. Neither is a hardware timing result. No physical run was authorized. |

### Scheduler lock observations

The original diagnostic table sorts by **accumulated wait** in ns.
Each row below gives S at the after-snapshot and the difference between
the two snapshots bracketing one command. A rank is one plus the number
of classes with strictly greater wait. Ties share a rank. Leaders list
every class at the maximum. V/I/U counts valid, invalid and unavailable
wait samples for S inside that window. Acquisitions, contended entries
and failed tries are separate event counts for S inside the window.

| KVM8 boot | Workload | S cumulative ns | Rank | Cumulative leaders | S window ns | Rank | Window leaders | V/I/U | Acquired | Contended | Failed tries |
|---|---|---|---|---|---|---|---|---|---|---|---|
| Standard 1 | wake-churn | 43121450 | 2 | cpu-runqueue | 37487275 | 2 | cpu-runqueue | 262105/0/0 | 262105 | 437 | 4027 |
| Standard 1 | cpu-batch | 88127840 | 2 | cpu-runqueue | 35121024 | 2 | cpu-runqueue | 211115/0/0 | 211115 | 513 | 3179 |
| Standard 1 | mixed-priority | 142187849 | 2 | cpu-runqueue | 47918855 | 2 | cpu-runqueue | 326983/0/0 | 326983 | 890 | 6086 |
| Standard 2 | wake-churn | 43764124 | 2 | cpu-runqueue | 37233962 | 2 | cpu-runqueue | 259680/0/0 | 259680 | 462 | 7100 |
| Standard 2 | cpu-batch | 84494283 | 2 | cpu-runqueue | 33810313 | 2 | cpu-runqueue | 208759/0/0 | 208759 | 387 | 2915 |
| Standard 2 | mixed-priority | 142630896 | 2 | cpu-runqueue | 50527638 | 2 | cpu-runqueue | 339416/0/0 | 339416 | 1185 | 7451 |
| Standard 3 | wake-churn | 19230860650 | 2 | cpu-runqueue | 18527474320 | 2 | cpu-runqueue | 456925/0/0 | 456925 | 20868 | 753526 |
| Standard 3 | cpu-batch | 25385440850 | 2 | cpu-runqueue | 5274961830 | 2 | cpu-runqueue | 130458/0/0 | 130458 | 6400 | 211033 |
| Standard 3 | mixed-priority | 32925447890 | 2 | cpu-runqueue | 6728663260 | 2 | cpu-runqueue | 168308/0/0 | 168308 | 9293 | 269778 |
| TSC | wake-churn | 46602869 | 2 | cpu-runqueue | 40801379 | 2 | cpu-runqueue | 257635/0/0 | 257635 | 774 | 16833 |
| TSC | cpu-batch | 90218381 | 2 | cpu-runqueue | 36548613 | 2 | cpu-runqueue | 231525/0/0 | 231525 | 489 | 5722 |
| TSC | mixed-priority | 145747877 | 2 | cpu-runqueue | 49824593 | 2 | cpu-runqueue | 343076/0/0 | 343076 | 850 | 8871 |

S leads or shares first place in 0 of 12 cumulative after-samples
and 0 of 12 within-command differences. S is below the leader in all these after-samples. This is evidence for the observed ranking only.
These are four boots, each with eleven commands and three timed workloads.
The TSC row group uses the distinct qualified native source. Standard
rows identify repetitions in the lock-statistics directory. The lifecycle
record reader preserves every class delta, snapshot sequence and boot
identity. Export, instrumentation and background work share each interval.
The source labels the comparison NOT_AUTHORITATIVE. Without comparable
paired measurements the data do not establish that contention fell by
a particular amount or that S has moved down from an earlier baseline.
The response and accounting evidence retains its own functional scope.
