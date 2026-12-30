# Debug lock dependency validation

## Accepted continuity and scope

The 2026-10-17 independent review, `REVISAO_INDEPENDENTE_HOBBYOS_595C682_COMPLETA.md`,
accepts CPU-local state and preemption at commit
`595c682b76d72a0ae004318f670997087c112450`. Approved progress is 3/13.
Its full-package replay is a resumed component scope, with the documented
FAT reader and disassembler-text qualifications. It is not a new VM campaign,
physical capture, or qualified comparative latency result. The exact incoming
instruction, review, receipt and roadmap are preserved in the external work
directory. Older acceptance documents remain unchanged.

This document records the design and its validation boundaries. Completion
requires fresh candidate-bound evidence; design statements alone confer no
test credit. The executable gate is `scripts/test-lock-validator.sh`.

## Baseline inventory

All product locks are FIFO ticket spinlocks. Sleeping semaphores contain an
internal spinlock; a semaphore permit is not tracked as spinlock ownership.
There is no separate runtime mutex implementation in the received tree.
The external `planning/lock-sites-before.json` records declarations, macros,
wrappers, initialization and acquisition/release sites with source anchors.
`interrupt-enable-sites-before.json` includes C and assembly IF transitions.
The final source-bound review index is
`planning/lock-boundaries-stable.json`. It includes all 38 classes,
938 API definition/invocation sites, type references, function bodies and
preprocessor alternatives, plus lifetime, context and handoff annotations.
`inventory-lock-boundaries.py` regenerates it during isolated replay. Lexical
coverage is not a claim of whole-program control-flow proof; the semantic
predicates and guest populations remain separate evidence.

| Logical class | Instances and lifetime | Context and ordering |
| --- | --- | --- |
| Scheduler | One permanent global lock | Task, certified IRQ epilogue; object locks precede it; physical handoff |
| Semaphore queue | Static, automatic and heap-embedded semaphores | Task and signalling IRQ; queue mutation precedes scheduler |
| Input queue | Keyboard, default/modal and test queues | Router/producer to queue to scheduler; consumer never takes router |
| Input router | One permanent router | IRQ and task; route and enqueue are atomic |
| Modal session / modal UI | Separate permanent ownership and worker-control objects | Distinct existing contracts, tokens and completion |
| Timers | One permanent timer lock | Task and BSP clockevent; object to scheduler |
| Task lifecycle | One permanent subscriber registry | Task notification outside scheduler ownership |
| Deferred calls | One permanent DPC queue | IRQ enqueue and worker dequeue, semaphore notification |
| IRQ readiness | One permanent bootstrap lock | Per-CPU readiness before external release |
| Clock event / HPET control | Separate permanent clock and device locks | IRQ/task; 64-bit split counter reads are lock-free, 32-bit extension is not |
| Physical allocator / heap / paging | Separate permanent allocator and page-table locks | Existing split prepare/publish paths preserved |
| Stack registry / owned views / DMA / ACPI views | Separate permanent registries | Object lifetime and mapping publication, existing boundaries preserved |
| Console / serial / shell | Separate permanent presentation and port locks | Emergency output must bypass normal locks |
| USB hub / hotplug / endpoint-zero / event ring | Separate permanent device state locks | Existing command semaphore is not a spinlock |
| IOAPIC controller | One lock per discovered controller | Controller register access, stable instance address order |
| TASKMAN statistics | One permanent diagnostics lock | Snapshot/counters, not formatter ownership |
| Test observers / lock workloads / CPU-local fixtures / TLB trace | Explicit laboratory classes | Separate test contracts, no generic runtime escape |

Some permanent instances rely on zero-initialized ticket words. Debug class
declarations must preserve that representation. Dynamic reinitialization must
check the registry before overwriting live ticket or owner state. Heap retirement
must unregister contained instances before freeing the allocation; automatic
fixtures require explicit retirement. Address reuse gets a new generation.
Class identity and learned dependencies survive instance retirement.

## Ownership and IF inventory

`spin_lock` and both trylock failure branches already balance preemption.
`spin_unlock_irqrestore` must finish observer and validator work before enable.
The public wrappers must not double-count acquisitions. Raw ticket publication
remains unchanged in production.

The wait protocol legitimately removes the object lock while retaining the
scheduler lock. Held entries therefore use exact instance/generation removal,
not a LIFO pop. Prepare, abort, commit, timeout, signal and cancellation keep
their current object-to-scheduler ordering and eligibility checks.

`scheduler_switch_locked` transfers exactly one internal reference on the
physical CPU. `scheduler_finish_switch` validates slot, APIC, sequence, task
lifecycle and CPU pointer before transferring the validator owner and releasing
once. No-switch paths retain ordinary ownership. Neither counters nor held
collections are reset on switch or migration.

