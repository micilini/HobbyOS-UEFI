# Qualified native TSC timekeeping

## Contract and implementation

The accepted parent is `0797bbbf1232528d6265d37a1150e81ede463afe`.
The 2026-10-18 maintainer instruction authorizes native TSC, then qualified KVM
pvclock, then HPET, with a single selection before the interrupt release.
This document describes the implemented provider and its contracts. The dated
continuation record and source-bound gate report state the actual validation
status. Prior source/record replay and physical limitations remain in the
received independent review. Approved progress remains 4/13.

All time consumers retain the same public nanosecond domain and deadlines.
HPET remains mandatory; the BSP owns the global clockevent and every LAPIC
keeps its 1000 us period. No scheduler policy, timer distribution or CPU
enumeration changes are authorized.

## Capability and ordering

Native qualification requires the Intel vendor, available CPUID leaves, TSC,
MSR support, SSE2 and invariant TSC. Every participating CPU records raw capability leaves,
including the optional RDTSCP and TSC_ADJUST bits. The chosen instruction is
`MFENCE; LFENCE; RDTSC; LFENCE` with a compiler memory barrier. It does not
depend on the observer's alternate ordering knob or RDTSCP availability.

CPUID.15 may provide crystal Hz times numerator divided by denominator. All
three fields must be usable; overflow and unsupported leaves reject that
ratio. CPUID.16 is retained only as descriptive data. It never supplies a
conversion frequency. A usable announced rate must agree with independent
HPET calibration; disagreement rejects native TSC for the whole boot.

## Finite frequency and offset qualification

Each CPU retains four ordered HPET brackets, separated by 20 ms of HPET time.
Each wait has a one-million-poll limit and a 100 ms reference-time limit.
Calibration intervals must be between 10 and 100 ms. The maximum individual
bracket is 100 us. The complete frequency uncertainty interval, not just its
midpoint, must fit the selected rate within 1000 ppm. The maximum admitted
frequency is 100 GHz and minimum is 1 MHz; these are checked arithmetic
representation limits, not estimates from the host or processor name.

Calibration revision 2 chooses a center from the complete feasible integer
range. For each measured interval `[a,b]`, the unchanged containment predicate
is equivalent to `ceil(b * 1000000 / 1001000) <= f` and
`f <= floor(a * 1000000 / 999000)`. The implementation intersects these bounds
with every original measured interval and the supported frequency range, both
locally and across all CPUs. An available CPUID rate must lie in that range.
When CPUID provides no rate, the midpoint of the feasible range is selected. All original containment, bracket,
conversion and synchronization checks still run. An empty range rejects the
source without another sample, retry, adjustment or changed tolerance.

The retained CPU 2 rejection in the previous candidate has measured intervals
`[2609600208,2612624887]`, `[2609648934,2612517107]` and
`[2608228874,2612736827]`. The former measured-intersection midpoint,
2611083020 Hz, fails the third containment predicate. Its feasible center range
is `[2610126701,2610839713]`; the four-CPU intersection is
`[2610491822,2610839713]`. Actual-C tests use the retained HPET brackets and
unchanged predicates to reproduce the rejection and validate the correction.
This proves a frequency-selection defect in that capture. It does not identify
the cause of the earlier image-audit panic or Linux host panic.

`TSC_SOURCE` adds `calibration=2`. The decoder independently reconstructs the
integer range and binds this revision to the current source contract. Missing
or revision-1 tags cannot validate a revision-2 candidate. Historical direct
replay retains the former midpoint semantics when the tag is absent.

The 1000 ppm rate budget permits at most 1 ms of scale error in a one-second
service deadline, before the separately bounded offset/reference uncertainty.
It is ten times tighter than the existing KVM reference-rate predicate; no
consumer deadline is extended. Integer conversion reserves one additional ppm
for multiplier rounding and proves that reserve from the generated multiplier.

