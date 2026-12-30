# Load balancing and task placement

## Scope and ownership

The parent c9ad7db supplies the CPU queues, coordinated class ledger, direct
try window, delivery cells, common cut and physical transfer. See
[queue ownership](per-cpu-runqueue.md), [class service](global-class-rule.md),
[remote delivery](remote-wake.md), [idle](idle-pull.md) and
[lifecycle](task-lifecycle.md). This policy changes destination choice. The
same execution and admission authorities remain in force.

| Decision | Reader and guard | Write or refusal |
|---|---|---|
| Private task | thread_create_ex_handle copies a caller value before allocating. The options live only for this call. | Bind an allowed queue under T and Q. Publish with S and R. Withdraw a failed insertion under that same R. |
| READY preview | scheduler_queue_first reads immutable permissions and Q membership in FIFO order. A reversible reservation still counts. | Revalidate the exact handle, membership generation and slot under T and ordered Q. Blocking voluntary fallback drops Q before waiting for T. |
| Wake | scheduler_wake_task_locked uses T, the producer's Q and S. A sampled offer conveys no remote ownership. | Refuse an unusable set before cell, reference, reason or wait withdrawal. Preserve the same destination through departure, completion, inbox and ACK. |
| Dispatch and continuation | S grants NORMAL only in the absence of all available and pending INTERACTIVE work. | Check the actual local slot again at decision and handoff. Only local Q and the exact T pair cross. Finish verifies the pair, installs the incoming owner and requeues a runnable outgoing owner after clearing on_cpu. |
| Periodic move | Each sample owns one Q briefly. The chosen pair enters by ascending slot and uses the existing Q to try-T window. | Preserve both preimages with at most one try-R before try-S. Revalidate and move one READY member without a reservation, dispatch, tick charge or context switch. |

Idle and interrupt paths have no blocking fallback before commitment. A
switch ends the decision. A resumed caller reacquires its CPU identity.
The post-commit finish obligations and the independent physical APIC reads
are unchanged.

## Initial permission and boot

A null affinity option denotes every participant of this boot. A non-null
option names a cpu_topology_mask_t copied by value. The task records the
distinction for its entire lifetime. Bits denote dense MADT slots. A set
outside the discovered population, including unused high bits of the final
word, an empty explicit set and an explicit set with no usable destination
are refused. The implicit set has no enumeration dependency at creation.
There is no setter. Idle receives a singleton for its own slot and never
joins a queue. A laboratory dispatch restriction can further restrict a
test subject. It cannot expand a production permission.

Before scheduler_start the initialized BSP queue can hold private boot
publications. Normal runtime eligibility requires the online scheduler and
queue, completed handoff, preemption gate and published interrupt readiness.
The one local voluntary bootstrap transition can dispatch on its attached
owner before IRQ release. No other CPU obtains that exception for placement.
The BSP starts input, shell and reaper before releasing peers. Those default
tasks can run on each AP as it completes admission. For a new task prefer
the creator if usable, then the lowest usable permitted slot. Validate
again with interrupts excluded after allocation, since the caller can move.
TASKMAN V1 still displays its historical AFF=Any field. It supplies no
evidence of a restriction. Physical witnesses use a handle, slot and APIC.

## Domains, idle and wake

Build a permanent index from the published copy-only cpu_topology_domain
queries. Each result has its own status and a freshly cleared destination.
Only OK with self membership supplies a locality relation. FALLBACK,
UNAVAILABLE, NOT_READY and other refusals have no physical authority.
No CPUID is issued by placement. In order use SMT, L2, LLC, package and
remaining slots. Equal L2 and LLC sets are valid. The first matching level
owns each peer. The local slot is first and each level uses circular slot
order from that slot. Without authority the result is the deterministic
circular order. The index carries the query statuses for observation.
There is no policy based on core type, product name or frequency.

A quiet idle caller searches in this order before halt. Keep the existing
3N+1 queue credit limit across both classes and the one promotion or local
retry. A BUSY try, hidden reservation or lost preview preserves demand and
prevents sleep. Skipping an ineligible member leaves it in its queue.
Empty, ineligible, busy and found have separate observations. Only a quiet
local decision and a fresh IF-clear obligation check permit STI/HLT.