IF may become enabled through `idt.c`, the private preemption restore boundary,
the observer assembly restore, the first-dispatch wrapper, IRQ return, and idle
`sti; hlt`. Each requires an explicit integration or a demonstrated empty-held
invariant. A task with IF clear is not an IRQ context. IRQ entries retain their
own depth/identity; exception/NMI and panic operations reject before taking the
validator gate. Bootstrap identity is independent of GS until binding.

## Bounded algorithm and profiles

The limits are 64 stable classes, 1024 simultaneously registered
instances, 32 held/pending entries per CPU and a 64-by-64 dependency bit matrix.
The topology's central `HOBBYOS_MAX_CPUS` remains authoritative. Exhaustion,
generation overflow, counter overflow and missing coverage are terminal errors.
There is no probabilistic chain cache and no silent eviction.
The class table declares 38 logical classes, with zero reserved as an
unclassified error. The fixed adjacency matrix represents every possible
class pair: there is no separately exhaustible edge allocator. A full
acyclic graph on the admitted classes can always be represented; adding its
reverse edge is rejected as a cycle, not silently dropped for capacity.

A private atomic gate with local IRQ masking serializes graph and ownership
updates. It never calls the instrumented spinlock API. A blocking attempt
checks/publishes all relevant edges before the irreversible ticket increment.
Reachability and IRQ compatibility are checked atomically with graph mutation.
Late discovery of IRQ use rechecks existing transitive paths. Same-class nesting
uses the validated numeric instance address as a total key, never relational
comparison of unrelated C pointers. Recursive blocking acquisition is rejected.
Trylock does not create a blocking edge for its nonwaiting attempt; successful
ownership participates in subsequent blocking dependencies. Failed attempts
retain no owner, reference or contention credit.
An IRQ may complete a nonblocking acquisition while the interrupted task's
attempt for that same instance remains pending. Release lookup matches both
instance/generation and the releasing context. Selecting the first matching
address alone incorrectly rejects the IRQ release. The preserved guest failure
and real-C reproducer exercise this case; both successful and failed outer CAS
completions must preserve ownership and reconcile the two attempts separately.

Only blocking acquisition in IRQ establishes the class's IRQ-blocking usage.
An IRQ trylock that returns on failure cannot wait behind its interrupted
owner. A successful trylock still records its actual IRQ context, ownership,
enabled usage and all subsequent blocking dependencies. This distinction is
required by the existing xHCI event-ring polling protocol, which uses trylock
in both task and IRQ contexts. Treating that successful IRQ trylock as a
blocking acquisition caused the initial integrated validator to reject this
legitimate protocol. The guest failure remains preserved; no xHCI mechanism
was changed to silence it. Both discovery orders have actual-C controls.
Linux v6.10 `mark_usage` was consulted as conceptual confirmation of this
distinction, without copying implementation:
https://github.com/torvalds/linux/blob/v6.10/kernel/locking/lockdep.c

The debug-only registry and per-CPU collections are separate from the existing
128-byte CPU-local layout. A semantic build knob requires DEBUG_ASSERT. All new
metadata, names, hooks and commands disappear in canonical production; the
8-byte production spinlock and real preemption mechanism remain intact.

## Statistics and temporal limits

Wait endpoints surround ticket allocation/owner observation, after validator
admission. Hold endpoints begin at owner observation. The final sample is
taken after obtaining the private release gate, before the bounded statistics
update and two real ticket stores. It includes release-admission delay; the
fixed metadata/store tail remains outside the interval. The measured
boundaries include their documented sampling hooks;
observer cost is not subtracted. Trylock failure is not blocking contention.
One scheduler transfer remains one acquisition and one release.

Validation and exact acquisition/dispute counts are always active in the debug
profile. Timestamp collection starts disabled and is enabled explicitly by
`lockdiag timing-on`, then stopped by `lockdiag timing-off`. This separates
the optional observer cost from graph safety; neither command clears the graph,
owners, counters or maxima. Disabled endpoints perform no clock read. The
collection control has an atomic generation distinct from the clock's epoch.
Transitions require task context, IF=1 and no external preemption reference.
The laboratory command serializes control/export, while other CPUs keep running.

