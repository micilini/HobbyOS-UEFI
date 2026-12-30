# Wake destination and publication

## 2026-11-01 — implementation plan, before runtime edits

Entry is the accepted `3685b292c3e84d730023fe30aae44f44ee730781`
tree `4d902725552bcd67f7cd06bff755fa96f79c0529`. The independent review
accepted the queue subimplementation within its recorded replay, hosted C,
rebuild, Python provenance, FAT reader and host-tool limits. It launched no
VM. Formal progress remains 6/13. This change implements destination and
publication only. Reschedule IPI delivery and remote MPSC admission remain
separate, unauthorized work. Remote progress still depends on the certified
periodic tick and bounded synchronous search; no immediate wake latency is
claimed.

The maintainer confirmed deletion of the accepted ZIP and its parts on
2026-11-01. The checkout is authentic and clean at entry. The review, policy,
review receipts and roadmap were found and copied with hashes into the new
ignored session directory. Missing evidence cannot be reconstructed from its
hash. Historical results retain their old identity and are not new tests.
The subsequent maintainer instruction removes the deleted archive from this
delivery's replay scope and requires complete current-candidate validation.

## Producers and ownership inventory

| Producer | Context / public result | Lifetime and protection | Completion |
|---|---|---|---|
| Task creation | Task/bootstrap; handle or creation failure | Private storage, T, creator Q, publication under R | First READY publication retains creator placement; not a wake |
| Semaphore signal | Task/IRQ; existing signal result | Object precedes referenced T and ordered Q; S protects wait links | One matching linked waiter wins; otherwise object retains signal |
| Input/generic linked wake | Task/IRQ; WON or NO_MATCH | Object/queue producer; finite linked scan under S obtains R reference before dropping S | Revalidate exact kind/key/generation under T/Q/S |
| Timer timeout | BSP IRQ or controlled delivery; existing wake status | Timer stores ID/lifecycle/wait generation and its own timer reference; dispatch drops timer lock | Same winner transaction; original deadline is never restarted |
| Identity wake | Task/IRQ; WON, NO_MATCH, REFUSED or fatal invariant | R lookup/reference, release R, T, ordered Q, short S | Immediate publication or typed departure intent |
| Cooperative kill/cancellation | Task/IRQ; existing kill result | R reference; T/Q/S serializes pending cancellation with wait admission | Attempts CANCELLED for the same generation; does not overwrite an earlier winner |
| Legacy synchronous pointer wake | Synchronous caller; void | Caller already owns storage lifetime before T | Same winner and destination transaction; no future pointer |
| Prepare abort | Current task, retained prepared T/Q | Object precedes prepare; no waker can acquire T before abort releases it | Restores RUNNING and withdraws wait, no winning intent can coexist |
| Physical finish | Incoming task, IF clear | Exact transferred local Q and two T; pin a synchronous reference before release | Publish outgoing off-CPU with typed completion obligation; release transferred set; reacquire T/ordered Q and consume once |
| Wait return / exit / reap | Current task or referenced reaper | Current execution or R reference, then T/Q; terminal claim under R | Return clears completed wait; reap still requires no pending intent, refs, queues or on-CPU ownership |

## Destination and linearization

T stabilizes the task's execution domain and wait generation. A wake
transaction acquires the unique union of source, preferred last CPU and valid
waker queues, in increasing slot order (at most three). It never holds S
while acquiring T or Q. The current pointer and immutable class of another
CPU are read only under that CPU's Q, which also protects current lifetime.

Prefer an actually online last execution slot when the task has dispatched.
If its current task is a non-idle INTERACTIVE, choose the valid runtime waker
slot instead. A never-dispatched task or invalid last slot uses the valid
waker, then its explicitly retained online source domain. CPU IDs and APIC
IDs are never slot arithmetic. A caller without runtime CPU identity is
refused before taking a task ticket or consuming a wait. There is no hotplug;
an unavailable retained owner or a corrupted intent is an invariant failure,
not permission to invent a CPU or silently drop work.

The destination decision and winning reason linearize together under T and
the acquired Q set. S covers wait-link withdrawal and statistics. The first
valid reason wins exactly once per wait generation. An off-CPU task becomes
READY only in the selected destination queue, in one preflighted operation;
the exact global INTERACTIVE authority is updated before releasing S/Q.

