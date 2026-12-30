# Non-preemptible RCU and task lifetime

The accepted input is 252fdd39. This is a flat, boot-fixed protocol.
Only the production task registry uses it.

The current SELFTEST contention command is `taskdiag registry-contention`.
Its records use `[RCU][CONTENTION_CPU]` and `[RCU][CONTENTION]`; the workload,
three measurement windows, child lifetime protocol and deadlines are unchanged.
The locked-capture reference adapter selects `HOBBYOS_REGISTRY_LOCKED_CAPTURE`.
Historical `registry-c3` captures retain their original bytes and explicit
legacy Python reader; new collections use the technical command and tags.

## Ownership and order

* Boot verifies the online count, CPU-local bindings and scheduler readiness
  of each slot after the AP barrier. A permanent aligned bank stores slot
  and APIC separately, outside the 128-byte GS area. Start the protected
  service task before enabling readers. Fail boot on incomplete setup.
  Early private creation, idle publication and rollback need only R. No
  early asynchronous removal is permitted.
* Task and maskable IRQ readers save IF, acquire a C2 pin and then resolve
  local identity. Change nesting with local interrupts excluded. Restore
  incoming IF for the body. No block, migration, GP wait, raw pointer escape,
  NMI, exception or unbound reader. Exit drops the pin last. A nested
  interrupt observes the interrupted depth. Only depth zero may acknowledge.
  No shared counter, allocation or global lock on this path.
* The single service task starts consecutive periods. A sequentially
  consistent announcement follows the withdrawal and submission via
  coordinator release/acquire. With IF clear the owner reads the announced
  generation at a zero-depth boundary, then publishes that exact ACK.
  Entry at zero checks before any pointer fetch. Last exit checks after
  the final use. Tick after local qualification, idle before halt and
  completed physical arrival after Q/T release are additional boundaries.
  No remote scan of depth grants credit. An IRQ waking an already halted
  CPU runs the same entry protocol. A periodic local tick supplies progress
  without a switch. Staying idle is never counted as a switch.
* The coordinator compares **each** ACK to the current generation. No
  simultaneous empty interval is required. An access before the owner's
  ACK happens before completion through release/acquire. An access after
  that ACK sees at least the withdrawal via the announcement and owner
  program order. A reader crossing announcement delays its own ACK until
  last exit. The IF-clear intervals serialize local IRQ entry against both
  cases. Stalls report outstanding slot/APIC pairs once per period and do
  not affect membership, the deadline, storage or completion.
* The RCU coordinator is a leaf after R. It serializes reservation,
  cancellation, publication, generation assignment and FIFO removal.
  No allocator, scheduler, clock, serial, notification or callback inside.
  Per-CPU queues have a fixed capacity including reservations and running
  work. Reserve identity and generation headroom before claim. A reservation
  carries the original queue across migration. Submission commits a fresh
  queue sequence and a period strictly after publication. New submissions
  during an active GP target its successor. No inline execution.
* Use a permanent node through FREE, RESERVED, QUEUED, RUNNING and FREE.
  The dispatcher retains the running node until the callback returns.
  Execute a finite round-robin budget in task context with IF enabled.
  No synchronous wait by the service task. Callbacks may submit another
  node. The worker sleeps on a semaphore when empty and revisits pending
  work after a short scheduler wait. Progress assumes admitted CPUs run,
  finite critical sections and eventual task service.
* A barrier copies all published queue tails in one coordinator interval
  and waits for the matching completed prefixes. Reservations have no
  publication yet. Detached callbacks remain in the prefix. Later work
  cannot extend it. An empty barrier requests no GP. Synchronize requests
  a fresh GP even when a previous one is active. Both require IF enabled,
  a blockable non-idle task outside the dispatcher, zero external pins and
  the runtime handoff. Timed sleeps use existing wait admission, prepare,
  commit and abort. Generation, sequence and depth exhaustion refuse before
  admission. Diagnostic-only totals saturate.

