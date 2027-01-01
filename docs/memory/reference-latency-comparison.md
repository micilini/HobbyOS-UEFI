# Memory latency and reference workloads

The measurements below come from separate experiments. Each uses different
work and timing boundaries. The results help identify mechanisms worth
testing in HobbyOS. They cannot rank kernels by speed.

On 2026-10-10 the maintainer adopted 50,000 ns as a reported optimization
reference. Crossing that value alone would no longer stop development.
Clock validity, the original observer qualification, correctness, complete
coverage and preservation of failed attempts all remain mandatory. No
comparison has established a replacement threshold. This document records
the investigation and leaves acceptance to the maintainer.

## IRQ-off tracing and device mapping

The earlier IRQSOFF experiment used guest kernel **6.12.112**, built from
source with tracing enabled. The available 6.12.111-1 binary lacked that
tracer. The virtual machine used Q35/KVM, eight vCPUs and 2 GiB of memory
with ordinary background load on the laptop. The guest used queued
spinlocks, voluntary/dynamic preemption and kvm-clock. PREEMPT_RT and
paravirtual spinlocks were disabled.

The measured maximum was 264 µs on CPU5 while mapping and unmapping memory.
The trace history overran. An independent check confirmed the maximum
snapshot, and the full history remains incomplete.

Sixteen workers ran 1,024 iterations each, using `mmap`, protection changes,
loads, stores and `munmap`. This workload omitted the explicit all-CPU
WBINVD requests, guarded task lifetimes and first-fit bitmap work measured
in HobbyOS. The reference tracer measured between IRQ hooks. HobbyOS
measured a larger enclosing interval. A comparative acceptance rule would
need matched roles, workloads, configurations and timing boundaries, with
the failures from each run preserved.

The source review on 2026-10-10 compared selected call paths in the tested
6.12.112 release and version 7.2.9. The session identified by
`20261010T161738.618351Z` recorded file hashes, sources, configurations and
differences. HobbyOS implements its own synchronization and measurement code.

On 2026-10-15 the [entry-residual investigation](observer-entry-residual.md)
replayed three later boots of guest kernel 6.12.111 without starting
another VM. The nine valid 16-KiB BAR cycles took 15,381 to 169,209 ns,
including kprobe instrumentation and an explicit drain. Those samples
measure device-mapping operations. The reference guest did not run the
HobbyOS observer-stability checks.

## Owner release and new arrivals

The tested x86 guest released its queued lock by changing the ownership byte
independently of queue admission. The generic ticket-lock implementation
reviewed in version 7.2.9 uses a similar separation between releasing a lock
and issuing tickets. The guest ran the queued implementation.

The original HobbyOS `spin_unlock` used compare/exchange on the entire packed
ticket word. Each new arrival changed the next-ticket halfword, forcing the
owner to retry even though it still held the lock. Injecting one arrival
before each comparison led to 33 release attempts for 32 arrivals. This
reproduced a progress problem in the original function. The earlier maximum
had no corresponding count of release attempts.

The independently written x86-64 correction advances only the low owner
halfword with one locked ADDW. The ticket word remains naturally aligned and
the existing FIFO admission, no-barging trylock, and object layout remain.
The operation cannot carry into the next-ticket halfword on owner wrap. Its
locked memory operation and compiler memory clobber publish protected stores
before the next owner's acquire load. The existing diagnostic hook remains
before actual release, and IRQ restoration remains after release. No fence
or ICR/TLB/cache publication ordering is weakened.

The locked operation gives stronger ordering than a release store. It removes
the software retry loop. Cache coherence, SMI, host scheduling and the locked
instruction itself can still delay the caller. All of that time remains in
the outer observer. `scripts/test-spinlock-release.py` executes the actual
functions in normal, UBSan and ASan modes, including FIFO contention,
160,000 protected acquisitions per mode, payload publication, wrap, trylock,
and exact original IRQ flags. Its old-source control and emitted-instruction
check are separate from guest timing proof.

## Other mechanisms and their applicability

| Mechanism reviewed | Conclusion for HobbyOS at the time of the experiment |
| --- | --- |
| Queue-local spinning | Local queues can reduce cache-line traffic under contention. They require CPU-local nodes for nested acquisitions, fairness and lifetime checks. The release correction retained the FIFO lock. |
| Conditional `CONFIG_GENERIC_LOCKBREAK` | Some configurations restore interrupts between failed trylock attempts. The tested guest did not use this path. Enabling interrupts after reserving a FIFO ticket could let an interrupt wait behind the owner it interrupted. |
| PREEMPT_RT | The tested guest ran without RT. Sleeping locks and threaded interrupts need different context and scheduler rules. |
| Per-CPU page lists and SLUB fast paths | Both require CPU pinning and synchronized slow paths. HobbyOS already prepared heap growth privately and rechecked first-fit under the lock. The retry arose during lock release. |
| Range cache maintenance | Flushing individual cacheable addresses requires feature checks, TLB ordering and barriers. Global WBINVD remains necessary in some cases. At this point the HobbyOS global writeback API had no validated range contract. |
| TLB requests and SMP completion | HobbyOS binds each request to its root, targets and generation. It uses INVLPG for up to 64 pages and full-context invalidation above that threshold. Reuse waits for all acknowledgments after the work finishes. |
| Clock publication | HobbyOS checks its KVM provider against HPET and uses HPET as a fallback. The two versions reviewed had identical pvclock code. The release retry gave no reason to change the clock. |
| IRQ trace hooks | The tracers use different measurement boundaries and policies for disturbed samples. HobbyOS retains every eligible maximum, the original allowance, nonreturning publisher handling and full path coverage. |

