# Image snapshot consistency

## 2026-10-21 UTC: implementation plan and acceptance boundary

The maintainer authorized a localized observer/caller correction over delivery
`96b9adf8e529defdaac4bb396148e920efd1020f`. Approval remains 4/13. The historical
DEVICES panic was selected on HPET and preceded the command. Its internal
rejection branch was not captured. The real-C legal-owner-lifecycle example
demonstrates an integration defect, not that historical branch's cause.

The Linux host interruption is separate: retained EFI pstore records PID 1
(`systemd`) terminating with SIGSEGV and `Attempted to kill init`. Several
processes attempted core dumps immediately before that panic. The initiating
cause is unknown. Initial repository status was clean at the delivery commit.

## Read and write inventory

`paging_image_boot_check` is called at ACTIVATION, DEVICES, WORKLOAD and
LIVE_SCRATCH. ACTIVATION is single-CPU, IF=0, before concurrency. DEVICES is
after service release and shell startup, with reaper and task creation active.
WORKLOAD and LIVE_SCRATCH are laboratory thread callers. The snapshot API also
serves stack tests, TLB leaf counting, the TLB image exporter and the protection
exporter. Exporters delimit a collection and require final successful closure;
partial callbacks are not accepted evidence.

`g_boot_build` registers all main-root tables, including device and stack
windows, before activation. `paging_build_abort` releases only unpublished
construction. Activated main tables and static owner records live for the boot.
SELFTEST scratch tables are also retained for the boot; preparation releases
only unused, unpublished allocations. No observer dereferences stack backing.
Retiring/freeing task backing therefore cannot invalidate a table/owner pointer
held by the reader. Version checks alone would not establish this lifetime.

Paging writers serialize with `g_paging_lock` and bracket changes with the
mapping epoch: stack install/remove, device install/remove/initialization, and
SELFTEST scratch prepare/replace/clear. Hardware A/D changes are irrelevant to
protection and excluded from exported flags. Legacy map allocation rejects
changes after activation. Bootstrap-root reclamation concerns a different root.

Owner reservation, reuse and reclamation are serialized with the stack lock;
task identity binding/publication also occurs under scheduler ownership.
Every owner writer uses the record's atomic odd/even sequence, with checked
nonwrapping generation/sequence. Prepared take/bind/return changes identity
without changing PTEs. Mapping install/remove couples owner state with the
paging epoch. Retirement ACK and eventual backing release retain existing
quarantine and lifetime contracts. The observer takes none of these writer
locks and never retains CPU-local pointers.

## Planned protocol and fixed budget

A single observation distinguishes success, transient instability/busy,
stable violation, invalid API use, capacity, callback failure and exhaustion.
It captures bounded owner views, plans coverage from those views, walks every
admitted table and validates owner versions and the mapping epoch before
publishing the result. `out` is unchanged on every failure.

A failure depending on an owner is corroborated against that owner's sequence;
overlap depends on both owners. An unrelated owner change does not excuse
corroborated ownership corruption. Immutable image permissions, root, malformed
entries and guard permissions cannot be legalized by another writer. A coverage
or owner/PTE mismatch requires the protecting versions/epoch to remain stable
before classification as a violation. No failure becomes success by repetition.

The no-callback caller has **four attempts maximum**, fixed before collection.
Each attempt retains the existing 8,192 unique-table/16,384 table-visit bounds,
512 entries per table and 1,665 owners. Coverage planning compares each pair at
most once. These are structural work budgets, not calibrated elapsed-time
limits. No kernel deadline is extended, and no clock read is needed to enforce
the observation budget. Retry is allowed only for a transient result and an
eligible interrupt-enabled scheduler context after the bootstrap handoff.
DEVICES runs on the BSP bootstrap/idle stack and may voluntarily schedule; it
does not block on a wait object. Interrupt, exception and preempt-disabled
contexts cannot retry. The observer
releases its workspace and voluntarily schedules between attempts. It never
waits while preventing a local writer from running. A caller that cannot allow
writer progress receives the transient result immediately. Budget exhaustion
is a distinct failure with the first rejection retained.

The callback APIs remain **single attempt**. Their existing collection format
is unchanged: emitted records are provisional until final successful closure;
a rejected collection is discarded by its consumer. There is no callback retry
and therefore no mixing of attempts. Boot retries use no callbacks. Diagnostic
printing follows release of the workspace; no critical writer lock, heap or
clock is required.

