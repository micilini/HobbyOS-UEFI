## 2026-10-16 UTC — Explicit maintainer acceptance

The maintainer accepts the device-mapping implementation and authorizes moving
forward: APPROVED_WITH_TIMING_LIMITATION, approved progress **2/13**. See the
[decision and comparison policy](device-mapping-acceptance.md). This supersedes
older advancement blockers below without changing their measurement results.

The qualified temporal comparison remains incomplete. Missing authority for a
Debian/Linux comparison in QEMU is now a documented optional comparison, not
an indefinite development blocker. Correctness, integrity, production and
regression checks remain mandatory. No speed parity with Linux is established.
The runtime, production policy and quarantine are unchanged; subsequent roadmap
implementation is not part of this documentation/handoff. The final package
retains functional replay and selected diagnostics; its availability ledger
supersedes old paths after the owner's one-time backup cleanup authorization.

## 2026-10-16 — Host instruction trace is replayable; guest timing remains blocked

A bounded Intel PT feasibility test on the same host required no new VM,
runtime change, build, tuning or affinity change. One untraced helper and two
traced helpers were executed across an original finite plan and a separately
frozen metadata-repair plan. All captures and intermediate failures remain.
The exact native perf executable, executed ELF images and explicitly qualified
same-boot vDSO reconstruction now decode 20,000 iterations with zero instruction
errors or indicated trace loss. Three positive and nineteen negative controls
protect the preflight guard. See [the complete report](processor-trace-preflight.md).

The prior serial records replay to four excessive envelopes among 8,128 eligible
post probes. Similar medians do not repair those maximum-bound refusals. This
new host instruction replay establishes neither their cause nor a guest/host
clock bridge. No old result, allowance or eligibility changed. The unchanged
native four-GiB campaign reserve also prevents a new VM launch on the current
filesystem; no old evidence was deleted. Product status remains
BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES, progress 1/13, with
physical capture reserved for the maintainer and the current runtime preserved.

## 2026-10-15 — Renewed entry-residual diagnosis

The existing checkpoint candidate was exercised in four predeclared
Q35/KVM/SMP8/2-GiB boots under the same isolated host. One passed the observer
as a diagnostic; three retained POST_OBSERVER_REJECTION. There are 16,384
attempts, 16,262 eligible probes, 122 invalid probes and 24,345,155 lossless
host events. No new build, guest source change, additional tuning or Linux VM
was required. See [the complete report](observer-entry-residual.md).

Checkpoints localize three excessive probes primarily before the first entry
checkpoint and one in the subsequent register-save/fence interval. Two traced
excesses on CPU2 have no proved outside-guest overlap; their causes remain
unassigned. A final control exceeds at probe1, so discarding probe0 would not
repair the observations. Neither a single instruction nor a defective clock
is established. All original eligibility, allowance and qualification results
remain unchanged.

The retained Debian raw records also contain variable instrumented operation
durations, but no equivalent HobbyOS observer gate. Their exact replay creates
zero new boots and cannot supply the missing qualified comparison. Product
status remains BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES, approved
progress 1/13, with physical capture reserved for the maintainer.

## 2026-10-15 — Isolated host measurement completed

The owner restarted into the prepared host boot. The actual full-tick and
isolation masks are 4-11, with housekeeping IRQ/workqueue masks 00f. An explicit
native diagnostic role records QMP identities, owned thread-affinity changes,
shared quota and before/after placement without granting default timing authority.
The ordinary runtime and candidate remain frozen; no kernel build was repeated.

Four finite Q35/KVM/SMP8/2 GiB boots yielded three observer refusals and one
observer-qualified diagnostic. The two traces contain 22,818,790 events without
loss; all four boots retain 16,384 probes, including 79 invalid probes. There
are zero clock-error rows and three observer-error rows. The traced refused
4,640-cycle envelope has complete local coverage but no demonstrated KVM or
scheduler intersection in its leading/trailing segments. Its cause remains
unattributed. All three rejected maxima are the first probe and leading-dominant.

Isolation did not satisfy the stability requirement. No latency improvement
percentage, qualified comparison or new ordinary functional credit follows.
See [the complete experiment](host-tickless-measurements.md) for raw identities,
preflight repairs, controls, limits and preserved working copies. All owned VMs
and private captures ended. Production, the 39 ordinary boots, seventeen families,
synchronous release and quarantine remain intact. Status stays
BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES, progress 1/13; physical
capture is still reserved to the maintainer. No subsequent roadmap work or push.

## 2026-10-15 — Temporary host configuration prepared

The owner authorized a bounded host environment experiment. The existing
Ubuntu kernel supports adaptive ticks but the current boot has no selected
CPUs. A separate optional boot entry now prepares eight host cores and four
housekeeping CPUs while keeping Q35/KVM/SMP8/2 GiB and the guest frozen.
It is installed and syntax-checked, but neither armed nor booted. No new VM,
timing result or functional credit is claimed. Five positive and forty negative
offline controls cover boot and explicit thread-assignment facts. The ordinary
default-placement predicate remains unchanged. See
[the host preparation contract](host-tickless-environment.md) for exact source,
rollback, remaining profile integration and restart requirements.

The actual timer callback and residual causes remain to be measured; the prior
LOCAL_TIMER_VECTOR attribution does not prove every excess is a scheduler tick.
Product status remains BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES,
progress 1/13. Prior candidates, production, quarantine and all evidence remain.

## 2026-10-15 — Rejected post probe has a demonstrated host timer interval

A new finite diagnostic uses the existing entry-checkpoint profile, with the
ordinary runtime and production bytes preserved. Candidate
`fb035be8980f8e6318deeb7b73fa12974f19b102b8f61e87bb61b81938e76221` differs from
the ordinary latency image by its existing `IRQ_ENTRY_DIAGNOSTIC=1` flag. It
adds other existing diagnostic observations as well as the checkpoints. No
kernel source changed and no ordinary matrix or comparison credit transfers.

The four Q35/KVM/SMP8/2 GiB diagnostic boots are rejected, qualified, rejected,
qualified under unchanged native predicates. They retain 16,384 attempts,
16,251 eligible and 133 invalid, with zero clock-error rows and two rejected
observer rows. Both host traces are complete: 26,136,548 events, zero loss.
Contemporaneous before/after MSR_SMI_COUNT readings on all twelve host CPUs show
no counted SMI within each new VM lifetime under the recorded epoch assumptions.

The second trace binds a rejected post probe to a host timer-triggered KVM exit:
CPU/APIC 1, role 1, index 306/probe 3, TID 699776 on host CPU 10. Its original
33,988-cycle envelope exceeds the unchanged 5,024-cycle allowance. Checkpoints
partition it as 728 entry residual, 218 register save, 208 tail publication and
32,834 return residual cycles. The conservative exit-to-entry interval covers
27,634 cycles entirely in the return residual. Exact installed Linux source
identifies vector 0xec as its local timer; the frozen guest ELF places the saved
RIP after INT 0xff, before the final outer timestamp. There is no task switch
within the admitted local residency. The 6,354-cycle complement remains unknown;
no subtraction, retrospective invalidation or timing acceptance follows.

The untraced rejected control has a different peak dominated by tail publication.
It has no joint host attribution. The old ordinary candidate's 9,006-cycle post
refusal remains unresolved. A separate initial maximum in the new trace contains
another timer interval and is retained without changing the post criterion.

`irq_observer_return.py` binds the additive checkpoints to the full native
ledger and recomputes their overlap from the original host events. Synthetic
and real-witness negatives reject altered identity, clocks, endpoints, events
and attempts to promote a diagnosis to timing acceptance. See
`host-observer-correlation.md` and the newest resume section for identities,
boundaries, build/profile distinctions and retained evidence.

This closes the causal question for one new rejected sample. Product status
remains `BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES`; approved
progress is **1/13**. The original 39 ordinary boots, seventeen families,
production, synchronous retirement and quarantine remain preserved. No host
tuning, later roadmap implementation, physical capture or push occurred.

## 2026-10-15 — Host timer interference proved in an initial calibration maximum

The latest continuation replays both complete binary captures from the closed
four-boot diagnostic. No new VM, candidate, guest instruction, allowance or
qualified comparison group was created. Runtime remains
`ee56ce1be0413dacae5b76ddb71d92763c073c08`; C/build inputs remain
`fe18a8f08203755c0bb4e7c522c370f6c6bccfdc56b1136e06d0eb4830d11a51`.
The preceding scripts/docs commit is `7ab45fb1bebb3c77b7c6ee134c7ca6c357398949`.