## Registry inventory at entry

The full file and line inventory for the accepted source is retained as
preflight/sites.txt. Functions below are in core unless qualified.

| Surface | Critical callers and lifetime |
| --- | --- |
| task_registry_identify, publish, unpublish | scheduler_cpu_init_common, thread_create_ex_handle and scheduler_validate_task_identity. Private stack binding precedes registration. Stage the tail under R until guard release so a failed READY enqueue or selftest rollback exposes no pointer. |
| get_id via scheduler_reference_id | scheduler_request_kill including cmd_kill and modal cancellation, task timer acquire/release, wake by identity, scheduler_snapshot_task_by_id, test hold/observe/mask and zombie fixtures. Preserve T/Q/S, reason and generation checks after the pin. |
| get by handle | scheduler_snapshot_task_by_handle, voluntary selection reservation, wait-list wake, wake delivery reservation, scheduler_registry_test and direct hosted callers. Lookup and ordinary put require no R. |
| scheduler_registry_find and task_registry_delivery_try/put | Remote IRQ drain borrows a descriptor pin with one R try. After ordered T/Q/S/R tries and preservation, attempt admission once before claim. Keep it through cell release and actual pin decrement. Selection diagnostics inspect a reservation under R. Physical finish consumes its original completion pin in a separate transaction. |
| scheduler_reference_put and scheduler_task_leave_reference | Balance selection rollback, wait/wake, kill, timer, observer, stack report, scan and cleanup exits. No timer, cleanup or transport callback gains a borrowed pointer. |
| scheduler_registry_population and scheduler_reference_after | Stack usage and bounded reap scans carry an ID ceiling across acquisitions. Resolve the next ID inside RCU and take its own pin. |
| capture, validate, put | task_observation_collect_at_cut, scheduler_snapshot_tasks, ps, TASKMAN, taskdiag and churn tests. Pin the page before the marker. Drop RCU before any T/Q copy. |
| identity, rename and names | scheduler_registry_test, scheduler_set_task_name, scheduler_fill_snapshot_impl and exit notification. Copy a complete name with per-object serialization. Writer and boot diagnostic views under R can still copy directly. |
| claim_reference and destruction | scheduler_reap_zombies, periodic reaper and explicit laboratory scans. The zero-pin claim API is for private tests. Only the sole-pin conversion is used for production. |
| Independent references | scheduler_runqueue reservations, scheduler_selection, timer nodes in timers.c, wake intents and delivery cells, current execution and wait tokens keep their existing guards. |
| Hosted adapters | scheduler-registry-accounting, task-state, per-cpu-runqueue, task-lifecycle, remote-wake, idle-pull, stack-scheduler and observation fixtures must preserve the gate they exercise when reclamation becomes asynchronous. |

## Publication, observation and reclamation

R serializes append, unlink and rename. Only forward links are read under
RCU. Initialize storage before release-linking. Readers acquire-load each
successor. Release-splice on removal, leaving the old next link intact.
Appends only add at the tail. Removals only skip forward. A reader prevents
recycling of every visited dynamic slot until exit. Stack slots plus idle
slots bound the number of distinct objects reachable in one walk, even
while a writer replaces the head, last member or singleton. The permanent
sentinel is the only end marker. ID, lifecycle and flags are immutable.

A short IRQ-excluded per-object admission gate is terminal in the order.
It takes no further lock and admits no callback. It serializes synchronous
count, cumulative counts, closure and complete name copies. R alone no
longer stabilizes a count. A pin checks open membership and identity
inside the gate while RCU protects storage. A put uses the owned storage
directly. The reaper takes the same gate under T/Q/S/R and consumes its
one reference together with closure. An intervening pin causes ordinary
deferral. An open zero permits new pins. A closed zero never does.
Lookup and reference telemetry is sharded by CPU. Sample releases before
acquisitions and derive the difference. The result is an upper bound on
in-flight work at the middle of the scan and is exact at rest. R retains
coherent membership and publication totals.