An on-CPU winner records a pointer-free intent: identity/lifecycle, wait
generation, winner sequence, reason, source and destination. It leaves the
task off every runqueue. Finish independently validates physical arrival as
before. It pins outgoing lifetime before releasing its transferred locks,
marks a typed off-CPU completion interval, and then completes with fresh T
and ordered source/destination Q. No remote Q, S, R or object lock crosses
the physical switch. The synchronous reference is released after publication.
An eligible INTERACTIVE completion interval remains in exact global class
admission until publication; reservation is never an execution assignment.

Queue `moved_in`/`moved_out` and their generation conservation count READY
membership transfers. A blocked-domain change has no source entry to remove;
it increments only the destination enqueue/generation and task generation.
Wake statistics count attempts admitted to the winner transaction, winners,
READY publications, deferred winners/completions, obsolete attempts and live
completion references, plus admitted capacity refusals. For nonfatal admitted
transactions, requested equals winners plus obsolete plus refused. Invalid
runtime context is refused before admission. Under the retained T/Q set,
capacity preflight precedes winner consumption and linked-wait withdrawal;
counter exhaustion returns REFUSED with the wait, reason and generation intact.
An obligation already transferred to physical completion retains its typed
intent and reference if publication hits a terminal invariant/capacity boundary.
Semaphore and timer consumers require a valid runtime context: a refusal is
a fatal protocol violation, not an added permit or a stale timeout. The timer
retains its dispatch reference at that boundary; it does not silently retire
an undelivered valid wake. The input queue already treats non-WON/non-NO_MATCH
as fatal. Direct identity callers receive the explicit refusal unchanged.
Cooperative cancellation cannot invalidate an earlier winning obligation:
it records kill pending, then the task completes its winning wait and exits
at the existing cancellation point. There is no forced off-CPU destruction.
Exit cleanup and lifecycle notification run before the final ZOMBIE transition
and may themselves block. `exit_started` therefore does not revoke a live
wait generation or its deferred completion. State, wait identity, winning
reason and exclusive reap claim retain the same authority. Cancellation still
does not interrupt a cleanup callback; permitting its timer or signal wake
does not restart exit or change its recorded reason.
Kill and legacy void/boolean wake consumers treat REFUSED as their existing
terminal delivery failure; they cannot report successful wake or an empty
wait queue after leaving an undelivered request behind.

## Ownership additions

| Fields | Authority | Observation and lifetime |
|---|---|---|
| `wake_intent`, `deferred_ready`, winning reason and sequence | T plus the unique source/destination decision Q set; wait withdrawal additionally S | Existing current ownership protects departure; a registry reference protects completion. The common-cut hook saves the first preimage before either transaction mutates these fields. |
| READY domain, membership, generation, counts and hints | T and both source/destination Q; exact INTERACTIVE admission additionally S | The destination tail insertion publishes selection authority once. A blocked source has no READY removal to count. |
| `g_wake_stats`, including completion references and pending INTERACTIVE authority | Short S sections; statistics copy under S | These are aggregate statistics, outside the per-task common-cut rows. Pending authority is established before releasing the physical T/Q set and transferred to queue authority before clearing the completion pin. |
| Remote `current` occupancy and immutable published class | The inspected CPU's Q | Q excludes replacement/retirement of current; no unreferenced remote task-state acquisition is needed. |

## Interleavings and bounds

| Interleaving | Required outcome |
|---|---|
| Wake before block commit | T excludes prepared ownership; after prepare releases T, winner records deferred intent; commit still departs |
| Wake during physical exit | Transferred T/Q excludes the waker; either it won before transfer or it observes the completed off-CPU state |
| Wake after off-CPU | Referenced T and ordered Q publish once at chosen destination |
| Signal/timeout/kill race | One reason per generation; duplicates/stale identities cannot alter destination or intent |
| Cleanup/notification waits during exit | Normal and killed exits retain live wake rights until ZOMBIE; off-CPU and deferred publication preserve lifecycle flags |
| Queue reservation/movement | READY is not a new wait; T/Q revalidation rejects duplicate wake, reservations retain class authority |
| Common cut during completion | First preimage includes the typed pending interval; later publication saves a new active cut before mutation |
| Reap/address reuse | Current lifetime or synchronous reference precedes embedded T; pending intent and references forbid claim |