The supplemental selector covers all 32 CPU/calibration envelope maxima,
including ties if present, and every original post exceedance. Both original
binary-analysis results remain exactly equal when the supplemental field is
removed. One initial maximum has a demonstrated KVM outside-guest interval:
CPU/APIC 5, probe 1/index 372, TID 688176, host CPU 10. Its 22,788-cycle envelope
contains an 18,914-cycle exit-to-entry interval in the leading segment, about
83% of the envelope; 3,874 cycles remain unassigned. The exit reason is
EXTERNAL_INTERRUPT, information 0x800000ec. Exact Ubuntu Linux 7.0.0-28 source
identifies vector 0xec as LOCAL_TIMER_VECTOR. Guest RIP 0xffffffff820b3dfc is the
LFENCE immediately after the outer RDTSC in the frozen ELF. No scheduler switch
occurs in the admitted local interval. This is evidence of a host timer-triggered
VM exit, not a measurement of pure timer-handler cost.

This accepted initial sample establishes that host interference affects one
calibration maximum and its 45,576-cycle allowance. It does not explain the
rejected final sample on CPU 0: that distinct 9,006-cycle envelope still has no
proven conservative host intersection. Its original allowance remains 3,188.
No samples, costs or thresholds were removed, adjusted or promoted. The four
historical diagnostic boots remain rejected/qualified/rejected/qualified.

The proposed packed-scratch contention cause has no nearby CPU 1 publication
in the recorded raw counters. This weakens the hypothesis, without establishing
cross-CPU alignment or excluding all cache stalls. Earlier local-order and
entry-return diagnostic attempts were inspected and remain closed. No concrete
runtime defect or justified kernel patch was identified.

A small read-only MSR_SMI_COUNT helper now validates complete host-CPU/lifetime
brackets. Current host-only reads are unchanged; a real negative rejects their
use for the historical VM, which they do not bracket. They do not establish
whether SMI occurred during the rejected probe. Exact Linux hwlat source was
also inspected: private-instance support does not avoid its shared threshold,
worker-affinity and host interrupt-masking effects. It was not activated.

The work directory is `backups/observer-residual-work-20261015T180825Z/`.
It preserves the initial offline invocation with the earlier contract (rejected
as UNPROVEN_TSC_SCALE_CHANGE), the corrected existing frequency-proof input,
raw replay results, causal negatives, source receipts and limits. Existing
candidates, production payloads, quarantine, 39 ordinary boots, 17 families,
all closed timing attempts and earlier packages remain intact.

The supplemental finding is CAUSAL_INTERFERENCE_OBSERVED_IN_PRE_CALIBRATION;
the rejected-post diagnostic remains UNRESOLVED_WITH_COMPLETE_TRACE. Product
status remains BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES, approved
progress **1/13**, physical PENDING_PHYSICAL_CAPTURE. No host tuning, subsequent
roadmap implementation or push occurred. This is not phase closure.

## 2026-10-15 — Binary trace coverage recovered; timing remains unresolved

This update supersedes the action lists below, which remain history. The runtime
is still `ee56ce1be0413dacae5b76ddb71d92763c073c08`, tree
`7b5101ba4de21fc5bf3fa514d70957c98940e7b1`; C/build inputs remain
`fe18a8f08203755c0bb4e7c522c370f6c6bccfdc56b1136e06d0eb4830d11a51`.
The preceding scripts/docs commit is `86b3a90564a47134c74d67a6d44ea3241424fd3c`.
No guest, production payload, scheduler, clock provider or allowance changed.

The renewed finite transport hypothesis was frozen before four diagnostic boots.
The installed libtracefs buffered per-CPU reader replaces live text formatting;
compression happens after the guest stops. A host-only 8,000,000-event test
retained every event without overrun. The native trace-cmd CLI reproduced all
ordered event identities/timestamps; it shares libtraceevent's kbuffer engine
with the decoder and is not an independent parser implementation. No global
tracer or host scheduling setting was changed.

All four Q35/KVM/SMP8/2 GiB slots were consumed exactly once:

| Role | Unchanged native predicate | Joint diagnostic |
| --- | --- | --- |
| control-before | POST_OBSERVER_REJECTION | No host trace |
| trace-first | QUALIFIED | NOT_REPRODUCED_IN_FINITE_DIAGNOSTIC |
| trace-second | POST_OBSERVER_REJECTION | UNRESOLVED_WITH_COMPLETE_TRACE |
| control-after | QUALIFIED | No host trace |

Both binary captures contain the continuous configuration/scheduler stream and
both calibration windows, with zero lost or undrained events. The four boots
retain 16,384 attempts, 16,297 eligible and 87 invalid, 64 CPU/calibration rows,
zero clock-error rows and four observer-error rows. Two qualified diagnostic
boots in distinct roles do not complete the previous comparison groups. The
controls do not establish a constant tracing overhead or a perturbation estimate.

The second trace contains one eligible post probe above its own allowance:
CPU/APIC 0, probe 3, index 125; pre maximum 1,594 cycles, allowance 3,188,
leading 488, interior 5,876, trailing 8,518, envelope 9,006. QMP/ancestry and
complete local scheduler events bind TID 688171 to host CPU 1 over this probe.
Captured initial VMCS offsets and the exact native TSC frequency establish the
local unit-scale arithmetic bridge; cross-CPU alignment is not assumed.
No conservative KVM-exit-to-entry interval intersects its leading/trailing.
A 1,062-cycle CPUID exit/entry interval lies wholly inside the separate interior.
The entire 9,006-cycle envelope remains unattributed. Tracepoint boundaries are
not architectural VM transitions; untraced hardware activity is not excluded.

The frozen ELF locates the trailing path in tail publication, register restore,
IRET and the outer ordered timestamp. Cache-line contention in packed per-CPU
probe scratch is a bounded next hypothesis, not an established runtime defect.
Neither host scheduling nor a defective clock has been established as the cause.
No further live population or kernel patch is justified by this record alone.

The work directory is `backups/observer-binary-capture-work-20261015T164134Z/`.
It retains initial reader-cap and metadata-restore failures, the first raw decoder
failures, the immutable-progress writer error, all four boots, repaired decoder
inputs and unchanged raw bytes. Correcting the raw fork field and proving native
nonzero TSC-frequency requests required no replacement VM. The native-frequency
scalar was first read after the first trace; same-boot exact-source constraints
and later before/after reads support the stated epoch, not a fabricated early
receipt. Every task-owned VM and trace instance was closed; global tracing is
unchanged. Final ZIP receipts identify the later scripts/docs commit separately.

Product status remains `BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES`;
approved progress remains **1/13**. The 39 ordinary functional boots, seventeen
native families, synchronous retirement, physical cache history, production and
quarantine evidence remain preserved and were not recollected. Physical capture
remains `PENDING_PHYSICAL_CAPTURE` with the maintainer. No subsequent roadmap
implementation or push occurred. See `docs/memory/host-observer-correlation.md`
for the current bridge, coverage and source-level limitations.

## 2026-10-15 — Bounded host trace capture exhausted

The frozen runtime remains `ee56ce1be0413dacae5b76ddb71d92763c073c08`
(tree `7b5101ba4de21fc5bf3fa514d70957c98940e7b1`). The documentation checkpoint
`8cb17ec9f866740b624c46350b102cbeefc4406a` is preserved. Its zero-boot alignment
block below predates this explicitly continued investigation.

Three of four diagnostic slots were consumed, with no replacement: one untraced
control and two host captures. All three native runs ended at
`POST_OBSERVER_REJECTION`. They retain 12,288 probes: 12,243 eligible and 45
invalid. The unchanged oracle reports zero clock-error rows and four rejected
CPU/post-calibration rows. None is a qualified timing boot.

The first trace exhausted the 256 MiB raw-stream budget before calibration and
has 539,315 overwritten events. The second retained TSC configuration and
scheduler events continuously, filtered ioctl events to VM/vCPU creation and
TSC configuration, and gated a second private instance around calibration.
Its continuous stream has no loss, but the first calibration stream overwrote
4,314,120 events and reached the same byte bound before post-calibration. The
fourth, untraced control was not launched after the joint capture became unable
to answer the declared post-envelope question. No fifth boot was launched.

The diagnostic result is `BLOCKED_TRACE_COVERAGE`; the product remains
`BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES`, with approved progress
**1/13**. No cause of the rejected guest endpoints has been established. A
successful synthetic decoder or an average host load is not causal evidence.
The collector has failed the required live coverage gate and is not qualified
for another campaign by this record.