An idle CPU advertises an offer when it has completed a quiet check and
is ready to halt. It withdraws the offer when it starts servicing work.
This deliberately excludes an idle stack still draining, transferring,
probing or handling an outstanding request. A remote acquire is a hint
and can age. For a previously dispatched task prefer the offered last CPU,
then offered SMT, L2, LLC and package peers of that CPU. The anchor can
itself be prohibited. Only permitted usable slots can win. Recheck the
choice before preflight. With no qualified offer use the last usable CPU
subject to existing class coverage, then the waker and ascending usable
slots. Without history start at the waker. For INTERACTIVE retain the
preference for available service over a covered CPU. Fallback makes no
physical cache claim. Never redirect a published cell.

Unassigned demand remains the exact sum of available and pending under S.
Target selection consults permission separately. An INTERACTIVE member
restricted to one occupied CPU can leave another CPU idle even with NORMAL
work in that second queue. Only a reachable CPU earns a service request.
Outstanding requests still coalesce and a BUSY preview leaves them live.
The 5 and 20 ms quanta, notification vector, drain budget and assignment
accounting retain their established meanings.

## Periodic policy

Use the existing qualified monotonic timestamp at the outer timer return,
after accounting and outside the hard handler. Mark a local opportunity
at 4, 8, 16, 32 and 64 ms for SMT, L2, LLC, package and remaining peers.
Coalesce missed periods into one visit. A busy transaction keeps the
opportunity for a later boundary. Zero or decreasing time cannot open a
new window. The clock provider keeps its existing error contract. No new
timer, interrupt, heap storage or queue ticket wait is needed.

Each eligible CPU contributes one unit of capacity. Count a resident
non-idle owner and unreserved READY work as load. Count pinned work as
load on its own CPU. Require an actual transferable READY member eligible
at the recipient. Compare peer groups inside each due ring by total load
divided by usable slots, using cross products. Group peers using only the
immediately lower level, domains[level - 1]. A missing level leaves a
singleton group. For example, an LLC ring without L2 never searches SMT.
Ties prefer the heavier donor then the nearer level and earlier slot in
the search order. No simultaneous census is inferred from separate samples.
With at most STACK_TASK_SLOTS live tasks and HOBBYOS_MAX_CPUS participants
the comparison fits in 64 bits. The chosen source must exceed the local
load by at least two units at both sample and commit. With stable demand
a transfer from a to b reduces the sum of squares by 2(a-b-1), at least
two. A difference of one cannot bounce a task. Changed load can reopen
the decision on the next due occasion.

One opportunity samples at most N queues once, then tries one ordered
pair, one task pair, at most one observation registry acquisition and one
coordination acquisition. At most one move commits. Each queue walk is
bounded by the live stack population. No queue lock spans two samples.
A changed handle, generation, class, head, reservation, eligibility or
load difference prevents the move. No pointer survives sampling. The
existing dispatch budget remains separate and is never restarted by the
periodic path. An interrupted or busy attempt does not retire notice or
class debt. Neither periodic service nor dispatch guarantees progress
under permanent contention, impossible masks or absent clock service.

## Verification boundaries

The initial comparison concerns equal-capacity virtual participants only.
A finite functional trial must begin with unequal load, keep recipients
busy, witness real READY movements and demonstrate subsequent stability
and response to a new imbalance. A matched disabled-service control must
miss that predicate. Wake churn, CPU batch and mixed-priority trials need
individual execution and retirement witnesses. The collection plan fixes
the windows and populations before boot. Counts from separate per-queue
observations are advisory. Held-pair movement records and actual execution
are distinct observations.

For the later maintainer i9 comparison freeze firmware, microcode, power
policy, CPU inventory, memory, temperature range, toolchain, exact parent
and candidate images, clock qualification and identical workload seeds.
Capture the three loads with the same allowed population, warm-up and
sampling windows, interleave parent and candidate with at least three
complete pairs, and record all failures. Preserve raw per-task execution,
migration, topology, pressure, useful completions and elapsed clock
samples. Compare per-pair throughput, distribution and latency percentiles
only for qualified, matching windows. Keep core-type weighting disabled.
This physical check is pending. No hardware run or speed claim follows
from QEMU.