There is one blocking wake transaction, no speculative polling/retry loop.
Linked waiter search consumes the initial finite population. Queue lock
acquisition is ordered and partial try failures release every acquisition.
Existing selection retains `3 * online CPUs + 1` probes and one IRQ try;
snapshots retain four CHANGED/BUSY attempts. No timer, command deadline,
quantum, LAPIC period or population is enlarged.

## Validation and delivery plan

The inherited stale-entry negative retains `schedtest entry-window 200000`,
sixteen NORMAL workers on four CPUs, its detector and the 900-second deadline.
A pause-only window exhausted that deadline in the preceding candidate. Its
terminal sample found all four CPUs inside the artificial pause loop; this
does not prove a runtime deadlock or explain any historical emulator abort.
The negative-only successor creates one auxiliary INTERACTIVE subject and one
NORMAL holder bound by the existing SELFTEST option. After the deliberately
unprotected slot capture, the holder occupies that CPU with IRQs enabled and
without scheduler/task/object locks. Exact class admission and bounded queue
search allow the subject to execute elsewhere. A protected arrival checks
identity, lifecycle, online slot and physical APIC. Only a completed holder,
ordered timestamps and an actual changed CPU admit the original marker.
The fixture has a three-second rendezvous, two-second cleanup allowance,
10000000-iteration bounds and one invocation per boot. Failure is explicit;
there is no automatic restart. Actual C hosted tests use pthreads and declared
dispatch/IF/APIC boundaries; a closed guest parser binds the receipt to the
original workload and independent CPU/APIC inventory. Ordinary SELFTEST and
production builds contain none of this fault-only code.

A static successor review found that allocating this holder under a preemption
pin violated fresh stack mapping admission. That candidate launched no guests;
its hosted creation seam had missed this boundary. The corrected preparation
releases the observation pin before allocation and sleeps without locks while
waiting for residency. Only the negative profile initially places the still
private holder on its validated test queue; allocation may migrate its creator.
The output handle is written before queue release. A compiling pin-restoration
mutant checks the blockable creation boundary. Original receipts remain intact.

The next six-boot wake series stopped on its final TCG boot: wake passed, but
the inherited queue-independence command returned error 1 with zero operations.
Its members could wait for each other while one remained interruptible; an IRQ
wake on that peer could need the queue already held by the waiting member. A
controlled real-thread execution of the actual scheduler reproduced error 1,
attempts 0/1 and operations 0/0 while publishing one real wake. This demonstrates
the cycle without claiming an instruction trace of the original guest.
The SELFTEST fixture now establishes IRQ exclusion on both pinned participants
before either takes T/Q. Refused admissions release T, retain IRQ exclusion
through the joint queue-release barrier, then restore the original flags. No
T/Q is held at the IRQ rendezvous or between rounds. The eight rounds, three
second interval, 32 operations and generation delta 64 per member are unchanged.
Actual-C entry/refusal IRQ controls and compiling mutations cover both windows;
all six focal boots must belong to the corrected candidate.

Use actual scheduler/queue producers with the existing hosted runner, real
threads and normal/UBSan/ASan modes. Privileged IF/GS/switch delivery remains
an explicit hosted boundary. Add causal controls for placement, winner,
deferred reference, publication, exact handoff, classes and common cut.
The departure fixture waits for a preemption-pinned observer residency
acknowledgement before masking subject interrupts. This removes a dependency
on BSP timer delivery inside the causal hold; both original deadlines and
the iteration budget remain unchanged. The result records the acknowledgement
and the existing boundary error explicitly.
Mutants must compile and fail the intended assertion; timeout is a failure.
The finite guest plan is three KVM/SMP8 and three TCG/SMP4 focal boots, plus
the inherited 39 ordinary boots / 13 conditions / 1,014 commands, 17 families,
eleven scheduler positives/soaks and 43 negatives/controls. Each role is
attempted once; failures close the attempt before a declared successor.

Build SELFTEST with DEBUG_ASSERT and LOCK_VALIDATOR, check stack frames and
command policy, then build production separately. Freeze each tested source
and role; no historical guest receives the new ELF identity. Lost selected
QEMU bytes and replay inputs are explicit missing dependencies, not waived
tests. Production and current regression credit require their own evidence.

