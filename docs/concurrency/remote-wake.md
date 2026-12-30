# Per-CPU remote wake delivery

This design extends the accepted wake and reschedule protocols. The only
destination writer of READY for a remote wake is the destination CPU. A winner
can return before that insertion. Execution can still occur on a different CPU
through the existing bounded synchronous selector.

## Ownership and entry points

| State or caller | Lifetime, context and result |
| --- | --- |
| semaphore signal and input push | Object lock, possibly IRQ. The first linked match wins once. Only NO_MATCH adds a semaphore permit. The input item stays in its object. |
| timers and identity wake | Timer dispatch or task context. The timer pin remains separate. ID lookup pins under RCU and object admission, leaves the read section, then validates lifecycle and wait under T. NO_MATCH is stale, REFUSED leaves the wait intact. |
| cooperative kill | Task context. Cancellation stays pending across an earlier winner. An interruptible wait can have one CANCELLED winner. Cleanup and notification waits before ZOMBIE remain valid. |
| thread_wake and thread_wake_one | Synchronous borrowed lifetime or linked lookup. Void and boolean paths rely on structural capacity. Invariant or exhausted identity failures remain terminal. |
| prepare abort | Still under the original object, T, local Q and S before commit. No producer can have accepted that generation. |
| scheduler_wake_enter | Current or pinned lifetime, T, only the calling CPU's Q, then S. T protects wait fields, S protects wait links, statistics and admission. Local Q excludes the common-cut marker. |
| scheduler_finish_switch | Only the local Q and the exact two T cross the switch. Current replacement publishes an atomic resident class. Complete a departure after releasing the transferred set. |
| scheduler_wake_complete | A fresh T, local Q and S transaction honors the original destination and reason. It transfers the pre-existing pin or retires it on local insertion. |
| destination drain | IF clear, one local owner. Borrow an existing delivery pin under try-R, release R, try T, local Q, S and R in order, then try object admission once. Reverse partial releases on BUSY. The selection exception is unchanged. |

The occupancy fact is an atomic scalar written by the CPU that installs
current, including bootstrap idle. Its acquire observation at the winner
selects online last CPU unless it hosts a non-idle INTERACTIVE, then the
waker. A missing last CPU falls back to the waker or retained domain. No
remote current pointer provides placement authority. A writer preserving a
current task's preimage owns that exact T, which every replacement also
requires. The drain copies the preimage name directly under R, which
excludes rename. RCU name readers use object admission. No additional
snapshot attempt or clock sample is introduced.

## Five boundaries

1. Reserve the permanent cell and a registry reference before consuming a
   deferred or remote wait. Structural and numerical checks precede the
   winner. A partial failure returns the reservation and any pin.
2. Under T and S, commit the reason, wait generation, immutable destination
   and unique winner, and unlink the wait. A departure is ineligible until
   physical finish. An eligible remote INTERACTIVE contributes to pending
   admission under S until the same S transaction that installs availability.
   No valid winner can subsequently be withdrawn.
3. After releasing scheduler locks, store the value descriptor and publish
   its destination bit with release ordering. Only then arm the dedicated
   notification. A paused producer leaves other cells independently usable.
4. An acquire observation by the sole drain permits inspection. Check the
   cell and the complete task intent, preserve the first preimage and
   reserve object admission before claiming one bit. A BUSY item keeps
   its bit. Other indices can progress in rotating order.
5. With T and the destination Q, commit one FIFO tail insertion, generation
   change, class transfer and READY. Release exactly the pin and cell owned
   by this winner before releasing T. There is no cross-producer FIFO promise.

A live non-idle task owns one of STACK_TASK_SLOTS (1536) distinct task stack
slots. It cannot enter another wait before completing this one. Index a
permanent value cell by that exclusive slot. The stack provides an index
only. Cells contain no task address. A queue has 24 aligned 64-bit words,
one bit per possible live subject, in permanent kernel storage initialized
before online release. Even all admitted CPUs targeting one queue can have at most
1536 different active subjects. Cell generations are nonzero, nonrepeating
winner identities, distinct from per-task sequence, wait, lifecycle and source
queue generation. A copied older token has no right to clear a later bit or
release a later pin. Duplicate requests terminate before reservation. A live
cell inconsistent with its own pin is corruption and cannot be silently skipped.

The runqueue reserves its final STACK_TASK_SLOTS generation increments for
already admitted wakes. Check task generation and destination class count,
generation and insertion counters before admission. Ordinary mutations cannot
consume the reserved tail. New admissions close before that tail is used up.
Each real member needs at most one insertion and enqueues are bounded by queue
generation. Neither counter exhaustion nor invalid transport is recoverable
after commitment. No ordinary saturation, heap allocation or sender wait for
the owner is required.

## Delivery admission and retirement

The drain resolves the descriptor under the first R try. Only the sole
destination can return that reference. Its acquire count load observes
liveness without entering the object gate. R excludes unlink and rename
but an RCU reader can still own `registry_busy`. With T/Q/S/R held,
`task_registry_delivery_try` performs one acquire exchange. BUSY leaves
the bit, cell and generation, destination, identity, reason, pin, pending
class, task state and any valid preimage intact. Unwind R, S, Q and T in
reverse order, releasing only acquired guards on earlier failures. Charge
one attempt, retain the debt and rearm under the ordinary drain rules.
No success is signalled. The shared budget also covers idle revisits.

