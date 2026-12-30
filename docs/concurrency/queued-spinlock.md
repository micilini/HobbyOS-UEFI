# Queued spinlock contract

The [field inventory](queued-spinlock-inventory.md) records the ticket
implementation at 282b4487c8e9dff793be4c7dcf152211bfe56dc7. This design
uses a per-lock admission order and a linked queue of reusable wait nodes.
There is no live backend selection. The implementation is original.
The preemption, validation, scheduler, object lifetime, remote wake, clock,
task, placement and local timer contracts in this directory still apply.

## Representation and legal states

The only synchronization field is a naturally aligned uint64_t at offset
zero. Production size and alignment are eight bytes. Validation adds a class
at eight and a generation at sixteen for a total of 24 bytes. All word accesses
are full-width. BSS and the class initializer both start idle.

| Bits | Meaning | Domain |
|---|---|---|
| 0 | O, actual owner | 0 or 1 |
| 1 | W, reserved pending position | 0 or 1 |
| 2..7 | reserved | always zero |
| 8..23 | T, last published node | zero or 1 + 4 * CPU slot + index |
| 24..35 | P, next position allowed to publish | modulo 4096 |
| 36..39 | reserved | always zero |
| 40..51 | D, outstanding admissions | 0 through HOBBYOS_MAX_CPUS |
| 52..63 | A, next arrival | modulo 4096 |

CPU_SLOT_INVALID lies outside the existing range. The 2048 possible slots and four
indices encode 1 through 8192. No APIC ID is used as an array index. An
outstanding request is either the owner, ordered but unpublished, pending,
a queued participant, or a direct waiter. An owner can briefly finish
detaching its node before returning to the caller. Same-lock recursion
including an interrupt of a waiter is illegal. A waiter or owner cannot
migrate. Physical transfer stays on the CPU. Unbound boot contexts cannot
switch. Thus each CPU contributes at most one outstanding position per
lock, including nested contexts. No new processor admission limit applies.
Twelve depth bits distinguish 2048 from zero. The admission addition cannot
carry from depth into A. A and P wrap independently. Neither cursor
equality nor a clear O implies availability. Only the entire zero word is
idle. Every observable nonzero state has D greater than zero.

## Order, publication and progress

* A strong acquire CAS from zero to O plus depth one admits and acquires
  the fast owner at position 4095. A and P are zero. Try can reject on an
  earlier read and otherwise issues at most this one acquisition RMW.
  Its failure changes no queue state or reservation.
* A failed blocking fast CAS is followed by one unconditional acquire-release
  fetch-add of one depth and one arrival unit. This RMW admits the caller at
  the old A even if the lock has since drained. Observations before that
  instruction cannot order two callers. The old D is the exact number of
  unserved predecessors. It includes fast owners and every in-flight or
  direct participant. Fast distance is zero. With N single-request workers
  the bound is N minus one, independently of the number of allocated nodes.
* The first unserved position H is (A - D) modulo 4096. Arrival preserves H.
  Only release moves it forward or drains the word. All live positions are
  distinct even at D equal to 2048. P orders publication ahead of service
  and can differ from H. A publisher waits for P equal to its own position,
  then advances it exactly once by full-word CAS. When already first it can
  take ownership in that CAS. When one behind an active owner with no pending or tail
  it can instead publish W. Only this caller can clear W, at H and in its
  successful ownership CAS. It never abandons an installed reservation.
  Losing the publication CAS gives no rights. Revalidate the observed
  state including any concurrent departure.
* Other publishers reserve a private node when possible. Initialize links
  before replacing T and advancing P atomically. Only the predecessor from
  that successful CAS is authoritative. Publish its next link with release
  as the final access to that predecessor. A linked follower polls only its
  own promotion field with acquire. The first node or promoted head still
  needs its exact H and a clear O before the ownership CAS. Potential
  intervening direct positions are respected. A promotion is permission
  to observe ownership, never the protected-data acquire by itself.
* A head still named in T removes itself in its ownership CAS. If the
  replacement wins first the head must retain its node until it consumes
  next with acquire, even when the successor stops between tail installation
  and link publication. Claim O preserving a newer tail. Publish promotion
  with release to that successor exactly once and never touch it again.
  The incoming promotion, outgoing link, tail removal or replacement and
  final successor signal discharge every potential remote access. Only then
  return the local reservation, before user code or any physical switch.
  A node identifier can repeat after this point. No participant acts on a
  speculative predecessor or a saved identifier from a failed CAS.
* Without a valid CPU-local identity or after four failed private claims,
  publish only the cursor step and wait directly for H on the same word.
  No polling for a free node, reset, second admission or reacquisition race
  is allowed. Direct positions can occur between linked nodes. They cannot
  pass older positions and later admissions cannot displace them.
* After release preparation the owner loads the word. At D equal to one
  a single strong release CAS may drain to zero. On failure a new admission
  exists and cannot depart ahead of this owner. Here and for D greater
  than one, a single release subtraction of O plus one depth unit clears
  exactly O and removes one admission. Neither field borrows. W, T, P and
  A survive unchanged. No unlock loop or remote node access exists. The
  finish path uses stable saved data only, even if another CPU immediately
  retires the instance.

This argument assumes coherent forward progress of atomic instructions,
eventual scheduling of participants, finite owners and nested interrupt
work, valid lock ordering and no CPU removal. No retry precedes admission.
Publication cannot wait on a later rank. For any admitted rank, earlier
positions can release once and rejoin only behind it. Each other CPU can
then contribute at most one further arrival before this rank completes.
All interfering publication and ownership steps are finite, so strong CAS
failures cannot starve a publisher or head. The predecessor link is sent
before the successor waits. A delayed linker can delay an acquiring head,
never the releasing owner. This gives no elapsed-time guarantee, and says
nothing about the duration of validator bookkeeping or VM scheduling.