Existing qualified pvclock or bounded HPET reads may supply same-CPU samples.
Unsafe bootstrap/emergency/reentrant contexts produce unavailable timing, with
operation counts retained. Missing endpoints are unavailable; complete endpoints
from different collection generations or provider/clock epochs are invalid.
A collection change during one endpoint invalidates that endpoint. Backward time
and arithmetic overflow are checked. Snapshots copy under the private gate
and format after release. Collection has a boot epoch and monotonically ordered
snapshots; printing does not reset safety history or statistics. Any reset API
must reject in-flight operations, or remain absent. Comparative performance is
separately optional and never inferred from graph or instruction counts.
The existing 32-bit HPET extension takes a public spinlock. Both direct HPET
sampling and KVM periodic references are therefore unavailable to these hooks
unless the independent HPET geometry snapshot identifies the bounded 64-bit
split path. A hosted mutation removes this guard and must reach the recursive
clock boundary assertion. No clocksource, qualification threshold or fallback
policy is changed.

Each snapshot reconciles attempts with successful acquisitions, failed tries
and pending attempts, and acquisitions with releases and current owners.
Wait and hold samples have separate valid/invalid/unavailable populations.
Statistics have no reset interface. Three finite SMP8 boots explicitly open a
timing window, bracket each inherited workload with copy-only snapshots, and
close the window. Counts remain whole-boot aggregates; valid durations belong
only to enabled windows. Background and export activity remain included; differences
are not falsely labelled as exclusive workload costs. Every table is diagnostic
and `NOT_AUTHORITATIVE` for comparative performance.

The first full debug candidate passed the ordinary matrix but failed the
unchanged SMP24 wake-churn completion deadline. A predeclared single control
boot with only timestamps unavailable passed all three native workloads with
the same 24 vCPUs, 2 GiB, HPET, 96 wake workers and original deadlines; graph,
context, lifetime checks and counts stayed enabled. This discriminates the
observer's clock-read cost in that functional workload, not a qualified speedup
or a universal host cause. The conditional validator-disabled control was not
needed. The correction changes runtime inputs, so prior boots retain baseline
status and do not count toward validation of the corrected candidate.

## Validation and storage plan

The native assertion-record source fence distinguishes the accepted CPU-local
policy schema from this successor's authenticated parent binding. Serial lock
annotations use the same exact baseline/candidate source check as the other
explicitly promoted consumers. Missing or false bindings reject; record layout,
capacity, formatting, delimiters and emission predicates are unchanged. The
original schema rejection is retained alongside 22 actual-fence controls, and
the repaired record collector consumes the completed assertion guest population
without recollecting it.

Native source snapshots may retain literal group permissions (0664/0775) from
the checkout. Exact transport admits these only under a native regression
attempt's captured `source` subtree and requires agreement with the recorded
local mode. It does not chmod the original snapshot. Objects and outer ZIP
members retain canonical modes; privileged, world-writable and unclassified
group-mode inputs still reject. The original 23 transport negatives remain,
with three additional controls for this source-role boundary and substitution.
A real captured source file is also reconstructed with identical bytes/mode.
The section-layout collector separately captures `input-inventory/link-current.ld`
with mode 0664. The transport preserves that exact non-executable native role
outside the source subtree; it does not admit arbitrary group-writable inputs.
Twelve supplemental controls retain the original rejection, verify the real
snapshot's exact reconstruction and reject wrong families, paths and modes.
The original 26 transport negatives continue to pass unchanged.

Shared actual C is tested normally, with UBSan and ASan, including concurrent
publication, an independent small-graph oracle, lifecycle, non-LIFO ownership,
IRQ usage in both discovery orders, transfer and statistics. Causal source
mutations must compile and fail their expected semantic checks.
The supplementary actual-C lifetime test coordinates independent owner and
destroyer threads at pending and held boundaries. Both retirements must reject
without removing ownership. Four workers also expose exact pending/owned
snapshot populations before running concurrently; all 4000 acquisitions and
releases reconcile, and every in-flight snapshot preserves conservation.

The existing reaper emits a human-readable line in several atomic writes.
A complete CPU-local sample may follow one of those fragments on the same
physical serial line. The current identity decoder recognizes only the known
reaper fragments before complete atomic SAMPLE/CHECK records. It does not join
split records or change command framing, handler status, population or identity
checks. The original SMP24 decoder failure is retained, followed by replay of
the same bytes and causal missing/duplicate/prefix/split/status controls.

A separate earlier-candidate identity capture ended during an asynchronous retirement
record after all four framed commands completed. Its incomplete raw suffix
still fails the native serial predicate and receives no boot credit. One
declared replacement uses `--settle-serial`: the collector observes a complete
quiet suffix for 0.5 seconds within the last command's original 180-second
budget, without pausing the guest, appending a newline or discarding bytes.
Seven direct collector controls cover completed, delayed, changing, empty and
permanently partial output, including expiration of that original deadline.
The replacement must still pass the unchanged serial and identity predicates.

