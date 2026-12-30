# Software timers on the arming CPU

## Publication and readiness

The bootstrap CPU prepares permanent, independently aligned storage for every
discovered slot with a CPU-local area before AP startup. Each association is
written once before runtime publication. Storage for a missing slot is inert.
The first active CPU does not freeze membership. An unbound or unadmitted area
cannot arm or poll. A qualified local interrupt requires global activation,
the verified periodic LAPIC, clock selection, the scheduler handoff and the
local preemption gate. The last three local prerequisites are certified by
the acquire read of irq_bootstrap_cpu_irq_ready. Boot probes are excluded.
An executing slot must match GS, its associated base and the physical LAPIC ID.
APIC IDs are independent of slot numbers.

Callback and timeout allocations precede local capture. After saving and
clearing IF, select the current CPU and keep IF clear through publication and
unlock. The object lock adds one preemption reference. A migration before this
interval selects the new CPU. Later migration leaves the timer at its owner.
The bootstrap delay fallback has no node. Ordinary arms before readiness fail,
clear any output and free the unpublished allocation. A special boot case
permits an admitted BSP task to stage a pending sleep during the first
voluntary handoff, after global clockevent activation and the BSP LAPIC
proof. The reaper must block before bootstrap idle can resume and complete
that handoff. Polling still requires the full runtime gate. Zero delay is due on
the next successful poll. Arithmetic overflow or exhausted identity fails
before linking. Zero length sleep retains the existing voluntary boundary.

## Identity and ownership

Handles remain two unsigned 64-bit values. The low 16 bits of ID and the high
16 bits of generation independently encode owner slot plus one. The other 48 bits
in each are monotonically issued local counters starting at one. The first
unrepresentable value permanently refuses new assignments. No free-list
address participates. A zero field, malformed owner tag, missing association
or unready owner is INVALID. A well-formed obsolete pair is NOT_FOUND.
A caller obtains permanent storage by the checked owner tag before locking.
Only under that one lock may it examine a node.

Insertion into the ordered pending list publishes a fully initialized node,
including the target pin when applicable. Order is ascending absolute
monotonic milliseconds, FIFO on equal deadlines. Cancellation that unlinks a
pending entry owns its reference and storage exactly once and returns
CANCELLED. Claim transfers the head to the tail of the base's claimed FIFO.
Both claim and detach for dispatch happen under the same lock. A claimed
or actively dispatching identity returns ALREADY_CLAIMED. The dispatcher
publishes the copied identity before unlock and holds sole ownership of
the detached node. It clears the active ID with release ordering after
the callback or wake, pin release and deallocation. The next owner tick
cannot nest in the IF-clear dispatch. A cancel reads the ID with acquire
ordering under the same base lock as its publication. It never accesses
detached storage. No return other than a successful pending removal grants
the caller permission to dispose of a callback context on its own.

One pass makes one nonblocking acquisition attempt, claims at most eight
due heads and dispatches at most one oldest eligible claim. A future head
ends the scan. Busy, budget exhaustion, and a laboratory hold all preserve
outstanding work at that owner for subsequent ticks. Newly due entries
cannot bypass eligible claims. There is no cross-CPU FIFO. A targeted
laboratory hold separates its claims so other tasks can still time out.
Lab state has bounded observation windows and no production dependency.

## Lifetime, ordering and callbacks

Every timer lock is a distinct instance of LOCK_CLASS_TIMERS. Lock ordering
is object, identity-ordered task state, slot-ordered runqueues, coordination,
registry. A preliminary registry reference is released from registry locking
before acquiring task state. No path requires two bases or enters a base
from a scheduler transaction. Sleep admission precedes allocation. The
interruptible prepare checks the original identity, cancellation and the
single object reference. Abort unwinds a prepared failure. Acquire the pin
before publishing, drop the object before committing the wait, then restore
the original IF. A non-timeout winner attempts asynchronous cancellation.
The synchronous token alone may reference a task. Timer nodes copy task ID,
lifecycle generation, wait generation and wake reason. Reclamation uses
the task's full timer reference count and existing lifecycle, delivery,
stack and retirement guards, including dispatch outside a queue.

Call the scheduler after unlock. WON and NO_MATCH complete the obligation,
with NO_MATCH counted stale. REFUSED and FATAL preserve the pin and terminate.
A later wait does not move the old pin. Exact global admission, the bounded
registry preimage try before coordination, remote delivery, physical finish,
idle selection, affinity and migration policy remain unchanged.

Callbacks run in owner interrupt context without any timer lock. They may
arm a new callback or cancel a handle, including their own. They cannot
sleep or wait for cancellation to synchronize. Other owners can run at once.
USB root callbacks consume immutable ticket and port cookies under the
hotplug lock, checking generation. Hub polling consumes its own ticket.
Both enqueue work after releasing that lock. DPC uses its queue lock and
signals after unlock. Hub rearm is worker-owned. The migration alarm signals
a static semaphore with quarantine on ambiguous cancellation. Cancellation,
pair and backlog fixtures use single-use generation tickets. The backlog
fixture reserves storage before pinning its two cohorts to one owner and
keeps IRQs enabled while waiting for claims.

Callback publication can precede dispatch retirement. The backlog probe
checks all sixteen handles and tickets at callback completion, preserves
the first global sample of linked claims and active dispatches, then
requires both counts to reach zero within the same ten-second budget.
Each base contributes one locked observation. Claim is irreversible and
the release of the dispatch identity follows deallocation. An empty
observation on each owner therefore covers its earlier claims. New work
may arrive later, including during the scan of other bases. The focal
consumer still requires global linked depths of zero, eight and zero at
entry, readiness and completion.

## Observations and interpretation

Use the original monotonic sample once per LAPIC handler. Each local
observation counts qualified ticks, completed polls, busy refusals, explicit
laboratory pauses, regressions and the latest timestamp. The global
BSP_LAPIC record continues to count BSP maintenance ticks, the BSP's own
completed software polls and deferred service passes after service release.
Early global attempts, foreign global work, invalid owner identity and
regressions are errors. AP boot probes earn zero service credit. No tick
increments the monotonic clock. Shell, xHCI polling and keyboard repeat
share one BSP owner. HPET Timer0 remains quiescent.

Armed, cancelled, claimed and dispatched count publish, pending removal,
transfer and completed delivery. Duplicate cancel counts valid misses and
claims. Pins acquired and released count actual scheduler operations, with
duplicate and failed releases fatal. Allocation failure can precede owner
capture. Pending and claimed depths count linked nodes. Diagnostic readers
take one lock at a time and sum all instances. These samples have no common
instant. Use an individual task pin, protected queue transition, ordered
event or explicit rendezvous for a simultaneous property. Live retirement
requires each sampled claim to leave dispatch and an additional poll.

Report all timer instances in the same validator class. Rank wait_total
first, retain contended and try_failed under the same workload windows.
An already nonleading baseline supports only persistence of that ordinal
criterion. Different builds and virtual machines supply descriptive
observations. Physical work remains with the maintainer.

The guest evidence joins the boot and handler status to ordered checksummed
records. Record the actual arming slot and APIC, handle, owner, physical
dispatcher, task and wait identities, allowed mask, first publication,
wake reason, resume CPU and APIC, reference balance and retirement. A
singleton requires identical local slots throughout. Broad subjects allow
scheduler-selected destinations within the mask. Count every BSP dispatch
of an AP timer as a violation, regardless of resume CPU. Require a peer
operation inside a held-lock interval and AP completions inside a BSP
software pause while global maintenance and services advance. UP has no
peer evidence. Oversubscribed SMP24 supplies functional coverage only.