After all CPUs are online/prepared, the BSP sends eight generation-tagged
mailbox exchanges to each AP. APs service these requests in their existing
IF=0 release wait, after main-root and GS binding. Each exchange retains BSP
send/receive and AP receive/send counters, identity, generation and ACK.
The BSP visits all APs in each round, rather than completing every round of
one AP first. This retains exactly eight exchanges per AP and the same error
budget, while limiting avoidable aging of an early AP's latest observation.
The actual-C delivery control adds a two-millisecond gap between completed
exchanges; the batched-order mutant then fails the unchanged qualification.
This control does not attribute a host cause to the real rejected boot.
The AP-minus-BSP interval is `[AP_send - BSP_receive, AP_receive - BSP_send]`.
Both directions are therefore bounded without pretending simultaneous reads.
Intervals are projected to the common final reference time with the declared
relative rate uncertainty before intersection. The worst pair of projected
CPU intervals must be no wider than 100 us, and each CPU must be within 50 us
of the BSP domain. These are at most one tenth and one twentieth of the LAPIC
period; an uncertain exchange is not a positive synchronization proof.
No CPU is removed when the source is rejected. A missing or stale ACK rejects
the source; the original mailbox remains allocated for a late responder.

No writes to IA32_TSC or IA32_TSC_ADJUST are introduced. TSC_ADJUST is read
fault-safely only when advertised and recorded as diagnostic state. The
existing KVM anchors are already established when cross-CPU qualification
finishes. A CPU requiring adjustment is therefore rejected rather than
modifying an anchored counter. This is the explicit refusal alternative in
the instruction, not a simulated claim of an architectural adjustment.

## Publication, readers and failure

HPET=1, KVM=2 and FAILED=3 retain their historical meanings. Native TSC uses
source 4 and epoch 4; terminal native failure uses FAILED with epoch 5. KVM
failure retains epoch 3. The selected scale and common origin are immutable.
Publication follows all local proofs and the final SMP decision.

The reader requires stable local identity under IRQ exclusion. It uses a
nonblocking reentry guard, an ordered counter and checked integer conversion.
Local counter regression/stall is checked before any global monotonic floor.
Only rounding can produce equal nanoseconds from advancing counters. Failure
does not modify the caller's output, reset time, extend a deadline, recalibrate
or switch providers. Terminal provider state persists.

The ordinary advancing-counter reader has no MMIO, CPUID, RDMSR, allocation or instrumented lock.
A reference is due after one second of converted local progress; that call
explicitly performs bounded HPET maintenance. Counter progress checks run on
every read, so a stopped counter cannot suppress detection by postponing the
reference. A repeated raw counter first enters a separate bounded HPET progress
check: two counter periods plus two HPET resolutions are allowed. The counter
is reread after each HPET sample, and progress is tested before elapsed-time
failure. A descheduled reader therefore cannot pair an old counter with a
new reference. Repeated reads are not themselves an elapsed-time estimate.
The public clock's legacy read-count stall guard does not classify native TSC;
native failure is governed by this reference-time check. Idle CPUs have no active reader obligation until their next call,
which must service an overdue reference before returning time. Four reference
attempts are allowed only for uncertain brackets; disjoint rates fail at once.
Production keeps safety checks; debug retains the bounded raw reference record.

The existing HPET32 exclusion in lock-statistics timestamps remains. The graph
can count operations without a timestamp; an unavailable timestamp never
disables lock dependency validation. Native reference/reader paths cannot
acquire the graph, heap, serial or any public spinlock. The provider refuses
native qualification on HPET geometry that would require such a lock.

Native TSC has no KVM pause notification. A pause with coherent forward
counter/reference progress may pass; an unexplained offset/rate change fails
closed. KVM retains its own stopped-bit and anchor protocol. There is no
claim of live migration, hotplug or physical qualification.

## Evidence and finite populations

The new gate composes the existing native collectors rather than replacing
their tests. Actual-C arithmetic and controller tests run normally, with UBSan
and ASan, including negative source mutations and independent integer oracles.
Guest roles distinguish real native execution, absent capability/HPET,
rejected qualification, retained KVM, runtime failure and pause/resume.
The native-positive role has three predeclared boots. Separate SMP8,
KVM/HPET fallback, rate/offset rejection, pause and readback controls each have
one declared boot. Each of four destructive fixtures has one owned boot. Failed captures remain separate and do not count.

The current debug matrix retains 39 boots, 13 conditions and 1014 canonical
commands, with the lock validator active. All seventeen native families,
scheduler/TASKMAN soaks, GS/preemption, mapping/quarantine and production/five
payload obligations remain mandatory. Debugger readbacks are separate roles.
Every result is source/build/candidate/VM-bound; historical decoders remain
available with their original schema. New source/epoch interpretation requires
the named current contract and its actual producer identity.