The current candidate's initial focal series retained two successful boots and
one rejected initial CPU-local check: two CPUs had completed GS, timer and
preemption activation without yet performing their first physical task switch.
The check correctly requires post-switch evidence; bootstrap attachment is not
that event. The successor plan starts each focal boot with the existing real
migration workload before all ten original commands. It declares three KVM/SMP8
and three TCG/SMP4 boots before collection and has no automatic replacement of
a failed slot. The original three attempts remain separate with zero credit to
the prepared series. Decoder controls reject a mislabeled profile, mixing the
old series, and omission of the declared preparation.

Inherited source/configuration checks also retain their original failures.
The architecture consumer accepts an exact immutable DMA input anchor when
that source did not change from the accepted base. The assertion negative
isolates DEBUG_ASSERT from the new validator knob. The formatting collector
checks precisely the two console lock annotations against that base, while
retaining the dead-include and unrelated-source rejection rules. Clock/IRQ,
modal, TASKMAN and switch fences also accept only the declared exact changes.
Twenty-six causal controls exercise these adaptations without changing runtime
inputs.

Raw native readbacks and private launch helpers can have modes 0640 and 0700;
authentic Git object files can be read-only. The existing compact transport
preserves these literal logical input modes alongside 0644/0755. Its outer
archive entries retain their original safe mode contract. Reconstruction
controls verify exact bytes and private modes; privileged and unsupported
writable modes still reject. Sparse allocation of closed images changes no
logical bytes, hashes or permissions and is separately journalled.

The native gate composes current collectors for three KVM/SMP8 and three
TCG/SMP4 focused boots, separate fatal fixtures, all 39 ordinary boots with the
original 26 commands, seventeen families, full scheduler/TASKMAN scenarios,
workloads, mapping/quarantine, production and independent readbacks. Profiles
and finite populations are frozen before collection. Predecessor evidence
supplies baseline only. No reduction of deadlines, workers or CPUs is planned.

The final current aggregate passed on 2026-10-18 UTC. Its ordinary matrix has
39 boots and 1,014 commands; the six prepared focused boots, seven validator
terminal fixtures, three statistics boots and seventeen native families retain
their separate identities and scopes. Scheduler validation includes eleven
scenarios and 43 negative/control roles, including full SMP4/SMP8 soaks. The
initial aggregate exposed an uncollected inherited live-timer obligation; its
three hosted executions, six mutants and two dedicated boots subsequently
passed without replacing any earlier result. Production and five payloads,
independent readbacks, mappings/ACK/quarantine and delayed-handler cases passed.

The separately authorized finite hosted ticket control ran only after all VMs
and their owner exited. One accepted-base and three current sanitizer roles
passed the original eight-worker/160,000-operation population and 180-second
deadline with verified owned-worker placement. Parent affinity remained 0–3;
no host isolation setting changed. Original timeouts and the unrelated earlier
host timeout remain preserved without complete attribution. The native record
consumer rejected thirty-three causal mutations. This functional control does
not establish guest performance or retroactively qualify rejected timing.

The root filesystem initially had about 408 MiB free. Closed predecessor
representations are compacted with native exact reconstruction and journalled
retention; source, original review ZIP and candidate bytes remain preserved.
Expanded files retired this way are explicitly `EXACT_RECONSTRUCTIBLE_LOCAL`,
with native replacement receipts, not misreported as directly present files.
No VM campaign starts before the existing capacity check passes. New evidence
uses native candidate reuse and retention, bounded aggregates and exact compact
transport. Final review includes raw input closure, isolated replay, real Git,
integrity sidecars and transport envelopes below 100 MiB when necessary.

## Conceptual references

Consulted 2026-10-17: Linux documentation on
[dependency classes and interrupt usage](https://docs.kernel.org/locking/lockdep-design.html)
and [lock statistics boundaries](https://docs.kernel.org/locking/lockstat.html).
These are conceptual references only. The implementation and specific handoff,
non-LIFO, lifetime and production contracts are HobbyOS's own; no Linux code is
transplanted and no universal deadlock-freedom claim is made.


## Emergency-context identity stability

The pre-acquisition exception guard runs before the public preemption counter
is incremented. When any CPU is inside an exception, its independent
architectural lookup and local journal read therefore form one IRQ-masked
scope. No GS access is needed to discover a damaged base. The saved flags are
restored through the existing observer boundary after the local read; no
scheduler call is introduced. The empty global exception branch does not
perform this lookup or mask.

The actual-C boundary fixture supplies a tick migration between lookup and
journal use, with an exception entering on the departed CPU. The unprotected
adapter falsely panics; the corrected adapter defers that migration through
the read. Normal/UBSan/ASan and four compiled semantic mutants check exact IF,
late masking, true exception rejection, bootstrap and panic behavior. These
synthetic interleavings are algorithm evidence, not a claim that a guest boot
observed the race. This correction invalidates dependent earlier guest
captures while preserving their original records and results.