The main review target is approximately 250 MiB, selected by actual consumer
dependencies, with a group budget and top twenty contributors before packing.
Sources, raw current evidence, candidates, decisive failures and reproducible
C recipes stay in scope. Historical artifacts without current consumers are
indexed honestly. Use existing transport helpers, fresh extraction, isolated
offline replay and rehash. No general cleanup or push is authorized.

## Gate interface

`scripts/test-scheduler-wake.sh MODE --evidence PATH` supports `plan`, `host`,
`build`, `focal`, `regression`, `production`, `fixtures`, `verify`, `report`
and `all`. `focal --role NAME` selects one already planned role. All other
modes preserve the inherited collectors and populations. `verify` consumes
existing evidence and candidates; it launches no guest. `report` separates
functional readiness, optional unmeasured comparison and absent IPI delivery.
The external parser comparator identifies the named harness obligation and
normalizes only its three already permitted provenance fields. It retains
actual collection/replay versions and rejects every semantic or unknown delta.

The native soak YIELD collector uses the run-specific async-wait handler's
framed success as its completion authority. The exact launch payload, worker
count, iterations, run, CRC, sequence and successful wait return remain bound
in the raw records. The completion observation is the wait return; no ordering
of a fragmented human completion line is asserted. Other async families retain
their existing contracts. Real-thread tests compile the actual C publisher and
wait in normal/UBSan/ASan modes, including publication before printing, stale
and incomplete runs, workload failure and compiling causal mutants. A failed
four-CPU soak with mixed completion/observer text is retained with zero complete
boot credit. The replacement changes only this collector authority, preserving
the kernel, workload and deadlines and the identity of previously valid boots.

## 2026-11-02 — current collection and compiler completion

On 2026-11-02 UTC the unchanged current runtime completed the 39 ordinary
boots, eleven scheduler positives/soaks, 43 negative/control roles, eight
workload roles and all seven mapping roles. Sixteen native families passed.
The panic family retained all 38 successful instrumented captures, but GCC
reported an internal error while building its missing production role. Three
bounded same-source, same-flags isolated compiles matched an independently
successful mandatory production object; the initiating cause remains unproved.
One explicitly declared production-only completion revalidates all 38 captures
and permits one new production boot, without retries or kernel/flag changes.
The original failure and its actual tool provenance remain distinct. The
transport admits original group modes only for four exact retained compiler
source paths; actual store/reconstruction controls reject every other role.
Complete current verification and isolated delivery replay remain required.

The collection-time AGENTS.md bytes remain unchanged during replay. Its
acceptance and implemented ownership protocol were updated before the runtime
candidate was frozen. A later status note briefly changed that protected
anchor and was rejected by the IRQ source reader; the exact collected bytes
were restored and the note moved here. The refusal, original note and source
contract are retained separately. No reader rule, runtime input or boot is
changed by this documentary correction.

The inherited lock decoder fixture assumed its CPU-local series contained both
lock diagnostic commands. The wake entrypoint had captured that series with
only CPU-local commands. Both lock records are already present in every current
registry/accounting focal. The wake fixture now chooses the exact canonical
KVM/SMP8 first registry role, revalidates its complete eight-command native
envelope and frozen ELF/FAT/payload candidate, and records the original raw
hashes and task/CPU context. Its legacy branch and every decoder mutation remain.
Two actual seed reads and closed role mutations cover this selection. No new
boot or runtime/flag change is needed for the consumer correction.

The earlier nested native refusal also prevented the later three ordinary lock
statistics windows and live-timer tail from running. Those original populations
remain required in addition to the native-TSC statistics role. A source-bound
continuation collects only these missing roles once. Restarting fixture
verification revalidates every completed CPU-local terminal capture before
comparing its existing index; a changed index is refused and no completed raw
receipt is replaced. The collection-time AGENTS.md anchor stays exact.

The final functional report and the delivery's independent replay receipt are
the authority for closure. Sources, flags and candidates retain their actual
collection identities. Formal maintainer progress stays 6/13; this wake change
remains for review, with remote notification still absent and tick progress
required. Documentation and packaging do not grant physical or later scheduler
implementation approval.
