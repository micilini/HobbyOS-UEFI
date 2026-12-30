# Processor-trace execution witness preflight

Recorded 2026-10-16 UTC after the owner requested continued performance
comparison and an explanation of the remaining difficulty. UID 0, clean
`feat/smp-concurrency`, parent `d08f67b798b393b77502d297218bf36a44353a0d`
and tree `c05e67bc88c347e82095c89513941d49269d6f1c` were verified first.
The runtime remains `ee56ce1be0413dacae5b76ddb71d92763c073c08`, tree
`7b5101ba4de21fc5bf3fa514d70957c98940e7b1`, with C/build digest
`fe18a8f08203755c0bb4e7c522c370f6c6bccfdc56b1136e06d0eb4830d11a51`.
No kernel build, guest source change or new VM occurred.

## Why the comparison remains difficult

The previous four checkpoint boots retain 16,384 attempts, 16,262 eligible
probes and 122 invalid probes. Replaying their original serial records gives
8,128 eligible post probes, of which four exceed their own CPU's frozen
allowance. There are zero clock-error rows and three observer-error rows.
These are rare maxima, not a license to omit inconvenient observations.

For the final control, CPU5's envelope median is 1,262 cycles before the load
and 1,246 afterward. Its post maximum is nevertheless 9,148 cycles against
the original 3,724-cycle allowance. The unchanged stability gate therefore
rejects that boot; the observer's maximum envelope cannot be treated as stable
overhead when qualifying the complete IRQ-off measurement. The allowance remains
exactly twice the same CPU's pre maximum, not a limit on the mapping operation.

The measured acquisition, complete cycle, request duration, observer envelope
and continuous IF=0 interval are distinct quantities. Matching request counts
or an isolated operation median cannot qualify them interchangeably. The
retained scheduler/KVM trace establishes some external intervals in earlier
experiments, but does not identify the remaining local execution delays.
Zero clock errors under the existing oracle do not prove a universally perfect
clock, and an execution delay is not by itself a defective counter.

The frozen ELF also places the readiness flag in a cache line shared with
failure counters and the beginning of a diagnostic record. Source/layout
inspection alone supplies no witness of a conflicting write during the
rejected probes. No false-sharing cause or padding patch follows.

## New bounded feasibility question

Intel Processor Trace might supply instruction-flow and cycle-packet witnesses
inside the intervals that scheduler/KVM tracepoints cannot explain. This
continuation tests only its host userspace transport and native decoding.
It does not substitute a new guest clock or repeat any closed VM population.

The actual host is still Ubuntu `7.0.0-28-generic`, boot
`dfd41302-6f8b-4f1f-9f72-845fb563ead8`. Its Intel PT PMU supports CYC, MTC and
TSC packets. Guest vPMU is disabled; that fact does not make host PT unavailable.
No affinity, quota, governor, module, scheduler, boot or global tracing setting
was changed. The existing host isolation remains unchanged.

The installed `perf` wrapper had no executable for this kernel. The exact
Ubuntu tools package `7.0.0-28.28~24.04.1` and its LLVM19 dependency were
downloaded and extracted under the task's ignored work directory, without
installing packages. The native executable reports `perf version 7.0.12`.
The initial missing-library condition has an offline reproducer; its original
attempt timestamp was not recorded. Six selected source files
were reconstructed from the original Ubuntu source archive and diff; none
of these six has a selected patch. An initially requested absent header is
recorded as a source-selection failure, not silently invented.

The independently written userspace helper executes 20,000 xorshift iterations,
prints a checksum and two local timestamps, and exits. It has no guest or
kernel-timing authority. The original finite plan consumed one untraced control
and one traced helper. The traced helper runs as UID1000, with privileged perf
limited to its own child. No system-wide trace was requested.

## Real collector and input repairs

The first capture was 309,820 bytes. Native decoding recovered the helper loop,
but the event attributes lacked TIME and CPU; decoding reported 332 errors.
Successful process exit was insufficient. Both the data and the rejection remain.

The concrete missing-sideband reproducer and negative controls preceded a
separate repair plan allowing exactly one additional host capture. Adding
`--timestamp --sample-cpu` produced a 315,068-byte record. This is the third
host helper execution in total and the second traced execution, not a hidden
replacement or a guest boot. This repair population is also closed.

The native decoder still reported 324 errors with implicit image lookup.
Supplying the nine executed ELF images with matching captured build IDs reduced
that to one, without another capture. The remaining error was a missing vDSO
instruction. A trace of this offline decoder's file accesses identified its
exact missing cache filename, `vdso`, distinct from the ordinary `elf` filename.

The vDSO bytes were read from the collector's own mapping in the same host boot.
The exact host `vma.c` source maps the shared boot-initialized vdso64 image.
The original capture did not carry a vDSO build ID, so this is explicitly a
source-based, same-boot reconstruction, not an originally supplied ELF record.
Native `perf inject` supplies the known build ID in a derived file; the original
trace remains intact. A binary comparison verifies unchanged AUX payloads in
the original and derived files. The explicit symbol root includes the executable images
and correctly named vDSO cache payload. Intermediate failures remain retained.

With those inputs, native decoding reports zero instruction errors. There are
19,999 taken loop-back branches and one return, matching all 20,000 iterations
and the independently recomputed checksum. There are 71,320 CYC, 21 TSC and
4,956 MTC packets, three AUX records, no loss records, no OVF packets and no
AUX truncation/overwrite flags. These facts establish the bounded host
instruction-replay preflight only.

An initial reducer counted every sample whose symbol was `trace_loop`, including
an asynchronous sample at offset 0x21. The correction binds the taken loop-back
instruction at offset 0x33 and return at 0x35 to the actual ELF. The original
wrong count and the first guard's exact source bytes remain available. The
new guard rejects missing time/CPU metadata, decode errors, loss, wrong image,
wrong branch, missing/duplicate control flow and diagnostic-to-timing promotion.
Its synthetic controls test that guard; they are not additional trace captures.
The final suite contains three positive controls and nineteen negatives.

## Remaining authority boundary

This pass does not establish a KVM guest instruction trace, guest CPU residency,
the guest/host time transformation, a complete IRQ-off boundary, or a unique
cause of the HobbyOS delays. Cycle packets do not timestamp every instruction.
No average tracing cost is subtracted. No rejected HobbyOS sample is promoted.

A guest experiment still needs a separately frozen plan, exact host and guest
executable closure, QMP/TID/VMCS identities, the clock bridge, bounded coverage
and storage admission. The present filesystem is below the unchanged native
four-GiB campaign reserve. No VM was launched to bypass either that admission
or the unresolved guest tracing contract. No prior evidence was deleted.

Work is in `backups/observer-execution-witness-work-20261016T011620Z/`.
Product status remains BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES;
approved progress remains 1/13. Physical capture remains PENDING_PHYSICAL_CAPTURE
with the maintainer. Production, cache history, synchronous release, quarantine,
the prior functional matrix and all original candidates remain unchanged.
No later roadmap implementation or push occurred.

Primary reference: Linux v7.0
[perf Intel PT documentation](https://raw.githubusercontent.com/torvalds/linux/v7.0/tools/perf/Documentation/perf-intel-pt.txt).
The delivered source receipt identifies the exact Ubuntu source used to inspect
the actual tool and vDSO behavior. Documentation is not evidence of guest causality.