## Memory, identity and object lifetime

Aligned lock-free x86-64 atomics are required. Acquire-release publication
carries initialized node contents through the arrival and tail RMW chain.
Release link and promotion stores pair with acquire loads. Acquire ownership
reads the prior owner's release or its RMW release sequence. Relaxed polling
alone never grants access. No overlapping subword access, compiler-only
fence or volatile synchronization is used. Production and instrumented
disassembly must show the same word protocol, bounded release, one try CAS,
pin boundaries and no libatomic helpers.

Permanent cache-line-separated banks live outside the fixed cpu_local_t
stride. A successful atomic claim of a slot's node precedes all initialization.
An interrupt before the claim may use the node to completion. An interrupt
after it must skip the node even before links are ready. Release of the
claim is its last access. Nested locks already held consume no nodes.
Different locks can use all four levels and the fifth direct path. NMI
acquisition and recursive waiting remain unsupported.

| Boot interval | Examples and allowed access |
|---|---|
| kernel_init before cpu_local_prepare and BSP bind | Serial, assertions, PMM, paging and device views, heap, console and ACPI use zero CAS or ordered direct service |
| Bound BSP before AP launch | HPET, clock, IRQ routing, scheduler, task registry, stack, keyboard and local timer initialization can use the validated slot |
| smp_boot AP descriptor and paging entry before bind | Failure diagnostics use conservative reads, unbound contention uses the direct path |
| Bound AP through cpu_local_publish_runtime | Only a validated local binding authorizes nodes, including clock, scheduler, serial and IRQ preparation with IF clear |
| Release and runtime | Published binding plus preemption protection, IRQ-safe users also mask interrupts. DPC, USB, waits and per-CPU timers keep their own order |
| Panic | cpu_local_access_ready may be false. Fault observers inspect one word without GS or acquisition. No dependency on a stopped participant is added |

The CPU slot lookup follows preempt_disable and checks readiness before
raw GS access. Failed tries balance their pin. Ordinary unlock calls
preempt_enable after release. IRQ-save preserves the incoming IF, performs
the hooks and preempt_enable_no_resched before exact restoration. No node
or CPU pointer crosses these boundaries. The scheduler still transfers
exactly one local Q and two T with their three guards and pins. Incoming
release requires no waiter token. Physical APIC, slot, task identity,
lifecycle, assignment, preimage, stack and lease checks remain mandatory.
Try-only pair selection under Q and registry try before S stay bounded.

Use spinlock_state for a single cut, spinlock_occupied for conservative
diagnostics, spinlock_owned only alongside holder and guard evidence and
spinlock_quiescent for exclusion of all outstanding users under an external
lifetime protocol. spinlock_waiter_present requires both O and D at least
two. No snapshot proves ownership by the observer. Reuse requires exclusive
unpublished storage, word quiescence, no live validator reference, and all
object-specific publication, lifecycle, generation and lease guards. A
constructor must provide initialized storage for checked reuse. Pre-admission
references and post-release accounting are governed by the enclosing
lifetime and validator, never inferred from a zero word.

## Proof migration and measurements

| Baseline | Successor evidence |
|---|---|
| ticket_release_dependency.py, spinlock-release-host.c, lock-progress-host.c | Executable unmodified parent for halfword release, initialization, owner/next wrap, FIFO and distance. Current queue runs independent causal order and release-race tests |
| lock-validator-codegen.py and lock graph controls | Retain ticket disassembly separately. Check word widths, order, branch bounds, pending and tail preservation, actual local waits, live reinitialization and transferred guards |
| Per-CPU tests, scheduler, lifecycle and timer producers | Actual pin, interrupt, read-only refusal, transfer, callback, remote retirement and competing-lock cases with updated layouts |
| locktest progress and CPU-local contention | Admission distance and held waiter cut, exclusivity, joined worker totals, exact flags, slots, node promotion and final quiescence |
| IRQ latency, concurrency measurement and validator statistics | Existing distance input receives old D. Successful contention means a nonzero admission distance. Failed tries stay failures. Acquisition is recorded only after actual ownership |

The causal tests pause publishers, race a last release, interleave pending,
linked and direct arrivals, exercise every reservation and reuse, and verify
protected payloads. The comparison uses the four retained ticket statistics
series followed by their queued counterparts with the same workloads,
populations, providers requested, command boundaries and class definitions.
Report every wait_total, contended and try_failed. Different compiler,
provider or host conditions limit interpretation to description. Node
waiting proves a structural property. No cache traffic, speed, physical
performance or maintainer acceptance is inferred.


## Concurrent test observations

The placement test has a deliberately held donor. Its receiver can fail
its local queue try before it reaches the donor. Only this precise local
refusal permits another pass, up to 32 passes during the same four-second
hold. The first attempt that reaches the donor must observe the busy donor
and conserve the due request, generation and references. Each individual
scheduler pass still makes only the original bounded attempts.

The lifetime test uses a reference to retain a killed task. After the
reader releases that reference, a different reader can prevent a reaper
claim. A hosted run with two real readers and the scheduler reaper
demonstrates the race. The failed guest captured no peer identity. Its
single scan is preserved as a failed observation. Cleanup now requires
the registry to return NOT_FOUND for the original task ID before the
same five-second cleanup deadline. While the same generation remains,
only a pure registry reference deferral or an already clear mask permits
another scan. The second case covers a peer leaving between the scan and
the mask sample. A missing mask requires an immediate independent absence
check. No lock or reference spans the sleep. A leaked reference, changed
generation, other deferral bits, registry error or expired deadline fails.
The earlier held-reference checks, eight rounds, snapshots, migrations,
accounting rules and production claim conditions are unchanged.