The lexical consumer and writer inventories precede implementation and remain
inputs to review. Source-level removal of device reads is not a speedup
measurement. An optional benchmark, if feasible, requires its own finite plan.

## Boot and public sample identity

`clocksource_prepare_local()` runs on the BSP and each AP after main-root and
GS binding. The native preparation records capabilities and HPET brackets
without writing a counter MSR. APs service the generation-tagged mailbox in
`irq_bootstrap_cpu_wait_release()` while IF remains zero. The BSP's existing
`clocksource_select()` call completes the native synchronization decision
before reporting the provider and releasing interrupts. This uses the existing
CPU set and release barrier; it does not add a scheduler callback or an IPI.

For a native public sample, `counter` contains the raw ordered TSC, `ns` is its
checked conversion to the common origin, `source` is 4, `epoch` is 4 and
`retries` is zero. Reference-attempt counts belong to the separate reference
record, not to the sample's retry field. HPET/KVM samples retain their earlier
interpretation. FAILED=3 remains a provider ID; native terminal epoch 5 is
distinct from the existing KVM terminal epoch 3.

The global monotonic floor is observed before reading the local counter.
Local raw regression and bounded lack of progress are checked independently.
An older concurrent sample can legitimately be overtaken by another CPU's
publication; the validator does not compare it against a later global value
and then claim that concurrency itself proves a synchronization failure.

## Gate and authority boundaries

The public gate is `scripts/test-tsc-clocksource.sh`. Its actual modes are
`plan`, `host`, `build`, `qualification`, `boot`, `smp`, `watchdog`,
`observation`, `regression`, `production`, `fixtures`, `verify`, `report` and
`all`, with `--evidence <directory>` and optional `--scratch-parent`.
`report` consumes the recorded proofs and preserves missing/failed obligations;
`verify` requires the complete functional report. Neither output is maintainer
approval. The exact plans and candidate flags remain inputs, not directory
labels used as a substitute for source identity.

The 39 ordinary boots use the unchanged thirteen inherited CPUID and machine
profiles: 27 selected HPET and 12 selected KVM. Their 1,014 commands are current
runtime regression evidence, not 39 executions of the native selected reader.
The three consecutive native SMP4 roles, the native SMP8 capability role and
the separate production readback provide their own native execution evidence.
Destructive faults, debugger stops and the placement experiment remain separate
roles and do not increase the ordinary matrix's count.

The original native-statistics boot completed its eleven commands with HPET
selected after an uncertain SMP offset interval refused native TSC. That refusal
is retained. The one subsequently authorized CPU-placement control isolates an
environmental condition without changing the candidate, limits or commands.
Its actual result belongs to the separate control receipt and final report;
it must not be interpreted as a retry policy for the original population.

## Consumer repairs and preserved failures

The independent control readback contains valid raw bytes but the original
consumer rejected QMP's extended CPU identity schema. Its repair validates the
actual CPU/thread identity rather than dropping that check; it consumes the
same capture and receives zero replacement-VM credit.

The observer's current decoder gains source-bound native sample semantics,
with original-schema rejection, actual-C predicate tests and semantic negatives.
Synthetic endpoints and hosted execution do not qualify a new guest latency
series. The inherited real observer integration boot retains its actual KVM
provider. Comparative speed remains optional and unmeasured.

The assertion collectors stopped at source-provenance preflight, before their
guest populations. Their repaired current contract authenticates the immediate
accepted parent and preserves the older historical origin. Only the missing
dependent families are collected afterward; existing successful families and
ordinary boots are not relabelled or repeated.

The generated-code proof checks the fences around every actual native reader
site in retained ELFs. This complements the earlier header probe and original
codegen checks; it does not rebuild a kernel or infer nanosecond performance
from the instruction sequence.

The clockevent SMP24 collector recovered one interleaved shell marker using
its unchanged, bounded synchronization routine. The original timeout and raw
bytes remain in the attempt. No workload or VM was repeated for that recovery,
and no cause outside the captured serial interleaving is claimed.

## Hosted lock-progress continuity