Success validates the identity, open membership and reference accounting.
The stack token binds the already counted pin to this R lease. It spans
the bit claim, READY insertion, exact generation release of the cell and
the decrement in `task_registry_delivery_put`. The claim commits ownership.
Insertion makes the task runnable under Q. After the decrement and release
accounting, invalidate the token and release admission before R. T excludes
a second wait, R excludes unlink and the gate excludes a competing pin or
terminal claim. Cell release cannot recycle the task or its stack slot.
The reaper still requires terminal eligibility, closure and a grace period.

Inside admission the success path only checks existing ownership, eligibility
and capacity, updates the queue and task records, releases the cell and
retires the pin. It acquires no lock, waits for no peer and performs no
allocation, output, callback or class scan. Invalid admission releases any
newly acquired gate before reporting failure. Broken invariants are terminal.
There is no recoverable exit after reservation. Update pending counters,
refresh INTERACTIVE availability and plan notifications under the same S
after leaving admission. Signal after unlocking. Local completion retains
its ordinary pin return. No class decision can interleave these updates.

The hosted gate cases pause real identity access outside R, including a
collector at an active cut. They cover both classes, idle, an uncontended
control, early claim, a leaked pin and the old blocking return. The linked
reader follows calls and tail branches from the compiled drain through
the actual reference decrement and gate release in both build roles.

## Notification and progress

The descriptor bit, the IPI latch and the local scheduling decision are
distinct. Each publisher increments a monotone diagnostic sequence and
exchanges a binary latch with acquire/release ordering. Only the zero-to-one
publisher submits. Receiver exchange to zero acquires the preceding release
chain. A later exchange elects another sender even if its sequence was
allocated earlier. SUBMITTED only counts transport. The existing one
pre-trigger retry, indeterminate failure handling, EOI and vector priority
remain intact. Every remote class needs delivery, including NORMAL during
INTERACTIVE execution.

The hard handler records drain debt. A bounded pass at an eligible outer
return, deferred check, voluntary entry or idle uses only tries. A local guard
excludes reentry. All lanes in the first traversal precede a possible
second look. Only idle with zero progress and a nonempty first pass uses
that second look. The shared bound remains eight claims or failed tries,
at most two circular scans, no lock across attempts. An empty idle decision
cannot retire the notification while the inbox still owes work. Persistent
contention reaches the next eligible deferred check with interrupts enabled
between idle passes. It retains its own deferred reason. Only a switch in the
actual D1 epilogue earns the no-tick IRQ witness. Empty inspection occurs after rearm. A racing publication is
either observed or covered by an interrupt. The final IF-clear idle check
includes bits, unfinished service and notification. No spinning on holes,
self-interrupt chain, synthetic tick, quantum debit or change to maintenance
service is required. Typed pending rows remain blocked or sleeping with their
original source domain until insertion. Reaping still needs all terminal
conditions and zero foreign references.

At a stable cut, requests equal stale requests plus refusals plus winners.
Winners equal READY publications plus departures, uncompleted finish work
and remote obligations. Published descriptors equal consumed descriptors
plus visible work. In-flight producer and consumer steps must be counted
separately. Coalesced notifications have no one-to-one relation to tasks.

## Storage and ordering in the tested image

The compiled layout records a 72-byte value and an aligned 64-bit
generation in each 80-byte cell. The permanent pool takes 122,880 bytes.
Each 64-byte-aligned inbox takes 256 bytes, including its 192-byte bitmap.
The 32 inboxes and one pool use 131,072 bytes in total, excluding task
and notification metadata. Static initialization and the scheduler setup
precede online release. A valid early publication before IRQ readiness
stays visible for the first eligible voluntary or idle inspection.

The task lock and S serialize reservation against a competing winner.
The cell CAS acquires the previous generation's release to zero. The
value is ordinary memory with one writer before bit release and one
reader after bit acquire. Atomic modifications of the same word preserve
concurrent lanes. The destination clears only the matching bit with an
acquire-release read-modify-write. It finishes using the value before
releasing that generation, even if the producer has yet to account for
the publication. Neither the relaxed publication statistic nor a later
send result controls visibility. The cursor, drain guard and service
request belong to the destination with local interrupts excluded.

At a quiescent observation with no incomplete ownership transfer,
delivery pins equal winners minus READY insertions. Remote admissions
minus remote READY insertions count outstanding remote obligations.
An admitted departure may still own a pin without a bit. A consumer
may also have cleared its bit before retiring its pin. The stopped
reader checks committed relations only outside an active writer and
uses the captured generation and intent for each published bit.

Requests and winners stop at exhaustion. A wake serial cannot enter
a new generation by wrapping. The per-destination publication and
consumption counts are bounded by global winners. Repeated BUSY and
budget exits saturate. A stale request never owns a live cell. A
failed pin acquisition rolls back the reservation before unhooking
the wait. Callers with explicit refusal preserve the generation and
reason. For a non-refusing caller, an invalid lifetime or exhausted
counter is terminal. Submission failure after the single permitted
pre-trigger retry, or an indeterminate delivery, is terminal without
retracting a potentially consumed publication.

## Observations

The seven dedicated deliveries required real coalescence with both
producers returned inside the same queue lease, then two separate READY
publications and resumptions. The additional forced xAPIC load boot
`a18128da-7f04-4d68-b5a3-97fd82a538fa` observed D1h on CPU 1
for task 21 and the matching handoff without a timer or accounting
tick between the required markers. All four load workers progressed.
See the [physical comparison](c16-executor-closure.md) for remote resume times.