The work directory is
`backups/observer-host-bridge-work-20261015T145708Z/`. It preserves native
transactions, every raw stream, losses, original and repaired harness inputs,
exact installed-version Linux/QEMU source references, read-only TSC brackets,
and the finite stop decision. Slot three also preserves a missing auxiliary
pre-capture: its helper returned status 2 for an omitted CPU-count argument;
the shell continued to the collector. This gap was not silently filled or used
for cross-CPU authority. All task-owned VMs and trace instances were removed;
global tracing was unchanged. No host tuning or guest runtime change occurred.

The 39 ordinary functional boots, 17 native families and production evidence
remain tied to the previously reviewed runtime and have not been recollected.
Synchronous release, physical cache history and quarantine are unchanged.
Physical capture remains `PENDING_PHYSICAL_CAPTURE` for the maintainer. No
subsequent roadmap work or push is authorized or performed.

# Device mapping cache maintenance

## Host correlation admission limit

Recorded 2026-10-15T14:36:00Z. The follow-up review accepts the previous
functional closure while retaining the timing block. The executable and C/build
inputs remain those of `ee56ce1be0413dacae5b76ddb71d92763c073c08`; this update
does not replace its boots or production candidate.

The authorized host diagnostic stopped before VM admission with
`BLOCKED_CROSS_DOMAIN_ALIGNMENT`. Exact-version source inspection and current
trace formats do not by themselves supply an initial TSC scale/offset history
or a bounded guest/host alignment error through migration. All four proposed
slots remain `NOT_EXECUTED`. No trace configuration or host tuning changed.

The new synthetic correlation contract passed ten positives and thirty-one
negatives; it cannot consume live traces or grant timing acceptance. The
original twelve serial streams and observer decoder replay preserve all
49,152 attempts and their original qualification. No external cause has been
captured. See [host observer correlation](host-observer-correlation.md) for
the source evidence, replay limits and finite plan. Product status remains
`BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES`, progress **1/13**,
and physical capture remains reserved to the maintainer.

## Current validation closure and timing limit

Recorded 2026-10-15T01:15:10.422183+00:00.

The current executable remains the reviewed commit
`ee56ce1be0413dacae5b76ddb71d92763c073c08`, tree
`7b5101ba4de21fc5bf3fa514d70957c98940e7b1`, on `feat/smp-concurrency`.
Its parent is `07227e6d0b39778b9a0cbcf3d9e1e20c5db1965b` and its C/build-input
digest remains `fe18a8f08203755c0bb4e7c522c370f6c6bccfdc56b1136e06d0eb4830d11a51`.
This continuation changes validation harnesses and documentation only. The later
local closure commit and archive identity are recorded in the delivery receipts;
they are not substituted for the executable identity.

The complete current memory matrix passed 39 distinct ordinary boots: three
consecutive valid boots in each of thirteen conditions, with all 1,014 structured
commands. Thirty-eight ordinary boots were newly collected and one compatible
original ordinary boot was adopted with its unchanged identity, result and command
order. The ten earlier specialized records remain ten records, including six
final mechanism boots; their shared ordinary boot is counted only once.

All seventeen native families have current dependency closure and passed their
native predicates. Additional roles preserve the six WB framebuffer controls,
independent readback, seven expected memory-fault scenarios, two 44-command
TASKMAN lifetime controls, eight candidate ELF layout roles plus two same-object
relink profiles, and production/readback. IRQ and clockevent reuse validated
current-candidate evidence. Their original collection results remain intact;
the IRQ collector's missing-production-report-input FAIL is distinguished from
its later `PASS_NATIVE_REPLAY`, which required zero new boots. The clockevent
soak remains 886,915 ms and its cadence threshold remains 700.

Harness repairs preserve that failure provenance, constrain relocated report
inputs, compare canonical build-role assignments, replay frozen plans without a
live KVM device, and authenticate the adopted ordinary boot's clock and directory
inventory. A foundation diagnostic negative originally failed before guest boot
because its UNIX socket path was too long. Its successful main suite, full soak
and production controls were reused unchanged; only the missing negative boot
was collected with a shorter private scratch path. All complete native predicates
and causal transport-recovery negatives passed. Storage admission failures also
remain preserved. Lossless historical retention and sparse allocation of zero
image extents recovered space without changing candidate byte hashes.
The original aggregate failures remain retained. The resumption suite
passes 182 cases, including causal rejection controls. Fresh hosted actual-C
replay passes 15 executions, 17 causal mutations and seven emitted-code negatives.
The current raw-evidence fixture replay rejected all 15 semantic mutations.

The canonical final `make production-image JOBS=4` passed. The independently
extracted kernel and all five FAT payloads match the frozen tested production
candidate. The newly formatted container has its own image hash and is not
credited with an extra boot. Production laboratory-command absence, synchronous
retirement, late-handler lifetime and failure quarantine remain covered.

The finite timing experiment collected 12 of
12 predeclared boots, with zero automatic retries. Qualified
populations are: current-acquisition: 0/3; current-primitives: 1/3; reference-after: 1/3; reference-before: 2/3. The final disposition is
`BLOCKED_TIMING_AUTHORITY` / `INCOMPLETE_QUALIFIED_SERIES`. Every rejection remains
available; no successful subset completes the missing series. Acquisition,
complete cycle, actual request durations, observer costs and continuous IF=0
maxima are reported separately, with their real boundaries and qualification.
No latency speedup percentage or complete-window acceptance is claimed.

At the owner's request, Linux 6.12.111 trace clocks, IRQ-off tracing and OSNOISE
were inspected. The new independent `scripts/irq-latency-observer-trace.py`
decodes the existing per-CPU probe endpoints and interference witnesses into
complete JSON and CSV traces. It retains all 49,152 attempts: 48,935 eligible
and 217 invalid, with exact reasons. All 192 CPU/calibration rows still have
zero clock errors; fourteen post-observer rows exceed the unchanged allowance.
Their maximal excess has a larger leading component in six cases and a larger
trailing component in eight. That localization does not identify unrecorded
host, VM, NMI, SMI or cache causes. Seven positive controls and fourteen causal
negatives protect the decoder and its unchanged native oracle. Raw-input replay
covers every output. No guest is recollected, clocksource replaced, Linux runtime
code copied or observer threshold weakened. The diagnosis and source references
are under `planning/observer-investigation/` in the work directory.

An aggregate offline replay later stopped at a native retention fixture because
UID1000 `lsof` could not inspect a tracefs mount. Its original failure is retained.
The retention adapter now excludes only conventional unrelated tracefs mounts,
with the existing device/path overlap checks and strict rejection of all other
inspection diagnostics. The full retention suite passes 100 cases, including
nine added mount-identity controls and the original real-open-reader negative.
This is a host validation repair, not a guest timing or runtime correction.

The first timing slot also exposed a continuation-wrapper classification defect:
the native handler correctly rejected post-observer calibration, but the wrapper
stopped before recognizing that documented rejection. The original FAIL, raw
boot and initial partial result remain unchanged. Two positive controls and ten
causal negatives constrain the repair; independent replay keeps that same boot
REJECTED. Only the eleven previously unexecuted slots were then consumed within
the original twelve-slot plan and original admission deadline. No refused slot
was retried or replaced, and the native qualification oracle was unchanged.
Final aggregation also exposed a Python tuple versus JSON array comparison.
Canonical serialization preserves every bound, status and sample; three causal
comparison negatives reject changed values or missing population. This repair
replays the completed twelve boots and creates zero additional guests.

The clean create/release request counts remain 0/1, versus 2/3 in the predecessor
and 3/4 in Kernel-Version. The 66.7% and 75% reductions concern cycle request
counts only. Debian 6.12.111's retained 0/1 counts remain a mechanism reference,
not a latency target or a new Debian boot. The source still contains PTE scans
under mapping locks; static inspection is not per-loop elapsed attribution.

The structured obligation inventory, exact received instructions, all finite
timing outcomes, retained failures and standalone replay recipes are under
`backups/device-mapping-cache-closure-20261014T203419Z/`. The archive's external verification receipt records the actual
fresh-extraction isolation and replay result after packaging. A transport PASS
does not change this blocked product disposition. The original reviewer archive,
comparative candidates and historical evidence remain preserved; historical raw
inputs not consumed by this closure are explicitly classified `LOCAL_ONLY`.

Approved roadmap progress remains **1/13**, maintainer review **PENDING**, and
physical validation **PENDING_PHYSICAL_CAPTURE**. No later implementation,
physical capture, media write, host tuning, branch switch or push is authorized
or performed by this continuation. Do not repeat the completed timing slots or
weaken observer qualification; any new experiment needs a distinct discriminating
hypothesis and finite plan.

The following implementation and earlier validation narrative is retained as history.


## Authorized fresh-mapping successor (2026-10-14)