## Finite validation plan

Run the real constructor, walker, ownership and observer/caller boundaries in
normal, UBSan and ASan, with NX enabled/disabled. Preserve the received harness
and its original results. Cover legal lifecycle changes at planning/walk/final
validation, active writers, busy workspace, stable permission/root/guard/owner
violations, untouched output, exhaustion, callback failure and discarded
export, owner reuse, actual writer threads and causal mutants. Distinguish
deterministic interleavings, threads and guest CPUs in the receipts.

Repair host evidence persistence before validation; prove raw snapshots and
structured mismatch details survive rejection and write failure. Use terminal
diagnostics without resuming a failed native clock. The closed placement
experiment remains history, with no renewed host tuning authorization.

After host proofs, freeze current build roles and execute one planned population
of the 43 scheduler-negative/control roles, the 39 ordinary boots/1,014 commands,
17 native families, scheduler/TASKMAN/soaks, GS/preemption, locks, timers,
mappings/ACK/quarantine and production/readback. No runtime evidence inherits
the old candidate identity. Native statistics has one normal Q35/KVM/SMP8 slot,
eleven commands and all three unchanged workloads, with actual TSC selection.
A refused qualification or failed role is retained and blocks closure; no
replacement without a demonstrated correction and explicit successor plan.

Retain source, candidate, toolchain and invocation identity. Final review remains
BLOCKED_FUNCTIONAL until these obligations pass. Delivery/replay do not confer
maintainer approval. No C5, push, physical capture or comparative-speed campaign.

The [Linux sequence-counter documentation](https://www.kernel.org/doc/html/v5.9/locking/seqlock.html)
was consulted only for the progress and pointer-lifetime caveats; implementation
and evidence are specific to the HobbyOS writers above.

## Guest proof and finite roles

The additional SELFTEST command `wxtest snapshot` runs once per boot. It uses
permanent fixture storage, exact task handles and eight ordinary child tasks.
The first scan opens the writer after capturing owners and permits its first
creation to complete with interrupts enabled. Its rejection must name an owner
slot/generation belonging to those children. Thirty-one further single-attempt
observations use no injected wait. All eight child lifetimes must reach actual
reaper retirement, followed by a complete bounded snapshot and writer retirement.
Creation overlap is counted only when the same observation ID surrounds the
whole creation. CPU masks show sampled participation, not simultaneous-cycle
execution. No task/owner/PTE writer is replaced or weakened.

The test budget is 32 observations, eight children, and an independent fixed
60-second test completion budget, declared before collection. It does not change
any kernel deadline. Two extra guest roles use Q35/KVM/SMP8 and Q35/TCG/SMP4 with
NX disabled, each with `wxtest snapshot`, `lockdiag check`, `clockdiag check` and
`irq check`. They add no credit to the 39-boot matrix. Production does not link
the fixture, checkpoint function or laboratory command.

The numeric observation diagnostics are decoded by the enums in `image_walk.h`,
which are part of the candidate's source closure. Existing SCAN/export formats
remain unchanged. An OBSERVATION line is emitted after ownership release for a
failed or retried boot/runtime audit, and retains the first reason and the final
attempt's reason. An exhausted collection never emits a successful SCAN line.

## Diagnostic correction before the current population

A causal C assertion found that a stable ownership-overlap rejection could
retain the last captured owner's sequence instead of the implicated owner's
sequence. The verdict was still a rejection. Capture-time generation could also
be replaced by a later view when a legal writer intervened. The observer now
records primary and secondary owner generations and sequences independently,
including stable failures, and preserves the first raw generation during owner
capture. Global coverage failures do not name an unrelated last-visited owner.
The regression adds a real lifecycle change during owner capture and checks
both owners in a stable overlap. A fourth mutant discards the diagnostic
versions; normal, UBSan and ASan reject all four mutants in both NX modes.

The first source population is retained separately: two snapshot boots, four
scheduler roles and one normal native-workload attempt. That SMP8 attempt
completed eleven commands and three functional workloads on KVM after CPU 4
failed native frequency qualification. It has zero native-workload credit.
The later launch refusal was an intentional maintenance boundary, with no new
guest and no interruption of the preceding guest. The corrected source requires
its own finite population. No earlier guest result becomes current-candidate
credit, and the frequency refusal is not erased or attributed to this diagnostic
correction.