## Evidence and compatibility

Use `scripts/test-load-balance.sh` with a mode and `--evidence` pointing
to a fresh owned directory in backups. The plan binds the candidate,
command lists, finite roles and error boundaries. The placement mode runs
thirteen separate boots and 52 framed commands. It accepts three complete
rounds each of qualified KVM8, fallback TCG4, forced xAPIC KVM4 under load
and KVM1, plus one functional KVM24 launch. No boot contributes to the
ordinary 39 boots. A failed series needs its own record and diagnosis.
The verify mode also checks the inherited aggregate and production images.

The command uses a default task and a singleton creator. Explicit masks
point to automatic caller storage. No placement worker sets a laboratory
CPU binding. An IF-clear sample joins the live owner and physical LAPIC
to its lifecycle. Each subject must end with a complete CRC-checked
retirement and acknowledgements from the entire boot population. The
observer checks every sampled slot. It does not claim continuous tracing.
The one excluded-history probe supplies an unpublished policy input to
the same selector. A real immutable task could never have executed on a
prohibited previous CPU. Two additional live parked subjects require one
winner and insertion each. Their permitted destinations stay fixed through
drain. Subsequent dispatch may change the executing CPU.

On SMP use slots 3 and 2 for donor and recipient. Two NORMAL residents
on each side, including the creator, keep both occupied. The receiver
starts with preemption pinned and interrupts enabled. The first actual
try against the held donor queue must leave debt, membership and a live
reference unchanged. The occupied pull must then transfer two of four
mobile subjects, with matching per-member execution evidence. Require
eight subsequent due observations with equal sampled load and no movement.
Add two subjects on the donor. Require one further pull and a 3 to 3
physical census. Each window has a four second guest-monotonic limit.
These are individual observations under steady runnable demand. Only the
actual transfers observe both queues under a common lock set. UP uses
six subjects with twelve yields each. It must produce zero transfers.

Each traffic group has six workers with twelve sleeps of one to three
milliseconds each and a three millisecond arithmetic interval after each
return. Odd workers are INTERACTIVE in the mixed group only. Both groups
must execute on all permitted slots within four seconds. A separate
singleton INTERACTIVE publication while the allowed CPU is occupied
must refuse the waiting NORMAL on the other CPU, preserve global demand
and eventually serve both. The guest uses one clock provider throughout
each command. The boot reader checks provider selection and reconstructs
the guest CPUID results and APIC bindings. The windows are functional
bounds on these workloads. No clock result here establishes comparative
timing. The oversubscribed role supplies functional evidence only.

The existing quiet pull path report now carries a second schema and
a fresh query of domain status and membership. The consumer independently
sorts all peers and checks the precise residual budget at that rank.
The former circular rank remains exact when all peers tie. The same
generation, queue, resident, interrupt exclusion, timer restoration and
physical transfer checks apply. The old pre-release wake trial keeps its
original unopened destination and now requires another admitted remote
slot. It also checks the independent transport guard. The deferred target
mutation corrupts the winner when entering completion, before accounting
the receiving class. A separate direct test requires rejection of an
inconsistent publication while retaining the original pin and destination.

The hosted placement producer adds 26 direct cases and 25 causal mutants
per mode to the inherited 562 executions per mode. A real registry owner
can refuse an occupied transfer at a common cut. A successful successor
must still expose both original rows. The original lifecycle producer
covers exit, cancellation, timer ownership, claim and stale identity.
The lab code is linked only in SELFTEST. The production surface check
requires the permission, topology and periodic state and excludes all
placement test entry points.

## Snapshot test coverage under movement

Moving a READY task does not invalidate registry membership. A retiring
publisher can keep the previous workspace in use. The hosted movement
test independently counts real prepare results and compares every
reported attempt. It requires four witnessed BUSY decisions at capture
for exhaustion with fixed membership. A controlled in-flight publisher
makes that path mandatory. Four separate registry renames force the
original CHANGED check at membership validation. Both paths preserve
the caller buffer byte for byte. Neither changes a guest input.
See the [physical comparisons](c16-executor-closure.md) for later coverage.