The owner explicitly requested a Debian-source-guided implementation approaching
the measured operation counts. This extends the preceding cache-only scope.
The predecessor is local commit `07227e6d0b39778b9a0cbcf3d9e1e20c5db1965b`;
its source, canonical images, original deliveries and comparison evidence remain
available. No earlier receipt supplies execution credit to this successor.

The exact Debian package studied is `linux-source-6.12_6.12.111-1`, already
verified against signed Debian package metadata. The retained source is under
`backups/linux-device-mapping-comparison-20261014T155256Z/debian-source/`.
`arch/x86/mm/ioremap.c`, `arch/x86/mm/pat/memtype.c`, `mm/vmalloc.c` and
`arch/x86/mm/tlb.c` show the separation between installing fresh virtual
mappings and invalidating retired translations. The Debian measurement includes
its explicit lazy-alias drain. HobbyOS retains immediate synchronous retirement;
no Linux implementation was copied.

After the existing all-CPU bootstrap seal, the verified root has no low identity
mapping. Owned-window parent tables remain allocated and unchanged. The bitmap
admits only never-used VAs or VAs released after successful invalidation on every
CPU. Failed removals retain the owner and bitmap reservation. The new strict
installer checks every leaf for zero before writing any leaf, rejecting even an
otherwise identical present mapping. The older idempotent mapping-core API is
unchanged for its other callers.

