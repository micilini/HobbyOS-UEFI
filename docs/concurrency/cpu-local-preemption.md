# CPU-local identity and preemption

This contract describes the implementation under validation. Functional
completion is recorded separately in the native gate; this document does not
grant approval or temporal authority.

## Storage, binding and access lifetime

`cpu_local_t` has 128-byte alignment and stride, checked by C static assertions.
Static permanent storage uses `HOBBYOS_MAX_CPUS`; only discovered slots are
prepared. Binding validates cache-line geometry, the topology's slot/APIC
association, final GDT and selector, main CR3, zero previous GS base, then the
active `IA32_GS_BASE` readback and GS self/identity. The BSP binds after topology
preparation. Each AP binds after switching to the main root and loading its
final descriptors. A GDT reload is rejected before the destructive instruction
when that CPU is already bound. Generic MSR writers reject both GS-base MSRs.
There is no FSGSBASE, SWAPGS, user TLS or per-task GS state.

Isolation geometry uses deterministic cache descriptors when available. The
legacy CPUID leaf 1 line-size field is accepted only with CLFSH. For
`AuthenticAMD`, extended cache descriptors provide an independent maximum over
present L1 data/instruction, L2 and L3 cache line sizes, including a guest with
both CLFLUSH and CLFLUSHOPT disabled. Every contributing line must be nonzero,
a power of two and no larger than the 128-byte area stride. This does not enable
a maintenance instruction or alter its existing capability/fallback policy.
The field definitions are from AMD's [CPUID Specification 25481, revision 2.34,
September 2010](https://www.amd.com/content/dam/amd/en/documents/archived-tech-docs/design-guides/25481.pdf),
pages 10 and 23–26. The actual guest vendor/features and the failing binding
capture are retained separately; the documentation is not execution evidence.

Before every discovered CPU is online and bound, readiness uses independent
architectural identity and known storage; BSP readiness cannot release an
unbound AP. The all-bound publication only enables the normal access path.
Each CPU activates preemption after the existing scheduler/bootstrap handoff
requirements. Future timer and allocator links are explicitly NULL.

Raw GS reads use C `offsetof` operands. An instantaneous slot read identifies
the CPU at that instruction. A local pointer or multi-access transaction
requires a non-preemptible scope, or an established non-switching boot/IRQ
context, throughout use. Acquire that scope before obtaining the pointer.
Final enable can migrate the caller. Remote inspection is separately named
and does not authorize remote writes to the owner's counter.

## Counter and interrupt boundaries

The count is changed by checked local GS compare/exchange. No local pointer
is captured before protection. Overflow and underflow panic before mutation.
The protected body preserves incoming IF: disabling preemption is not an
interrupt mask, remote lock or permission to block. Compiler barriers bound
the protected accesses.

Final public enable masks interrupts briefly for the decrement and first
eligibility check, then restores the exact incoming flags. Intermediate
decrements cannot schedule. A caller that entered with IF=0 leaves with IF=0.
In profiles without the IRQ-latency observer, the eligible IF-restoration
boundary checks the pending request before restoring IF. The caller has
finished its local hooks, so no artificial counter reference remains when IRQs
become enabled. A scheduler trylock miss preserves the request without a second
immediate attempt through the same restoration.

The instrumented observer still temporarily owns one reference through its
post-restoration hooks, then performs its final check. That separate scope
protects CPU-local observer completion; it does not provide a latency bound
under sustained interrupts. Its body and oracle are unchanged. Panic,
exceptions, hard IRQ nesting and partial handoff remain excluded from
ordinary task-boundary rescheduling.

The certified LAPIC IRQ epilogue retains its own scheduling permission even
though IF is clear. Each serviced tick adds one unit of local debt; deferred
ticks preserve the request and are charged once under the scheduler lock.
Serving a pending request does not invent a tick or decrement another quantum.
The single `need_resched` flag lives in the CPU area. A scheduler trylock miss
reposts it for the next safe opportunity without joining a ticket queue from
an IRQ. Existing classes, selection policy and 5/20 ms quanta are unchanged.

## Locks, physical handoff and waits

A normal ticket lock disables preemption before reserving or waiting for its
ticket. Both trylock failures balance that reference. Release publishes the
original FIFO release operation before enabling preemption. IRQ-save wrappers
finish latency hooks before decrement, exact IF restoration and any possible
switch. Plain locks still require additional IRQ exclusion when a local
handler can access the same protected object.

The scheduler lock owns exactly one internal reference at switch entry and
finish. It transfers across RSP on the same physical CPU, not with a task's
future resumption. Existing slot/APIC/pointer/sequence/stack ownership checks
remain; finish releases once with IF clear and cannot recursively schedule.
External references prohibit the handoff. There is no raw driver escape API
and no counter reset to conceal an external reference.

Wait admission captures caller eligibility and task ID/lifecycle before the
object lock, then checks the expected internal object reference at prepare.
Prepare may retain the scheduler lock; commit runs after the object lock is
released and transfers the scheduler reference through the real handoff.
Abort and post-resumption reacquisition balance their own references.
External disabled sections are rejected before changing task state or queues.
Object-to-scheduler lock order, wait generation, deferred-ready and reaper
ownership remain unchanged. Existing IRQ-save pin/unpin contracts are retained.

The xHCI command transaction can wait for completion and therefore uses its
existing semaphore implementation for ownership. Its event-ring and endpoint
spinlocks remain separate. This integration fixes a concrete boot panic found
when the new external-protection guard detected the old sleeping spinlock.

## Emergency paths and evidence

Boot and emergency resolution use CPUID plus discovered topology independently
of GS. Any diagnostic use of GS first checks its MSR against known storage and
identity. Exception depth is maintained through independent storage; fatal
paths never schedule. Recoverable probe exceptions balance their entry.
Panic identity does not need heap allocation or the scheduler lock.

An early binding failure exposed the old panic broadcast reaching APs still in
firmware. Their old IDT/root produced nested faults and a triple fault before
the dump completed. Panic NMI delivery now targets only discovered CPUs whose
ONLINE state has been acquired; publication follows their kernel IDT/root setup.
The target loop uses independent architectural identity, skips itself and
invalid slots, and does not depend on GS or locks. Fully online panic cases
still require every peer to halt. An intrusive pre-binding negative clears the
prepared self pointer and requires the real binding guard, complete dump and
absence of firmware NMI faults. It has no ordinary-boot or timing credit.
Debugger offsets come from the actual C headers; an ELF symbol is not assumed
to carry debug type information.

The `cpulocal` laboratory command observes binding/readback, nested sections,
IF restoration, locks, contention and migration, with separate destructive
cases. Production retains CPU areas, GS, counters and locks; laboratory
commands and detailed watch buffers are excluded. Hosted C tests execute the
actual counter and lock code with real GS in isolated processes/threads and
restore GS afterwards. Their privileged-boundary substitutes do not simulate
the entire guest scheduler or count as boots.

The deferred-switch fixture uses the existing SELFTEST task-placement field
to put its subject and ready competitor on the same CPU. This makes a missing
preemption barrier observable as a real local switch; it is not a migration
proof. The separate migration workload uses unpinned workers and records their
CPU transitions and protected samples. Neither fixture changes host affinity,
the VM topology or production scheduling policy.

The independent all-CPU check requires a completed first physical dispatch.
Bootstrap can legally attach its idle stack while no other task is runnable.
A scenario that checks every CPU must first establish real task activity; the
unpinned migration workload provides that preparation without changing the
first-dispatch predicate. A rejected preparation boot remains a separate record.

The inherited stack-guard negative can return an error before another CPU
panics when selecting the corrupted task. Its dedicated decoder preserves the
real returned status and then requires the precise corruption/panic cause, a
complete dump and the original deadline. Other terminal controls retain their
nonreturning-command contract. Synthetic mutations do not count as guest boots.

Static elimination of the old LAPIC/linear lookup is a mechanism result.
Unqualified timing comparisons stay explicitly optional; they cannot justify
speedup percentages or latency parity with Linux. Functional, safety,
production and progress deadlines remain mandatory.

### Router fixture admission and the global clockevent

The input-boundary fixture prepares its producer before the IRQ-masked router
hook so stack mapping cannot wait for that CPU's acknowledgement. A subsequent
causal readback also found that a timer-based admission latch was invalid: the
producer was in TASK_SLEEPING / TASK_WAIT_TIMER_SLEEP with start=1 and attempted=0,
while the transition task held the router hook on the BSP with IF=0. The BSP
remains the only global clockevent. The controller then correctly rejected the
unchanged one-second admission deadline.

The latch now uses a preemptible PAUSE loop. It neither masks IRQs nor holds a
lock, and the controller releases or cancels it at the existing deadline. Both
workers are still joined, incomplete cleanup quarantines the static workspace,
and the original destination/contended-publication predicates remain required.
This is a SELFTEST fixture correction, not a change to timer or scheduler policy.
The original rejected boot and diagnostic capture remain separate records.

### Scheduler collection boundaries

The current native adapter preserves the original workload bodies and deadlines.
An async-wait handler checks an exact run and published final state; its human
multi-write diagnostic may interleave with reaper output. The adapter therefore
uses the existing structured status-authority path for that wait alone. START,
worker completion, run identity, frame CRC/sequence and chronological predicates
remain mandatory. Nonzero status cannot be overridden by a diagnostic PASS line.
Older valid captures retain their original generated adapter when replayed.

Boot readiness does not guarantee a non-idle task has already dispatched on
all CPUs. New scheduler captures prepare real unpinned migration work, then run
the unchanged GS/first-dispatch check before the native workload. The journal
starts after both initial transactions. A rejected unprepared boot remains a
separate failed record; preparation neither changes scheduler policy nor grants
that boot success retroactively.

The canonical stack target replaces KERNEL_EXTRA_CFLAGS. Scheduler test roles
therefore pass their exact catalogued macro through KERNEL_C_POLICY_FLAGS,
retaining every canonical policy option and target-specific addition. Actual
GNU make expansion controls detect lost macros, extra policy overrides and
ambiguous assignments. The stack rebuild must match the frozen candidate ELF
byte for byte; missing stack evidence is completed before any dependent boot.
The original mismatching quantum1 attempt is retained as a rejected collection.

### Architectural references

The selector/base rule was checked against Intel SDM Volume 3A,
[253668-021, October 2006, sections 3.2.4 and 3.4.4](https://www.intel.com/content/dam/support/us/en/documents/processors/pentium4/sb/25366821.pdf),
printed pages 3-7 and 3-12. A GS selector reload replaces the active base from
the descriptor; binding therefore follows the final reload and guards reject
later changes. This explicitly identified historical edition supports that
architectural rule; it is not a claim about every feature in the latest manual.

[Linux this_cpu documentation, 6.10](https://kernel.org/doc/html/v6.10/core-api/this_cpu_ops.html)
supports the distinction between one local instruction and a retained pointer.
[Linux preempt locking, 6.1](https://www.kernel.org/doc/html/v6.1/locking/preempt-locking.html)
describes nested protection and separate reschedule checks. HobbyOS retains its
own scheduler policy and explicit physical handoff contract.
[Linux FS/GS documentation](https://kernel.org/doc/html/latest/arch/x86/x86_64/fsgs.html),
retrieved 2026-10-16, distinguishes the active base, selector and swap shadow.
These are conceptual references; no Linux runtime code was transplanted.
# Live timer validation during soak

The original `synctest check` retains its strict zero-claimed-timer predicate at
quiet boundaries. The inherited soak also invoked that check while `smpstress`
workers were actively using timers. Its rejected snapshot had seven valid
claimed nodes and zero timer-test errors or scheduler violations. Six actual-C
baseline/current sanitizer executions demonstrate that the unchanged dispatcher
can legitimately retain a claimed backlog while retiring one timer per poll.
A separate debugger boot captured five exact worker identities and their later
retirement with references released. That intrusive boot does not identify the
seven original nodes or count as an ordinary boot.

The current soak adapter selects `synctest check-live` only between the original
worker launch and successful kill sweep. It snapshots exact timer ID/generation
pairs under the timer lock, then requires every sampled identity to disappear
and a later completed BSP software-timer poll. This final boundary covers the
serialized dispatcher's callback and reference release after list removal.
Scheduler, timer-list and laboratory-state invariants are checked before and
after. The existing five-second progress bound and original transaction timeout
remain. Capacity overflow fails explicitly; no truncated population receives
credit. Snapshot and retirement records are emitted outside the timer lock.
The command never forces dispatch or changes timer policy. The snapshot helper
and command are laboratory code; production retains its original dispatch path.

The original failed soak remains a failed partial run. New candidate identities
and dependent guest tests are collected separately. The native soak workload,
including all five hundred PS snapshots, one hundred TASKMAN sessions, modal
cycles, worker counts and deadlines, is unchanged.



## Scheduler identity failure during panic

Normal CPU-local access deliberately returns unavailable after panic publication,
so emergency paths never discover GS validity by dereferencing GS. A scheduler
helper that loses normal identity during this transition joins the existing
secondary halt before writing a new diagnostic or reading LAPIC identity. With
panic inactive, unknown identity and unpinned use retain their original fatal
checks. This is a cold failure-path guard; it does not authorize scheduling in
panic or change selection policy.

`scheduler_panic_evidence.py` compiles the real helper body with explicit CPU
lookup/panic-publication and terminal-delivery boundaries. It exercises ordinary
identity, unknown identity, invalid slot, missing pin, already-published panic
and panic published during lookup. Normal, UBSan and ASan roles plus six source
mutants preserve the rejection boundaries. Guest destructive assertion and
containment captures remain a separate requirement.

## Native fault compiler profiles

Some inherited fault macros deliberately remove the only uses of positive-path
variables or functions. Their unused-code diagnostics also reproduce in the
accepted baseline. `scheduler_negative_build.py` and `scheduler_fault_build.py`
retain those diagnostics as visible warnings only in the exact fault profiles.
They require the expected file, symbol, category and number of warnings, rejecting
additional, missing or duplicated diagnostics. Normal and production profiles
retain strict compilation. Kernel, image and stack checks still use the same
fault macro, and the stack build must reproduce the frozen candidate ELF.

The semaphore-gap contract has four actual compilations and seven rejecting
diagnostic controls. Six further fault profiles have 24 actual compilations and
36 rejecting diagnostic controls; six profile positives and twelve negatives
check the dispatch boundary. These are compiler/control populations, not guest
boots. Original rejected builds launched no VMs and remain preserved.

## Accounting fault preparation

The original fixed-one-millisecond accounting mutant could pass a periodic busy
workload because its synthetic charge matched that event spacing. The production
accounting body remains byte-identical to the accepted baseline. Actual-C tests
with periodic and frequent event schedules discriminate the model without changing
the original accounting predicate or claiming a guest timing result.

The current negative and matching control prepare eight active workers, each with
one million voluntary yields. Exact pre/post snapshots must show the same run and
all eight workers still active around the unchanged `accounttest busy 3000`.
Worker completion remains bounded by the original deadline. Yield iterations are
not presented as physical switches. The fault and control produced handler
statuses one and zero respectively; both completed their declared workload.

The first missed mutant and the too-short preparation remain two rejected boots.
Their explicit successor selection neither rewrites their statuses nor grants
them credit among the 43 valid native negative/control roles. Structured handler
status, run identity, activity snapshots, final completion and native predicates
remain mandatory. The generated Bash adapter invokes the native helper in an
error-propagating context; four injected boundary failures prevent false
completion. This preparation changes the discrimination workload only, without
changing accounting policy, thresholds or timeouts.

## Assertion record policy scope

The inherited assertion-record collector originally rejected the authorized
CPU-local policy in `AGENTS.md` as an unrelated protected-file change. The
current-only scope binds both the exact accepted continuation blob and the
already-declared current document digest. Other protected files remain checked.
All nine original static predicates, the bounded record layout and emission
rules, hosted actual-C roles, parser fixtures and runtime record chronology
remain unchanged. The original static rejection occurred before any hosted
compilation or guest launch and remains preserved.

One exact-policy positive and fourteen causal rejecting controls exercise the
actual static-check fragment. Additional ordinary compatibility controls reject
unreviewed native producer versions and unrelated contract changes. Record
validation consumes the already collected current assertion-context population;
a policy-only successor does not create another VM or replace a failed boot.

## Exact transport storage

The complete review population exceeds the former 16-GiB logical transport cap.
The current transport retains the same chunk format and all per-file, reference,
member, archive, path, mode and hash checks. New manifests declare a bounded
32-GiB logical envelope; existing 16-GiB manifests retain their own enforced cap.
Sparse reconstruction decodes every object, preserves zero regions as holes,
retains the exact final extent and verifies the original full-file hash.
Admission probes actual filesystem support and budgets rounded nonzero allocation;
a dense filesystem still requires the full logical allocation. This changes
storage representation only, with no runtime, timing or guest-validation effect.

Both native transport versions retain all existing positive/negative controls.
The successor additionally covers sparse interior/tail/empty files, constrained
capacity, dense fallback, legacy/unknown bounds, zero-object corruption after
initial validation and causal mutations of the actual reconstruction source.
Exact ordinary input compatibility is checked separately. A transport PASS is
not a product approval; the final archive still requires isolated consumption.

The inherited fixture population exposed a validator provenance gap: the
CPU-local branch returned before checking explicit base/branch overrides. The
original stale-base negative and all 60 partial fixture artifacts remain intact.
The exact current-role guard now rejects that mismatch. A named, hash-bound
fixture continuation executes the unchanged native negatives against the same
workload capture; no boot is added. Actual-source mutants and malformed
continuation controls exercise the guard and its immutable selection protocol.

The final hosted release evidence separates eligibility from actual placement.
The first mask-only finite baseline control failed at 180 seconds despite an
allowed set of twelve CPUs. The read-only snapshot put every worker on CPUs
0-3; the real host boot isolates 4-11 from scheduler load balancing. A new
predeclared condition placed only the eight owned contenders on distinct
isolated CPUs, preserving every native operation and timeout. The unchanged
baseline completed in 0.223 seconds; normal, UBSan and ASan current roles all
completed. These are hosted control observations, not kernel speedup figures.
The worker records bind actual executable, PID/TID/start time, before/after
CPU masks and CPU readback. The agent retained its original affinity, and no
host isolation, scheduler policy, quota, guest topology or unrelated task was
modified. The isolated replay validates these records without affinity writes.

## Hosted ticket-release capacity condition

The original eight-thread hosted release run exceeded its unchanged 180-second
bound with four schedulable CPUs. That failed population remains immutable.
The maintainer authorized a finite control using twelve available CPUs only for
its own hosted children, after every VM in the campaign stopped. The initial full-mask control still timed out on that exact baseline. Read-only
thread records showed all eight workers on CPUs 0-3; boot parameters isolate
CPUs 4-11 from ordinary load balancing. A predeclared finite continuation used
the authorized CPU set to place only owned worker threads on CPUs 4-11, with
CPU/TID/start-time and affinity readbacks. The exact
retained accepted-baseline executable ran first, followed by current normal,
UBSan and ASan roles. Each retained the eight workers, 160000 operations and
original deadline; all completed their native release predicate. The parent
kept its four-CPU affinity. No guest affinity, host quota or workload was changed.

This establishes completion in that explicitly declared hosted condition. It
does not establish a universal cause for prior timeouts or a guest speedup.
The record consumer validates the original timeout, authorization, exact source,
process lifetimes, population, raw native commands and four emitted-code roles.
Thirty-one causal record mutations reject at their intended checks, including
worker ownership, lifetime, actual placement, the original authorization bytes
and preservation of the failed full-mask control. Delivery
replay decodes those executions and rechecks the objects; it does not rerun the
hosted stress population or change affinity.

## Functional validation and review boundary

The current frozen runtime completed 39 ordinary boots in thirteen conditions,
with three distinct consecutive valid boots per condition and 1014 canonical
commands. The seventeen native families and the required scheduler, ownership,
wait, timer, input, mapping, quarantine, production and focused CPU-local roles
passed their native predicates. Additional diagnostic, destructive, reference
and control boots retain separate populations; they are not ordinary credit.

The original failed attempts, compiler diagnostics and transport rejections
remain visible. Narrow validation successors bind their original inputs and
retain the functional oracles. The rejected predecessor mixed-priority run is
still not fully causally attributed; subsequent current-candidate success does
not retroactively explain that capture.

Optional elapsed-time comparisons remain unqualified where declared. Static
GS access, real counter/lock behavior and functional progress do not imply
latency parity with Linux. Approved maintainer progress remains 2/13. Final
Git identities, archive integrity, included inputs and actual isolated replay
are recorded in the external delivery receipt; neither executor validation nor
transport replay grants independent review or physical approval.