The remote drain cannot wait at this gate. Its last try transfers the
existing delivery pin into a local token bound to the current R lease.
BUSY leaves the descriptor pending. After success only existing ownership
checks and bounded commit operations run under the gate. The ordinary put
and put_locked APIs can wait and are excluded here. See the delivery
boundary in remote-wake.md for the exact ordering and failure paths.

Membership and observation are distinct monotonic versions. An in-progress
writer invalidates a racing page. Rename advances only observation. The
collector uses scratch pins, unwinds every failed attempt and publishes
only after membership validation, T/Q first preimages, common time and
accounting projection. Only CHANGED and BUSY retry, at most four attempts.
Keep the bounded R try for paired selector preimages before S. T/Q and
the observer's C2 pin protect separate concerns from RCU. Render only
copied rows, with existing sorting, offsets and truncation.

Reserve a permanent retirement node before irreversible claim. A failed
reservation preserves the registered zombie. Keep every existing zombie
age, cleanup, notification, timer, transport, queue, CPU, stack, generation
and accounting guard. Submit after releasing the exact guards. At most
sixteen claims per scan. The typed owner is exclusive retired storage,
never a future lookup right. After GP completion, revalidate invariants,
destroy T in a narrow irqsave scope, restore IF, retire the stack and free
the object. The claim count includes pending and running frees. Only
completed frees increase reaped. A stalled reader retains all bytes.

Laboratory checks that certify physical release first require every subject
to have disappeared. They then sample free_inflight under S. Closure and
the increment of that counter are in the same S transaction. The sample
therefore includes claims awaiting publication, pending grace periods and
destructors still running. Timer and placement tests keep their original
deadlines and individual stack retirement records. Absence alone remains
the predicate for stale lookup, membership change and grace eligibility.

The dispatcher formats each FREE message in bounded local storage before
a single serial write. It holds no scheduler, registry or RCU queue lock
during transport. This diagnostic precedes stack retirement. Completion
requires the physical retirement and free witnesses described above.

## Measurement protocol

C3 runs eight NORMAL actors on the eight measured slots. The coordinator
observes one arrival from each actor after its first operation and before
releasing any remaining operations in each window. A phase permit and
the round-robin creation turn use distinct semaphores per actor. Only the
coordinator polls, and failure releases both kinds of wait on every slot.
There is one 45-second coordination deadline. Completion still requires
the retirement of all eight actors and their 32 children. The arrival
check demonstrates overlapping work lifetimes. It makes no claim that
two particular lock acquisitions occurred simultaneously.

Report the fixed operation populations, refusals and direct per-slot
registry lease deltas. The exclusion interval around each individual
lookup pair or four-entry page includes its releases. The wider lock
statistics include controller traffic, interrupts and writers. Preserve
those counts separately, including the 32 common cuts and the TASKMAN
check. The parent and current measurement use identical workloads and
different page acquisition APIs. The serial observations of superseded
boots have no credit in this comparison.

The creation token does not serialize the background reaper. Keep the 32
children alive on per-actor semaphores until the last mapping is installed.
At the existing cleanup checks, release each four-child cohort. Require
the 40 unique handles, exact exit counts and the complete set of stack
retirement CRCs and CPU acknowledgment masks within the command. The
cohorts separate mapping installation from retirement for this workload.
Use the independent lifecycle, allocator and scheduler churn workloads
for overlapping creation and reclamation.

The SELFTEST kill sweep accounts for reaped workers only after absence
and an observation of no pending or running frees under S. The same
condition closes the kill fixture before releasing its result storage.
The bounded waits, repeated kill requests, accepted counts, cleanup
deltas, full return status and original sweep record fields are retained.
The sweep formats a bounded row before one serial operation. Even after
these workers finish, unrelated callbacks may write retirement messages.