## Physical capture on 2026-10-10

The 2026-10-10 11:58:21 physical capture has 264/264 CPU/path cells and no
invalid or missing cells. All 24 CPU frequencies qualified, but CPU5's post
observer envelope was 317,054 cycles against its frozen 307,154-cycle allowance.
That qualification failure remains. Under the original strict rule,
248 cells reached or exceeded 50 µs. This run failed acceptance.

The CPU1 maximum is a 4,742,262-ns enclosing shootdown/writeback observation.
Its same-event WBINVD bracket has 13,750,693 cycles and a conservative minimum
of 4,265,679 ns using the validated upper frequency. Request 3712 has all
24 ACKs and every target completed. The interval includes cache maintenance,
fences and possible asynchronous interference. The reference workload omitted
this operation, so its 264 µs maximum cannot supply a threshold for this event.

Ten malformed bootloader bytes precede kernel entry in that raw serial file.
The kernel suffix reconstructs with 222,538 valid CRC records, but this does
not repair the original full transport. The separate UART correction stops
reinitializing/clearing an already initialized transmitter between fragments.
Its before/after device-model tests and new QEMU boot are distinct from the
ticket-lock change. No physical success is inferred from hosted UART stubs.

## Output policy adopted in October 2026

`irqlatency serial` remains schema 4 and retains its strict historical
semantics. `irqlatency reference` is an explicit schema-5 successor for the
owner's new policy. It performs exactly the same workload, measurements,
calibration, terminal audit and deferred proof export. It reports the 50-us
comparison as `BELOW`, `EXCEEDED`, or `UNAVAILABLE`, independently of measurement
qualification. Invalid clocks, observer failure, missing cells, invalid
records, functional failure and transport failure still reject the command.
A value equal to 50 µs counts as `EXCEEDED`.

A qualified reference command may complete successfully above 50 us. Its
footer still says `timing_acceptance=NOT_GRANTED`. This records completion
of the diagnostic alone. A comparative claim or a full functional campaign
requires separate evidence. The operator must declare the expected version
and policy to select the correct parser. Raw cycles, maxima, losses,
allowances and previous verdicts are never rewritten.

## Successor diagnostic and preserved guarantees

The first successor VM was a declared Q35/KVM/SMP8, 2-GiB diagnostic with
ordinary placement, the unchanged workload, timebase and outer primitive,
and no host trace or application suspension. The real lock progress command
completed 160,000 acquisitions on eight CPUs with no exclusion or IRQ-flag
violation, no barging and all eight workers retired. The UART repair, owner
release change and output-policy successor are separately listed candidate
deltas. A single lower maximum cannot uniquely attribute improvement to one
of them. Every failed attempt remains in the history.

The complete schema-5 reference command reconstructed 88/88 qualified cells,
16 retired stress workers, 29,703 retained TLB records (3,999,338 bytes), and
2,560 terminal service generations without transport loss. It retained 49
cells at or above the 50-us reference. The largest enclosing estimate was
1,547,664 ns on CPU1 in the heap path. This diagnostic qualified under the
new reference policy. It exceeded the earlier limit and provided no basis
for a comparative claim. The original functional and native campaign was
still pending at the time.

The same event contains metadata operation sequence 140, owner 134/generation
4, continuous mask segment 5824, with 3,954,188 raw cycles and a conservative
minimum of 1,496,169 ns. Its 914-cycle acquisition wait is separate. The first-fit
stage visited 1,004 blocks before the isolated operation began. The operation
ends before telemetry publication and before the corrected owner-release
instruction. This locates the delay, but the evidence cannot isolate guest
instruction cost from host interference.

This boot selected the HPET fallback. CPU2's fourth independent qualification
bracket was 150,923 ns, above the unchanged 100,000-ns qualification limit.
The kernel unregistered the rejected page. The other seven CPUs qualified,
which is insufficient to select the all-CPU KVM provider. The fallback passed
its functional checks. Consequently this run is not a controlled speed
comparison against an earlier boot that selected the KVM provider.

The one-second elapsed request deadline, exact IRQ flags, all-CPU readiness,
ACK after actual invalidation/writeback, quarantine, guards, W^X, full PMM
representation, stack/frame limits and first-fit allocation stay intact.
The selected boot included no USB deployment. At the close of this experiment,
the functional and native campaign and comparative acceptance methodology
remained outstanding.

The architectural review also used the
[Intel architecture manuals](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html).