These conditions make sealed acquisition exclusively absent-to-present. The
[Intel SDM, Volume 3A, section 5.10.4.3](https://cdrdv2-public.intel.com/868136/252046-081-sdm-change-document.pdf)
permits omitting invalidation in that case, including the requirement that any
previous present-to-absent transition was invalidated. The new path rechecks the
empty low half and publishes no pointer before installation and necessary cache
maintenance complete. Unsealed acquisition retains the conservative protocol.
Physical WB history still requires range or global maintenance when appropriate.
Release still drains WC stores and waits for real all-CPU completion before reuse.
Zero observation generations denote absent requests; no ACK is fabricated.

Measured clean ECAM/BAR synchronization requests:

| Operation | Kernel-Version | Previous 07227e6 | Current | Debian 6.12.111 |
| --- | ---: | ---: | ---: | ---: |
| Create | 3 | 2 | 0 | 0 |
| Create and release, including deferred drain | 4 | 3 | 1 | 1 |
| Global cache requests during creation | 1 | 0 | 0 | 0 |

The complete cycle uses 66.7% fewer requests than the predecessor and 75% fewer
than Kernel-Version. These are operation-count reductions, not speedup percentages.
Dirty sealed mappings retain their needed cache request and synchronous release;
the common hosted ten-case comparison observes one request on creation and two
per cycle for those cases. The unsealed case remains three and four.

The final mechanism series comprises three Q35/KVM/SMP8 boots and separate
Q35/TCG/SMP4 normal, CLFLUSH-only and no-line-instruction controls. All 36 measured
creations use zero acquisition requests and one release request. The independent
reuse fixture completes 384 cycles, 2,304 CPU observations and 84,456 page loads.
Every target first loads one physical buffer and then the other at the same VA;
1, 2, 63, 64 and 65 pages exercise both local invalidation strategies. Sampling
performs no invalidation or CR3 reload. Roots, APIC IDs, content, lifecycle,
request chronology and release ACKs are checked. A development boot is retained
separately. Three raw-evidence mutations per final boot reject missing CPUs,
stale contents and missing retirement acknowledgement.

The actual owner/PTE/cache/service tests pass 15 executions across normal,
ASan and UBSan, 17 causal C mutations and seven emitted-code negative controls.
The largest new fixture frame is 736 bytes, below the unchanged 2048-byte limit.
Canonical kernel, image and stack checks passed for the tested roles, including
`make production-image`. The permanent interrupt and clockevent native predicates
passed; their service audits cover 17 and 30 launches respectively, including
expected negative controls. The clockevent soak ran for 886,915 ms and its three
nonoversubscribed KVM/SMP4 cadence controls passed the unchanged threshold 700.
The separate 26-command memory workload and real late-handler quarantine probe
passed. Production passed its 28-command rejection/readback workload and excludes
the new reuse fixture's symbols and diagnostic surface.

The interrupt collection originally exited 1 only because its final report
required a canonical production candidate that had not yet been materialized.
After building that candidate from identical inputs and checking the exact ELF
against the native final build, the original report and native predicate passed
without any new guest boot. The initial failure, original report bytes and repair
receipts remain recorded separately; it is not an ordinary successful collection
receipt. See `native-replay/interrupts/result.json`.

Evidence and replay scope are recorded in
`backups/device-mapping-fresh-20261014T171000Z/REPORT.txt`. Native gate execution
and the local implementation commit do not grant maintainer acceptance. Earlier
seventeen-family campaign receipts belong to their original candidate; this
successor does not borrow their execution credit.

Timing remains `INCOMPLETE_QUALIFIED_SERIES`. The ordinary timing observer,
thresholds, LAPIC period, CPU topology and shared acquisition benchmark are
unchanged. Debian uses 2-MiB ECAM leaves while HobbyOS uses 4-KiB leaves; the BAR
resource sizes and warning overhead also differ. Count equality does not establish
latency parity. Physical validation remains `PENDING_PHYSICAL_CAPTURE`, approved
roadmap progress remains 1/13, and maintainer acceptance remains separate.


## Predecessor implementation and evidence (retained)

The following sections describe the predecessor and its historical campaigns.
The fresh-mapping protocol and counts above supersede its acquisition protocol.

This implementation continues the reviewed kernel `6402147fef2d6c6bfc88546138825b6dc1cfb250`
through its documentation parent `a0f9a03e99b79e9d18a4f729bb2512bad150f6a0`.
The previously approved roadmap progress remains **1/13**. Current implementation
results require separate maintainer review. Physical comparison remains
**PENDING_PHYSICAL_CAPTURE**. The historical maintenance and concurrency receipts
retain their original statuses and do not supply execution credit to this kernel.

## Authorized xHCI dependency correction

After the blocked virtual delivery, the maintainer explicitly authorized fixing
the xHCI dependency and necessary supporting features. The previous delivery
`hobbyos-device-mapping-cache-20261013T232130Z-worktree-c4d3adba5b2a.zip` remains
unchanged. Its results below are historical observations of that source tree;
they do not validate the driver changes described here. A new campaign is required.

The inherited driver executed CLFLUSH at nineteen source sites without testing
the CPU capability and assumed 64-byte lines. Its required no-line-instruction
guest faulted before the cache fixture could run. The correction uses the existing
owned WB RAM DMA allocations on the x86 coherent PCI platform. It makes no MMIO
alias WB, changes no PAT/MTRR entry, and adds no global writeback to a polling path.
Coherent DMA still requires publication and consumption ordering.

After BIOS ownership handoff and controller reset, before publishing DMA rings,
`pci_dma_require_snoop` validates the entire conventional capability chain. An
aligned, bounded walk rejects cycles, duplicate PCIe entries and truncated PCIe
control registers before any write. For PCIe it clears Device Control bit 11
(Enable No Snoop), reads back the exact expected control value and preserves all
other bits. A conventional PCI endpoint without PCIe capability cannot request
the PCIe No Snoop attribute. Malformed configuration or refused readback prevents
controller start. The boot record reports the actual capability offset and both
control values. This is an explicit x86 coherent-PCI platform contract, not a
claim that arbitrary buses or noncoherent platforms need no cache maintenance.

Every producer cycle publication follows an MFENCE and a compiler memory clobber.
Existing doorbell fences remain. Zeroed event-ring storage and its segment table
are ordered before programming the controller's base registers. The actual event
consumer reads the ownership cycle, then executes LFENCE with a compiler clobber,
then copies the event payload while retaining ownership until ERDP advancement.
Context and data-buffer preparation retain their completion fences. No xHCI code
uses CLFLUSH, CLFLUSHOPT or WBINVD, regardless of CPUID geometry. The range-cache
service independently retains its capability checks and justified global fallback.

Hosted tests compile the actual PCI algorithm and xHCI producers/consumer. They
exercise every 16-bit control value, malformed chains, refused writes, unchanged
failure outputs, 510 EP0 publications, ring wraps and event ownership ordering.
Causal mutations publish a cycle before its barrier, omit event ordering, retain
No Snoop or ignore readback. Separate emitted-code mutations remove the actual
MFENCE/LFENCE; candidate disassembly checks the complete xHCI instruction inventory.
Existing DMA lifetime, concurrent EP0, timeout and topology tests remain required.
Hosted success does not establish physical cache coherence.

Primary references consulted for this dependency:

- Intel **xHCI Requirements Specification, revision 1.2, May 2019**,
  §§4.9.2–4.9.4 (ring ownership), §4.18.1–4.18.2, printed pp. 296–297
  (No Snoop permission and traffic attributes), and §5.2.8/Table 7-12
  (PCIe Device Control). The downloaded [Intel specification](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/extensible-host-controler-interface-usb-xhci.pdf)
  has SHA-256 `9257ca24f34bff08e6020623f707c788ca0f0df657aa713309ff489a68b1731e`.
- Linux upstream revision **88afbb21d4b36fee6acaa167641f9f0fc122f01b**:
  [xhci-ring.c](https://raw.githubusercontent.com/torvalds/linux/88afbb21d4b36fee6acaa167641f9f0fc122f01b/drivers/usb/host/xhci-ring.c),
  [xhci-mem.c](https://raw.githubusercontent.com/torvalds/linux/88afbb21d4b36fee6acaa167641f9f0fc122f01b/drivers/usb/host/xhci-mem.c),
  [x86 barrier definitions](https://raw.githubusercontent.com/torvalds/linux/88afbb21d4b36fee6acaa167641f9f0fc122f01b/arch/x86/include/asm/barrier.h),
  and [USB DMA documentation](https://raw.githubusercontent.com/torvalds/linux/88afbb21d4b36fee6acaa167641f9f0fc122f01b/Documentation/driver-api/usb/dma.rst).
  These establish the conceptual separation of coherent allocation and ordering
  around ownership publication/consumption. No Linux implementation was copied.
- The [Linux DMA guide](https://docs.kernel.org/core-api/dma-api-howto.html),
  accessed 2026-10-14 UTC, distinguishes CPU/device addresses, coherent storage
  and the barriers still needed for descriptors. It is a separate live document,
  not described as belonging to the fixed source revision above.

The resumed storage operation also exposed literal mode 0664 in closed evidence.
The retention decoder now preserves that mode as well as its existing 0644/0755
modes. Real reconstruction and forbidden-mode fixtures cover the change; hashes,
open-user checks, journal semantics and capacity reserves remain unchanged.

## Physical history and ownership

The existing mapping admission owner serializes all mutations. `g_views` remains
the authority for live, preparing, retired and quarantined aliases. Its layout
and independent compiled readback layout remain unchanged. An incompatible
overlap, or an overlap with an owner that is not live, still fails before changing
translations. Compatible aliases can coexist; releasing one does not revoke the
others or erase history.

`cache_alias_history_t` retains at most 512 sorted, disjoint, coalesced physical
page intervals. Every eligible WB alias is marked before installing or publishing
its pointer. This includes read-only firmware and the WB framebuffer reference:
reads can populate caches without a dirty PTE. Release, slot reuse and VA reuse
do not delete intervals. Physical interval arithmetic is checked against the
physical-address limit; all operations cover rounded first and last pages.

Insertion exhaustion fails before translation mutation or publication. Cleaning
a subinterval can split one record. When a split would exceed capacity, the
original interval remains conservatively dirty. A completed non-WB transition
records its cleaned interval and completion generation separately from the dirty
set revision, including when subtraction retains a conservative overestimate.
WB targets remain dirty; their maintenance is not recorded as a reduction of
history. Before the finite service opens, completion uses the nonzero bootstrap
epoch and the history
revision; it does not claim a runtime request generation. A completed
global operation only subtracts the interval being transitioned, and never
subtracts a new WB target, which remains accessible and can refill immediately.

Ordinary RAM with its permanent WB direct-map alias is excluded from public MMIO
provenance. Ordinary RAM fixture aliases therefore need no device history.
Firmware windows are recorded in full, even if they span both RAM and reserved
descriptors: rejection of the whole window as MMIO cannot exclude an eligible
reserved subinterval. This deliberate overestimate also covers read-only aliases.
The public device API still rejects arbitrary RAM. Framebuffer handling retains
its existing constrained origin. No dynamic allocation, new global lock,
arbitrary physical-origin API or runtime PAT/MTRR update is introduced.

## Bootstrap guarantee

Before the seal, device acquisitions retain global bootstrap maintenance.
Closing bootstrap admission alone does not seal history. The seal additionally
requires the retired identity, the ready restricted direct-map plan, an empty
lower page-table half, an actual BSP `MFENCE; WBINVD`, and readiness and published
cache capabilities from every discovered CPU. The BSP marker follows the existing
flush before SIPIs. The uniprocessor early return now performs the same explicit
flush before marking it; it previously bypassed the multiprocessor site.

AP private tables still map only their trampoline in the lower half. Trampoline
flushes and control-policy application remain unchanged. Each AP publishes its
independent cache descriptor after control confirmation; the BSP seals only after
all CPUs are ready. Accessible WB aliases are preserved across the seal. Neither
the seal nor a global fallback clears those aliases' ability to refill.

## Transition and late-handler lifetime

The order remains: reserve PREPARING owner and VA; remove the old identity alias;
complete its invalidation; install the new managed translation; complete its
invalidation; perform the selected maintenance; publish LIVE and the output.
The range operand is the newly installed, present, unpublished managed VA. It is
never the physical address cast to a pointer or the retired identity. The paging
query verifies contiguous physical coverage before service admission. Paging
locks are released before the synchronous request, and handlers acquire none.

The finite request service adds operation 5 for a cache range. Operands live in
the existing generation-owned storage, with the expected root and discovered
CPU/APIC mask. Admission and waits require the existing IF=1 context. Each target
checks the root and its local capability, executes the operation, completes the
fences and timing endpoint, then publishes its release-store ACK. The deadline
remains one second. Global operation 3 remains available for bootstrap,
diagnostics and justified fallbacks.

A send error, local failure or timeout after translation mutation quarantines
the owner and its VA. No output pointer is published. PTEs, bitmap allocation,
history and any fixture backing remain retained even if a previously claimed
handler continues after failure. A late ACK alone cannot return the owner or
service storage to reuse. Removing this VA during rollback would fault inside
the late handler and is explicitly tested as an invalid mutation.

## Capabilities, fences and bounds

Each executor decodes CPUID.1 EDX bit 19 (CLFLUSH), CPUID.7.0 EBX bit 23
(CLFLUSHOPT), and CPUID.1 EBX bits 15:8 multiplied by eight. The normal leaf/subleaf
availability helper is used. Line sizes must be nonzero powers of two between
8 and 1024 bytes. The common selection uses equal geometry and the least capable
method of all discovered executors; missing or invalid capability selects global
fallback when dirty history exists. Clean ranges require no line capability.
Compiler-wide instruction enabling is unnecessary: the guarded inline assembly
is reached only after descriptor validation.

Each range executor performs `MFENCE`, all selected CLFLUSHOPT or CLFLUSH operands,
then `SFENCE; MFENCE`, with compiler memory barriers. Operands are page-aligned
and each line stays within present coverage, including the final canonical page
without forming a wrapping one-past-end pointer. SFENCE completes the optimized
flush sequence before publication. MFENCE explicitly orders earlier writes and
WC traffic and later loads. All invalidation executors now also execute MFENCE,
retaining WC drain ordering even when there is no WB history and no cache request.
None of these fences revokes users; quiescence and both shootdowns remain required.

The bound is **256 unique dirty lines per executor**, including completion
ordering in the measured primitive. At 64-byte geometry this is 16 KiB. Only
intersections with dirty physical history contribute; a clean 256-MiB ECAM does
not trigger size fallback. A dirty range above the bound selects global size
fallback; unusable line capability selects the distinct capability fallback.
The bound limits interrupt-handler work and is not a universal cost crossover.
The planned measurement sizes at 64 bytes are 12, 16 and 20 KiB, three samples
each, plus three clean 4-KiB decisions. A range request is executed by every
target CPU: total instructions are unique lines multiplied by executors, not
unique lines alone. Requested bytes, page extent, dirty bytes, line counts and
actual executed instructions are reported separately.

PAT selection, PTEs and per-CPU controls retain the existing independent gates.
`effective_type=NOT_COMPUTED` explicitly does not claim a complete MTRR/PAT
effective-type calculation. MTRRs and PAT policy remain read-only.

## Architectural references consulted

The editions below are distinct; they are not a uniform latest-edition reading.

- Intel SDM volume 2A, **253666-060US, September 2016**, CLFLUSH pp. 3-139 onward,
  CLFLUSHOPT pp. 3-141 onward and CPUID: a linear address is translated for cache
  line invalidation, and instruction capability and line geometry are explicit.
  [Intel volume 2A](https://www.intel.com/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-2a-manual.pdf).
- Intel SDM volume 3A, **253668-082US, December 2023**, sections **12.12.3–12.12.4**,
  printed pp. 12-35–12-36: alias memory-type discipline and type-change procedure,
  including removal/invalidation of old translations, new translation and cache
  maintenance. [Intel volume 3A](https://cdrdv2-public.intel.com/812386/253668-sdm-vol-3a.pdf).
- Intel SDM volume 2B, **253667-060US, September 2016**, MFENCE printed p. 4-22 and
  SFENCE printed p. 4-599: explicit memory ordering, separate from instruction
  serialization and from speculative cache fills. The requested content endpoint
  was unavailable; this edition was obtained from the official manual URL.
  [Intel volume 2B](https://www.intel.com/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-2b-manual.pdf).
- Linux upstream `arch/x86/mm/pat/set_memory.c`, fixed revision
  **88afbb21d4b36fee6acaa167641f9f0fc122f01b**, and the official PAT documentation:
  present-VA flushing, barriers, shootdowns, global fallbacks and physical alias
  discipline provide conceptual comparisons. No Linux code was copied and no
  universal Linux crossover threshold is inferred.
  [Fixed source](https://kernel.googlesource.com/pub/scm/linux/kernel/git/torvalds/linux/+/88afbb21d4b36fee6acaa167641f9f0fc122f01b/arch/x86/mm/pat/set_memory.c),
  [PAT documentation](https://docs.kernel.org/arch/x86/pat.html).

## Fixtures and measurement authority

The selected fixture is layered. Hosted tests compile the actual history,
owned-mapping, capability, interval and finite-request C producers, replacing
privileged operations with causal seams. They cover live WB conflict, compatible
aliases, residual history, release and reuse, partial cleanup, exhaustion,
bootstrap ordering, global preservation, geometry, threshold edges and errors.
Compiled mutations omit required maintenance, erase history, omit the first
line/fence, round incorrectly, use the retired VA, publish ACK early, clear live
WB history at the seal, or remove the VA before a late handler.

A separate hosted subject compiles the actual `cpu_request.c` wrapper and state
producer with the existing concurrent native platform fixture. Its range-operation
cases cover successful completion, send failure, local failure, missing response,
a claimed handler continuing after timeout, and invalid context/operand rejection.
The real range loop reaches substituted instruction/fence seams before ACK; the
failure audit remains immutable and retry remains quarantined after late
completion. Normal, UBSan and ASan builds each execute all six cases. Forked cases
use normal exit so sanitizer finalizers run. These are hosted schedules, not
claims that privileged instructions executed on the host.

An independent ELF check decodes the actual `cpu_cache_execute` function in each
current canonical candidate. A bounded control-flow walk requires the leading
MFENCE before either line instruction and ordered SFENCE/MFENCE on every path
from a line to return. Native compiled mutations remove either line instruction,
remove an entry/completion fence, or reverse completion ordering. These checks
inspect emitted privileged instructions; they do not execute them on the host.
Guest capability-selected requests provide the separate execution evidence.

The guest executes actual range instructions on legitimately owned WB DMA RAM.
It does not turn permanently direct-mapped RAM into fake MMIO. A separate guest
forces a claimed remote handler past the service deadline, quarantines its managed
WB fixture view and backing before releasing the handler, and checks PTE presence
and permanent non-reuse after the late ACK. Hosted tests separately prove that
the actual PREPARING device-owner failure path retains its VA. These tests do not
jointly claim an end-to-end physical WB-to-UC device transition. The data pattern
is an integrity check; causal operation, operand, coverage and fence predicates
and their negative mutations supply the maintenance-path oracle.

The acquisition comparison requires three consecutive qualified Q35/KVM/SMP8 boots
per side with the same observation-only workload and IRQ_LATENCY build flags.
The reference is an authentic export of the approved runtime plus four explicitly
enumerated observation-only additions. Its original build-input digest is checked
before adding the workload; it is a newly built control, not a relabeled old ELF.
Compatible ECAM and PCI BAR aliases are acquired and released three times, with
real read-only consumers and unchanged live driver pointers. Printing follows
all measured acquisition endpoints. Existing CPU-local calibration and continuous
IF=0 observers remain distinct from whole acquisition and whole request time.
Maxima, invalid states, missing coverage and bounded-detail overflow are retained.
The old 50-us comparison remains visible in raw observer output and is not a new
universal acceptance bound. The i9's historical 4,202,184-ns lower bound supplies
neither a KVM denominator nor physical credit for this change.

`scripts/test-device-mapping-cache.sh` composes the existing native collectors.
The current contract preserves all 39 functional boots, seventeen families,
independent page/control readback, ten layouts, destructive roles and production
policy. New cache evidence binds physical ranges, handles, VAs, capabilities,
decisions, service generations and completion. Historical contracts remain
historical. Production and ordinary DEBUG omit all new probes and recording.

The measured observer inventory is authenticated against the candidate's actual
`irq_latency_test.c` and request-timing header. The current producer declares
five finite operations; the retained reference declares four. Missing, downgraded
or foreign declarations are rejected instead of accepting either version without
source binding. Hosted request tests also inject a stale publication tag and
require rejection before any line instruction or completion fence executes.

The current fixture adapter invokes the existing device, TLB, image and stack
fixture producers directly, retaining their complete case inventories, plus the
existing resumption and retention fixtures. It derives readback and stack context
from native predicates over the captured current boots. This avoids the recursive
historical aggregator's dependency on older campaign paths. Acceptance executes
these selected producers again, including their compiled mutations; saved PASS
receipts alone do not close this obligation. The seventeen native families keep
their own complete positive and negative requirements.

The new acceptance result identifies computed serial inputs relative to its
campaign and includes their SHA-256. Only regular captured serial files can
receive this label. Historical native receipts retain their original paths; the
existing indexed transport comparator binds them to reconstructed bytes before
comparing every measurement and identity. Offline replay must not read the
original checkout, evidence or scratch roots.

## Historical blocked delivery of 2026-10-13

The following records the earlier frozen `608f2c...` candidate before the
maintainer authorized and the executor implemented the xHCI dependency repair.
Its results and limitations remain historical; the resumed result follows this
section and describes the current driver and candidate.

The executor status is **BLOCKED_FUNCTIONAL**, with an **incomplete qualified
timing comparison**. The frozen build-input identity is
`608f2c713be30895269353100c1441d20bb5d69f449108224093ad5716c8316f`.
All 39 ordinary functional boots and all seventeen native regression families
passed on this candidate. Additional stack, translation and NULL fault roles,
framebuffer-reference runs, stack lifetime, independent readback and both final
production memory/readback boots passed. These results do not satisfy the missing
cache capability and timing obligations.

The new Q35/TCG/SMP4 profile `max,-clflushopt,-clflush` reaches PCI and xHCI
initialization, then faults with vector 6 at `xhci_init`, RIP
`0xffffffff820b0574` in the frozen SELFTEST ELF. Disassembly identifies
`clflush (%rdx)`. The xHCI source is byte-identical to the approved documentation
parent and contains nineteen unconditional assembly CLFLUSH sites. The guest
cannot reach the structured cache fixture. Hosted capability-fallback tests pass,
but real guest completion of that fallback remains **NOT_EXECUTED**. The failed
guest, timeout diagnostic, original launch, candidate and disassembly are retained;
the missing boot-ready marker does not turn this guest fault into a transport bug.

Resolving this dependency requires separately scoped xHCI DMA cache-maintenance
work: audit every unconditional site, its ownership, coherent-DMA assumptions,
completion ordering and interrupt context, then choose a capability-aware policy.
Replacing every line in the existing loops with a global writeback would create
unbounded and unnecessary handler work. This implementation leaves that driver
unchanged and does not silently expand into its DMA policy.

The CLFLUSH-only TCG role completed 5,376 actual line instructions across four
executors. The late-handler KVM role passed with its managed VA and backing still
retained after timeout and late ACK. Two individual SMP8/KVM cache observations
completed 10,752 CLFLUSHOPT instructions each and demonstrated automatic size
fallback. Their third repetition failed post-observer calibration; the explicitly
planned successor series also failed its first repetition. They supply individual
instruction and causal-path evidence, not the required consecutive timing series.

For those two individual observations, the nearest-rank operation/request medians
in nanoseconds were:

| Dirty extent | Decision | Boot one operation / request | Boot two operation / request |
|---|---|---:|---:|
| 12 KiB | Range, 192 lines per executor | 204209 / 156977 | 150296 / 118781 |
| 16 KiB | Range, 256 lines per executor | 167167 / 137964 | 190382 / 142337 |
| 20 KiB | Global size fallback | 174938 / 144006 | 183505 / 141164 |

Each row has three samples per boot and eight executors. The 12-KiB row executes
4,608 line instructions per boot; the 16-KiB row executes 6,144. Full-operation
and request times include their respective service boundaries; neither measures
the uninterrupted IF=0 window. The observer's all-path continuous maxima were
234,912 and 247,135 ns. This incomplete series does not establish a cost crossover;
the 256-line threshold remains a documented bound on executor work.

All six planned acquisition-comparison boots were attempted once. The reference
had two post-observer rejections and one HPET boot, which completed its commands
but lacks the required qualified-pvclock authority. The current candidate had
two post-observer rejections and one fully qualified individual boot. In that
individual current boot, three ECAM acquisitions took 428895, 387615 and 596671 ns;
three BAR acquisitions took 333790, 412641 and 305747 ns. The nearest-rank medians
were 428895 and 333790 ns. Each acquisition issued two invalidation requests and
each release issued one; no normal acquisition issued global cache writeback.
The path-tagged continuous IF=0 maxima were 112903 ns for mapping and 59220 ns
for shootdown; the all-path maximum was 323635 ns. There was no observer detail
overflow or invalid boundary in this boot. These are six individual acquisition
samples from one boot, not a complete comparison or a demonstrated latency gain.

The rejected observer brackets remain in the raw records. Frequency predicates
passed in those rejected captures; the post-calibration observer envelope exceeded
its existing limit on one or more CPUs. No specific host event was isolated as
the cause. There was no tolerance adjustment, probe removal, affinity change or
promotion of a rejected boot. The full acquisition and continuous-window goals
remain unproven until equivalent qualified three-boot series are obtained.

The blocked review recipe reexecutes the independent native and cache predicates
and reproduces the captured failures. Its success means the declared components
and diagnostics replay, not that the product's strict aggregate gate passes.
Semantic evidence fixtures can consume an explicitly selected valid individual
boot through the same producer; this grants no consecutive-series credit.
The product gate remains fail-closed. Approved progress remains **1/13**,
maintainer review remains pending and physical comparison remains
**PENDING_PHYSICAL_CAPTURE**.

## Resumed cache validation and observer diagnosis

The resumed candidates use build-input digest
`b6783cae1adfa21bc3f2fce577bbf9ba00e578bee0495264f516dc245526ac81`.
The earlier blocked delivery and its `608f2c...` source remain historical.
Current functional, native-family and production results must be taken from
`campaign-coherent-dma`; the old campaign supplies no execution credit.

### Instruction capability and retained translation

Before the runtime request service is admitted, successful local bootstrap
maintenance uses the internal clean-history marker `1`. This marker is not a
`cpu_request` generation. Runtime history subtraction records the last validated
maintenance generation; the observation stream separately records every actual
request. A clean decision creates no cache request or fabricated service ACK.
The bootstrap seal and preserved accessible WB aliases supply the later runtime
absence-of-history proof; the numeric bootstrap marker alone supplies no such
proof.

The current no-line TCG guest boots through the corrected xHCI driver. Its actual
CPUID selects method 0 and line size 0. All three clean decisions issue no cache
request. All nine dirty decisions complete the automatic capability fallback,
with integrity checks and no optional line instruction executed. This closes the
previous guest #UD dependency; it does not establish physical DMA coherence.

The separate CLFLUSH-only TCG guest executes 5,376 CLFLUSH instructions across
four executors: three 192-line and three 256-line samples per executor. It also
completes three size fallbacks and three clean decisions. TCG supplies functional
instruction-path evidence and no KVM or physical performance authority.

The late-handler KVM guest times out generation 7 after 1,000,000,409 ns. The
initial acknowledgement mask is 7 and the missing mask is 8, for target mask 15.
After releasing the claimed handler, acknowledgement reaches 15 without failure.
The managed PTE is present both before and after that release. The owner, backing
and service remain quarantined, and a subsequent request returns status 9.
A late acknowledgement does not free the retained translation or backing.

### Predeclared measured series

All twelve boots in the finite plan were attempted once. The three independent
functional cache roles above pass. Of the nine measured boots, only cache repeat
two and reference-acquisition repeat three pass individually. There is no complete
qualified three-boot series for the cache measurements or either comparison side.
No success selector was written for these incomplete series.

The following failures are reconstructed from the native CRC-checked calibration
records. Units are CPU-local cycles. Every listed frequency result has
`clock_errors=0`; the observer rejects its post-calibration envelope with error 4.

| Population / repetition | CPU | Frozen allowance | Observed post maximum |
|---|---:|---:|---:|
| Cache / 1 | 3 | 3064 | 5526 |
| Cache / 1 | 5 | 3136 | 21414 |
| Cache / 3 | 5 | 3508 | 5048 |
| Reference acquisition / 1 | 1 | 3056 | 10594 |
| Reference acquisition / 2 | 6 | 3396 | 7480 |
| Current acquisition / 1 | 1 | 3452 | 12418 |
| Current acquisition / 2 | 4 | 3016 | 18704 |
| Current acquisition / 2 | 7 | 2860 | 6836 |
| Current acquisition / 3 | 2 | 3672 | 126468 |

The allowance remains twice the pre-calibration maximum and the frequency
tolerance remains 10,000 ppm. CPU count, topology, affinity, clock provider,
sample counts, maxima and rejection predicates are unchanged. Passing individual
boots are retained as individual observations; they cannot replace missing
consecutive repetitions or establish a before/after improvement.

### Individual qualified observations

Cache repetition two is an individually qualified SMP8/KVM observation with
three samples per size. It executes 10,752 CLFLUSHOPT instructions in total:
4,608 for the three 12-KiB samples and 6,144 for the three 16-KiB samples, with
eight executors in each sample. Its nearest-rank medians are:

| Dirty extent | Decision | Complete operation, ns | Complete request, ns |
|---|---|---:|---:|
| 12 KiB | Range, 192 lines per executor | 190677 | 142394 |
| 16 KiB | Range, 256 lines per executor | 214009 | 169568 |
| 20 KiB | Automatic global size fallback | 284204 | 235747 |

The all-path continuous-IF=0 maximum in that boot is 208,324 ns. The three clean
fixture decisions take 3,785, 2,818 and 2,368 ns and issue no cache request. Those
short fixture decisions are neither complete device acquisitions nor proof of
the complete-window latency goal. The 256-line threshold still bounds executor
work; this incomplete series does not establish a universal cost crossover.

Only reference-acquisition repetition three is individually qualified. Its three
ECAM acquisitions take 692,300, 599,031 and 505,330 ns; the three BAR acquisitions
take 329,550, 343,701 and 319,938 ns. The all-path continuous-IF=0 maximum is
171,503 ns. There is no qualified current acquisition boot in the finite series,
so these six reference samples have no qualified current denominator or speedup.
Operation, request and IF=0 quantities retain their separate raw endpoints.

### Host interruption evidence

Separate diagnostic VMs use the existing entry-checkpoint observer role. An
Intel-local ordering diagnostic using LFENCE/RDTSC/LFENCE also rejects its post
envelope. Removing the leading MFENCE in that diagnostic does not cure the
failure and is not selected for the final measurement role.

The first private tracefs capture reaches its 128-MiB limit during firmware boot,
before observer calibration. That capacity failure and its raw trace remain
preserved. The corrected collector authenticates the VM, vCPU thread IDs and ELF,
then filters KVM entry/exit events to four actual observer/interrupt-entry symbol
intervals. It changes neither host affinity nor scheduler or clocks. Both private
tracefs instances are removed after collection.

The corrected trace contains 122 matched KVM exit/entry pairs over approximately
43 seconds before reaching the same finite byte limit. One pair interrupts vCPU
0 at the first instruction of `irq_vector_255`, RIP `0xffffffff820d67be`, with
reason `EXTERNAL_INTERRUPT`. Entry resumes at the same RIP. Host `mono_raw`
timestamps are 39908.353238 and 39908.353244 seconds: a nominal 6-us interval at
1-us trace precision. All reported ring-loss counters are zero; the final partial
line is preserved. The byte limit means this is not a complete VM trace.

This is direct evidence of a host interruption in the guest interrupt-entry path
used by the calibration probe. The same diagnostic guest rejects CPU 0's post
maximum of 22,606 cycles against an allowance of 3,988, and CPU 2's 4,968 against
4,476. There is no exact synchronization record between guest TSC and host
`mono_raw`, so assignment of the host event to a particular guest probe is an
inference. The capture does not identify the unique cause of every rejection.
It grants no timing acceptance or final-series credit.

`analyze-host-boundary.py` independently authenticates the ELF symbol intervals,
launch identity, QMP vCPU IDs and raw hashes; reconciles the 122 pairs; checks the
native guest calibration/checkpoint predicates; and reconstructs the stored
`host-boundary-analysis.json`. `coherent-dma-temporal-analysis.json` preserves all
nine predeclared measured outcomes and their exact rejection inputs.

The qualified before/after comparison and complete continuous-IF=0 latency goal
remain incomplete. A function or request duration is not a continuous IF=0
window. These diagnostics justify preserving the rejection, not increasing its
tolerance, subtracting a host pause, discarding a tail or selecting a fortunate
retry. Physical comparison remains `PENDING_PHYSICAL_CAPTURE`, approved progress
remains `1/13`, and maintainer review remains separate.

### Architecture verifier adaptation

The first current architecture attempt rejected `driver_fences_preserved` before
starting that family's guest runs. Its historical predicate requires exactly 48
literal fence lines and their fixed hash in `xhci.c`. Removing the old CLFLUSH
range helper removes its final MFENCE line. The coherent-DMA implementation keeps
47 literal fences and adds thirteen publication-barrier calls and two consumption
barrier calls through `xhci_dma.h`. A source-line count alone no longer describes
these boundaries.

The named `coherent-pci-dma-v1` adapter preserves the historical 48-line predicate
for historical records. Current records bind the driver, header and code-generation
producer to the current source contract, retain the fixed 47-line inventory,
and decode the actual instrumented and production ELFs. It compiles real header
wrappers, verifies payload/MFENCE/ownership and ownership/LFENCE/payload ordering,
and rejects actual compiled omissions. Seven additional native fixtures remove the required current proof, header
fences, caller boundaries or object instructions, updating incidental hashes so
that the semantic/source binding still has to detect the mutation. The full
native producer has four positive controls and 53 negative cases, and is also
reexecuted by the current fixture adapter; its original native receipts stay
unchanged.
The previous failed attempt remains intact. This changes the verifier and source
closure, not linked kernel inputs; the current functional boots retain their
original build identity and receive no additional execution credit from replay.

### Host availability and review limits

The maintainer has only the current host. Capacity admission supplies enough
schedulable CPU capacity for eight guest CPUs, but does not promise a stable
observer envelope in every capture. The post-calibration failures therefore
remain failed qualification attempts. The bounded host trace establishes a real
interruption in the calibration entry path without establishing a unique cause
for all rejected samples. No further measurement series is selected by retrying
until a favorable result. A completion claim still requires the missing
qualified series or an explicitly revised external acceptance decision.

Agent inspection of the actual current formatting captures confirms readable
compact and wide headers, task rows, selection and footer controls. Exact pixel
enlargements resolve an initial viewing limitation of the full 2048-by-2048
image. The original captures and initial inspection notes remain preserved; the
maintainer human checklist is still pending.

### Normal device population and compatibility profile

The two native mapping traces in each ordinary boot retain identical cache
history decisions. Across the 39 boots, they describe 72 normal device
acquisitions: 36 ECAM and 36 BAR mappings in the 36 Q35 boots. Every such
decision selects no cache maintenance and emits zero cache requests. The complete
native predicate separately reconciles both required invalidations, root, targets,
acknowledgements, consumers and the entire service-generation sequence.

The three PC compatibility boots report the native `MCFG_MISSING` terminal state
and do not initialize the PCI/xHCI path. They supply compatibility coverage, not
additional ECAM/BAR samples. Inspection exposed a new aggregate-oracle assumption
that required a coherent-DMA xHCI marker even in those boots. The correction
requires exact missing-MCFG evidence and absence of a DMA marker for the already
validated PC profile; Q35 still requires the actual configuration/readback marker.
Two actual-profile positive controls and six negative mutations exercise omitted
or duplicated Q35 proof, a forged absent-driver role, missing PC cause/terminal
records and an unexpected driver marker. The current fixture adapter reexecutes
this producer alongside the existing suites. No kernel binary changes for this
correction, and no boot receives additional execution credit.

### Interrupted collection and proportional continuation

The first current clockevent collector lost its coordinator and command process
while its focused SMP24 VM remained running. The tool sessions reported exit
143, but no completed native command receipt exists; the command's actual exit
status remains unknown. HMP confirmed the retained VM was running. The owned VM
was then stopped through the existing launcher, with a successful service audit,
and all remaining runtime channels were copied with their hashes. The cause of
the process termination is not established by that evidence. The interrupted
attempt receives neither a native-family PASS nor ordinary-boot credit.

The complete current clockevent family is recollected in a new attempt. The
other six unselected families and the two production roles follow through the
existing native collectors. The ten completed families and 39 validated ordinary
boots remain preserved; final native replays still have to reexecute their
predicates. The tested PC compatibility oracle correction was published only
after the retained VM stopped, and its two positive controls and six negative
mutations passed again without any linked-kernel change. No timing-series retry
is part of this continuation.

During the recollected focused SMP24 clockevent scenario, one existing shell
synchronization marker was interleaved with stack-retirement diagnostics. Its
20-second wait timed out. The unmodified bounded synchronization routine resent
only that marker, obtained the complete marker, and observed the original run
11 completion. The closed raw serial retains the exact captured prefix, and its
command inventory still contains exactly ten sleep workloads. Both focused
scenarios pass with ten ordering and ten cancellation rounds. This transport
recovery creates no workload retry or extra boot credit; the timeout remains in
the native command output.

## Recorded executor disposition before local commit

The resumed result is **INCOMPLETE_QUALIFIED_SERIES**. All 39 ordinary functional
boots and all seventeen current native family collectors passed on the frozen
resumed source. The additional framebuffer-reference, destructive stack,
translation and NULL roles, task-stack lifetime, independent readback and two
production memory/readback boots are retained separately. Native family boots,
structured commands and offline predicates do not increase the 39-boot count.

The previous no-line-instruction xHCI fault is corrected and its real guest
profile passes. The cache operation, automatic fallbacks and retained-translation
cases have individual execution evidence. Seven of the nine predeclared measured
boots fail the unchanged post-observer qualification, including the old-runtime
control. No complete before/after comparison, continuous-window improvement or
complete virtual acceptance is claimed. Completion commit and maintainer review
remain pending. Approved roadmap progress remains **1/13** and the physical
comparison remains **PENDING_PHYSICAL_CAPTURE**.

The compact delivery's independent-component replay authenticates and reexecutes
the named native predicates while preserving the failed qualification attempts.
Its transport result cannot convert these missing timing obligations into full
product acceptance. The finalized external sidecars identify the replay actually
performed and its exact input closure.

## Later host diagnostics and source recording

The completed memory/idle diagnostic plan used thirty distinct boots and 137
framed commands, with zero guest retries. Ordinary memory qualified 0/3 reference
and 1/3 current boots; preallocation qualified 1/3 and 2/3; locked guest memory
qualified 0/3 and 0/3. The separate idle control qualified 0/3 and 1/3, while
PM QoS 0 us qualified 3/3 and 2/3. Nineteen refusals were post-observer failures;
one reference boot used the functional HPET fallback. All calibration clock
error counts were zero. PM QoS was restored to its original 16000-us aggregate.
No condition provided a complete qualified before/after pair.

A subsequent finite halt-polling diagnostic used twelve distinct boots and 52
framed commands with the same kernels and measurement predicates. With host
halt_poll_ns=200000, reference/current qualification was 1/3 and 0/3; with 0,
it was 1/3 and 1/3. All nine refusals were post-observer failures, with zero
calibration clock errors. The bounded root helper passed timeout, SIGTERM and
controller-EOF restoration tests, covered all six treatment boots, and restored
200000 ns. Collection and native replay ran as the unprivileged user. The complete
population, exact raw reconstructions and original refusals are retained under
`backups/device-mapping-cache-work-20261013T154005Z/resumption/halt-poll-20261014T141513Z/`.
This control does not establish a remedy or uniquely attribute the failures.
Both modified host profiles retain DIAGNOSTIC_NO_ACCEPTANCE authority.

The owner's subsequent instruction requests continued correction and a local
commit. Recording the functional cache and coherent-DMA implementation in Git
does not waive the unresolved timing requirement. Product acceptance remains
INCOMPLETE_QUALIFIED_SERIES; there is no complete performance comparison or
maintainer approval. The linked kernel input identity remains b6783cae1adfa21bc3f2fce577bbf9ba00e578bee0495264f516dc245526ac81.
The new source-scope entry binds the requested root handoff document explicitly;
all other allowed paths, protected anchors, instruction sites and native
requirements retain their existing meanings. Documentation closure requires
fresh harness validation and raw replay, with no new execution credit for the
39 functional boots or seventeen native families.

The commit and validation receipts live under
`backups/device-mapping-cache-work-20261013T154005Z/resumption/commit-closure-20261014T142800Z/`.
The original verified review ZIP and its sidecars remain unchanged. Approved
roadmap progress stays 1/13 and physical comparison PENDING_PHYSICAL_CAPTURE.