The current hosted normal worker reached its unchanged 30-second deadline
before any guest role. Its executable is byte-identical to the accepted
normal executable. The complete 28 local dependencies and eight preprocessed
units (four in each of normal and UBSan) match; both freshly compiled binaries
also match the accepted executable bytes. The only changed raw header has no
active delta under these hosted profiles. No new worker execution or affinity
change is used to pursue a favorable sample.

The native family may reuse the two accepted hosted executions only through
this verified input closure. Nine causal negatives protect reference records,
source closure, active code, executable identity, the retained timeout and the
distinction between old executions and new work. Current guest progress on
SMP8 and SMP24, current builds, production and original negatives were collected
and passed as separate current roles. The timeout remains unexplained; equivalence does not prove
that the current host met its progress deadline or that the host caused it.

## Primary references actually consulted

* Intel SDM volume 1, 253665-093US, September 2026, tables 21-53/21-54,
  printed pages 21-59/21-60: CPUID.15 ratio/crystal and CPUID.16 specification
  fields. https://cdrdv2.intel.com/v1/dl/getContent/671436
* Intel SDM volume 3, 325384-093US, September 2026, sections 20.17.1–20.17.4:
  invariant rate, per-CPU adjustment and architectural ratio.
  https://cdrdv2.intel.com/v1/dl/getContent/671447
* Intel SDM volume 2B, 253667-090US, February 2026, RDTSC, printed page 4-559:
  ordering of prior loads/stores and subsequent instructions. The actual PDF
  hash and extraction status are retained in the external planning inputs.
  https://cdrdv2-public.intel.com/874245/253667-090-sdm-vol-2b.pdf
* Linux documentation, Timekeeping Virtualization for X86-Based Architectures:
  guest-counter domains and host preemption limits. Conceptual reference only;
  no Linux implementation is copied.
  https://docs.kernel.org/virt/kvm/x86/timekeeping.html

These are distinct editions. They are not a uniform assertion about every
chapter of the latest SDM, nor evidence that a historical failure had a
particular host cause.

## Outstanding functional evidence at collection closure

The complete seventeen-family ledger and all six inherited CPU-local terminal
fixtures passed after the consumer repairs. The ordinary matrix remains
39 distinct valid boots with 1,014 commands. These completed obligations do not
supply the unexecuted scheduler-negative population described below.

The unexpected `modal-stale-token-fault` capture contains an image-protection
panic before any framed test command. The VM automatically restarted and then
produced the expected injected-negative marker. The native verifier correctly
rejects the whole capture. The closed prefix has fourteen negative and fourteen
positive-control VMs; the failed attempt is separate, and fourteen of the
forty-three planned roles were not executed. None is replaced by a later boot
or accepted through a marker from the restarted guest.

The failed scan's walker and caller are byte-identical to the accepted parent.
An actual-C counterexample in normal, UBSan and ASan demonstrates that changing
an owner sequence while scanning valid tables rejects the snapshot and causes
the existing caller to panic; an immediately subsequent stable scan succeeds.
That result identifies a contract defect but does not prove the unrecorded
internal branch responsible for the real guest panic. No memory/runtime patch
was applied to reinterpret the captured failure or inherit old boots.

A proposed follow-up would preserve typed snapshot-rejection/version data and
separate transient observation instability from stable invalid permissions,
root or ownership. Any bounded retry would require its own correctness proof,
retain terminal rejection when no stable valid snapshot is available, and
revalidate affected candidates. Skipping the scan, accepting an inconsistent
snapshot or globally masking IRQs through it is not a solution.

The single authorized native statistics placement diagnostic selected native
TSC and completed two commands. Before the third, host-affinity verification
failed. The rejected thread snapshot was not serialized, so its precise TID
and mask are unavailable. The failure handler then stopped the guest through
GDB for its existing diagnostic; clock-panic bytes appeared after detach while
cleanup was running. That sequence has an intrusive-observer confounder and
no captured terminal TSC state. It proves neither uninterrupted native workload
success nor a particular clock/host cause. The failed attempt and post-failure
panic remain separate from intentional clock-fault fixtures, and there is no
replacement placement attempt.

The implementation therefore remains functionally incomplete for review.
The optional comparative-time limitation does not waive these missing proofs.
