# i9 fixed-guest-CPU diagnostic, 2026-12-26

**12/13, physical measurements pending.** SSH was used for two declared
diagnostic guests of the unchanged 5182787a candidate, ID 31ae6ff500745cdc.
Proof 37 exhausted its 2 GiB raw trace bound. Its partial trace remains
preserved; the guest and original replay failed on observers 16 and 20.
All 48 workers completed and 242/264 cells qualified. Its compact notebook
evidence archive has SHA-256
`1f5f84941325462fa4f3ac8876558cc7d6ff26b7d9a1962e44dbf8ee84e28f9a`.

Proof 38 corrected that transport capacity failure: raw pages went to an
owned SSD directory with a 16 GiB bound. A CRC-checked stop gate required
both calibration headers, all 48 worker joins, the frozen snapshot and
the terminal calibration record. Its seven positives and seventeen
negatives passed, including replay of the original 37 stop boundary.
The private instance retained 8,844,521,472 raw bytes and 147,856,613
events, with zero loss and no undrained entries. Compression followed VM
shutdown. The reader and guest ran as UID 1000. Global tracing settings
were unchanged and the owned trace instance was removed.

The unchanged replay still failed on observers 19 and 20, with all 48
workers complete, 242/264 cells qualified, 238 maxima reaching 50 us and
a raw maximum of 53,491,907 ns. Tracing and SSD writes perturb this guest;
this is diagnostic evidence, not a qualified timing series.

Exact Ubuntu linux 7.0.0-14.14 source, boot frequency receipts, complete
ancestry and ioctl coverage establish unit TSC scaling and the retained
offset. The general uninterrupted-residency adapter conservatively refused
four maxima because host scheduling interrupted their enclosing windows.
That refusal is preserved. A separate fixed-guest-CPU supplement requires
every captured KVM event for a vCPU to use one physical CPU and attributes
only original adjacent exit/entry gaps. Its controls preserve migrations,
missing endpoints, wrong identities and ineligible probes as refusals.

For the two final rejected probes, the captured local timer vector 0xec
caused VM exits within the leading envelope. On vCPU 20, 130,517 of
136,129 cycles are a proven outside-guest subset; 5,612 remain unassigned.
On vCPU 19, the corresponding values are 101,519 of 106,673, with 5,154
unassigned. Scheduler records name raw-reader between exit and re-entry.
The frozen allowances remain 4,978 and 4,290 cycles. No time is subtracted,
no original FAIL is changed, and this cannot diagnose physical capture 007
or the earlier untraced guests.

Records are in private 019-observador and 020-coletor directories and the
identified i9 work directories. Full raw host traces remain on the i9;
the notebook retains compact guest evidence, results and provenance.
The SanDisk was reidentified on the i9 and still matched the five original
007 boot payloads at this checkpoint. No new physical boot or media write
has occurred. Preparation 021 declares a fresh hardware diagnostic of the
bounded sibling guard with unchanged qualification; reconnect and identify
the notebook serial adapter before arming capture or requesting boot.


# Return checkpoints and rejected post-calibration interference

The newest finite diagnostic uses a distinct candidate built from unchanged
sources at a9e94820e695deb7faed85cc07967d73e8d1ff73, with the existing
IRQ_ENTRY_DIAGNOSTIC=1 flag. The normal reviewed guest remains frozen. The flag
also enables existing interior/clock/heap/tick/writeback observations, so this
image is not an isolated two-timestamp change or a new performance baseline.

`irq_observer_return.py` first invokes the native complete checkpoint verifier.
For each eligible original probe with outer endpoints a,d, interior b,c, entry
checkpoint t and tail-publication checkpoint u, it retains the four segments
a..t, t..b, c..u and u..d. Their sum must equal the unchanged leading+trailing
envelope. Ineligible probes remain present without invented segment authority.
Host intervals are recomputed from the retained exit/entry events and unioned,
then intersected with these segments. Missing alignment stays unknown. The
decoder rejects a checkpoint inside a proven outside-guest interval, identity
or endpoint changes, double counting and any attempt at timing acceptance.

The second instrumented boot contains one eligible post exceedance. Original
guest endpoints are 95785301756, 95785302702, 95785319130 and 95785352172;
t=95785302484, u=95785319338. CPU/APIC 1, TID 699776/start ticks 18816991,
host CPU 10, VM 87210815-3f0f-4688-8c8f-5c18dc58cbca, boot
21a3ffe9-b18c-489e-9c35-de857a7f76b0 identify the sample. Its local unit-scale
bridge uses offset 18446252703591882876, yielding host endpoints
491465902970496, 491465902971442, 491465902987870, 491465903020912. The original
allowance is 5,024 cycles, envelope 33,988, interior 16,428, whole probe 50,416.

The KVM EXTERNAL_INTERRUPT exit at 491465902990500 and entry at
491465903018134 prove 27,634 outside-guest cycles. The conservative interval
lies wholly inside the 32,834-cycle return residual; the other segments are
728, 218 and 208 cycles. The 6,354-cycle envelope complement is unassigned.
The complete local scheduler stream has no switch of this TID in the enclosing
interval. Integer bridge arithmetic has zero rounding error in this admitted
same-CPU epoch; cross-CPU coherence, perfect hardware clocks and architectural
VM transition timestamps are not inferred.

The event reports interrupt information 0x800000ec. Exact installed
linux-hwe-7.0 7.0.0-28.28~24.04.1 source defines 0xec as LOCAL_TIMER_VECTOR.
Both exit and following entry save RIP 0xffffffff820b7b6d. In diagnostic ELF
SHA-256 86e5b72e8440d407ce3dbfb76e02de62d0c156b51c41cf8b2e6d251fd0f2ca3e,
INT 0xff is at 0xffffffff820b7b6b, followed by MFENCE at the saved RIP and the
outer RDTSC at 0xffffffff820b7b73. The guest had returned from its interrupt;
this event does not measure the execution time of MFENCE or a pure host handler.

A separate CPU/APIC 0 pre-calibration maximum has envelope 26,022, allowance
52,044 and a 19,462-cycle host timer interval, leaving 6,560 cycles unassigned.
All 32 per-CPU/calibration maxima across both new traces are retained, including
the 30 without a proven intersection. Initial and final maxima stay distinct.

All four diagnostic native results remain rejected/qualified/rejected/qualified.
The first untraced control's 10,422-cycle post envelope has 9,224 tail-publication
cycles, with no trace to attribute them. Complete contemporaneous MSR_SMI_COUNT
brackets show no increments on any host CPU for all four new VMs. This excludes
counted SMI only under the counter-epoch assumptions and does not resolve old
probes or other hardware stalls. The original 9,006-cycle ordinary-candidate
post refusal remains a distinct unresolved case.

The 26,136,548 new raw events have zero loss. One observation per control and
instrumented role is insufficient for a reliable tracing perturbation estimate.
The native oracle was not relaxed; 6,354 residual cycles are not subtracted or
compared as if they were an accepted corrected measurement. New diagnostics
cannot complete the original timing groups. Product status remains
BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES, progress 1/13.

Five synthetic positives/nineteen exact-reason negatives and five retained-data
positives/ten causal mutations cover the new conjunction. The delivery replays
the full raw captures, ELF/source evidence and native predicates in an isolated
unprivileged consumer. All four slots are closed, all owned VMs/instances ended,
and host controls/global tracing remain unchanged. No source/runtime repair or
automatic host tuning follows from this finding.

---

# Supplemental calibration maxima diagnosis

The optional `--calibration-maxima` mode of `irq-host-binary-analyze.py` retains
its original post-exceedance result and adds every eligible per-CPU maximum in
both calibration roles, including all ties. `irq_observer_maxima.py` binds this
selection to the full decoded guest ledger and unchanged native maxima/allowances.
A pre-calibration attribution never resolves a different post-calibration refusal.

Replaying both existing complete captures selects 32 maxima. One has a conservative
host intersection: CPU/APIC 5, role 0, index 372/probe 1, TID 688176/start ticks
17947709, host CPU 10. Guest endpoints are 34808559372, 34808581758, 34808592514,
34808592916. The admitted scalar bridge maps them to 468706759848992,
468706759871378, 468706759882134, 468706759882536. The EXTERNAL_INTERRUPT exit
at 468706759850304 and entry at 468706759869218 cover 18,914 of 22,788 envelope
cycles. The 3,874-cycle complement is unassigned; no subtraction is applied.
The original allowance is 45,576 cycles. The trace contains no switch of this
TID over the enclosing local interval.

The exact `linux-hwe-7.0 7.0.0-28.28~24.04.1` source maps valid interrupt vector
0xec to LOCAL_TIMER_VECTOR. The recorded guest RIP is the LFENCE immediately
after the outer timestamp at 0xffffffff820b3dfc. The event proves a timer-triggered
VM exit and subsequent outside-guest interval; it does not isolate the timer
handler's own execution cost. The original CPU 0 post excess remains separately
unattributed. All original decoder output fields compare exactly with the prior
accepted replay. No original temporal acceptance or phase approval follows.

The packed scratch hypothesis is weakened by the distant neighboring recorded
CPU 1 publication. Raw cross-CPU counter distances are a screening observation,
not an established clock bridge. No cache-contention patch is justified by this
record. Earlier local-order and entry-return experiments remain closed.

`irq_host_smi.py` reads only Intel MSR 0x34 through existing O_RDONLY descriptors.
It does not load modules, write MSRs, change CPU placement or run a VM. Its
consumer requires the same host epoch, all declared CPUs and outer monotonic
brackets covering the entire capture. A positive increment stays unattributed;
unchanged counters exclude only counted SMIs within the stated counter-epoch
assumptions and do not exclude other hardware stalls. The actual current reads
fail the historical VM bracket negative. No retrospective SMI claim is made.
[Intel's SMM specification](https://www.intel.com/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-3c-part-3-manual.pdf)
describes default SMI/RSM handling that can leave and resume VMX without the
ordinary KVM software exit/entry pair. This is a coverage limitation, not evidence
that an SMI caused this probe.

The exact installed hwlat implementation permits instances but uses a shared
`tracing_thresh`; it would change the currently zero threshold. Its worker also
selects CPU affinity and intentionally masks host interrupts. It was not enabled
under the private-event-capture authorization. Its independent hardware sampling
would not supply missing timestamps for a past guest probe.

The new work is at `backups/observer-residual-work-20261015T180825Z/`. No new guest
population was opened. The unresolved post cause still needs a distinct observation
of the return/store boundary with contemporaneous hardware-counter coverage and
unchanged original endpoints. The current frozen-runtime authority does not
justify changing the observer, excluding outliers or retrying for qualification.

---

# Binary host observer capture: current result

The renewed four-boot diagnostic recovered trace coverage. Both instrumented
boots have complete continuous streams and pre/post KVM windows, zero losses,
all twelve host CPU files, and matching kernel read-event counts. The diagnostic
result is `UNRESOLVED_WITH_COMPLETE_TRACE`; product timing remains blocked.
The earlier text-capture and alignment-only results below remain historical.

## Transport and isolation

`scripts/irq-host-raw-reader.c` uses installed libtracefs 1.8.0 buffered raw page
reads, one reader per host CPU. It opens only the task's private instance and
exclusive output files, drops to UID 1000, drains after tracing is disabled and
reports bytes/errors. `irq_host_binary_capture.py` preserves SHA-256 identities
before retiring losslessly compressed raw duplicates. No compression or event
formatting occurs during the guest workload. Fixed byte/time bounds remain.

The exact installed trace-cmd 3.2 source was inspected. Its record path can write
`/proc/sys/kernel/ftrace_enabled` despite selecting a private instance, so that
path was not invoked. The installed raw-reader library provides the necessary
mechanism without those global writes. Linux source was not copied into the
HobbyOS runtime. Host-only load and native CLI decoding controls precede the
finite VM population. All failures remain in the external delivery.

## Local bridge and its limits

The existing gated launcher captures fork ancestry and VM/vCPU creation before
QMP identifies vCPU indices, TIDs, start times and APICs. Scheduler filtering
retains both switch-out and switch-in, even with another common PID. Initial
VMCS offset writes are present before calibration and all later writes are
checked; this adapter rejects changes during the consumed epoch. Full raw events
and their captured format/header ABI are consumed, not only PASS summaries.

The exact Linux 7.0.0-28 Ubuntu source ties constant-TSC initialization to native
`tsc_khz`. QEMU explicitly requests 2,611,200 kHz for each vCPU. A read-only
four-byte kernel scalar, boot frequency, configuration and source constraints
prove that native rate; non-native or unproven requests remain rejected. The
source's known-frequency/SMP/constant-TSC paths exclude the examined runtime
recalibration writers in this boot. The first scalar receipt is later than the
first trace; subsequent before/after receipts agree. This is a source-bound
scalar proof, not a cross-CPU clock calibration or a rebuilt host kernel.

`irq_host_resident.py` considers every physical CPU's complete KVM stream. All
four endpoints must uniquely match one host CPU, and the enclosing interval
must contain no scheduler switch of that TID. A switch or ambiguous match makes
the local correlation insufficient; this adapter cannot attribute scheduling
cost across migration. Migration outside the local probe is retained and does
not imply a zero-error cross-CPU clock. The unit-scale/offset subtraction has
zero integer arithmetic error in this admitted local domain; hardware clock
perfection and tracepoint-to-transition error are not inferred.

Linux `arch/x86/kvm/vmx/vmx.c:7633` records entry before the hardware enter/exit
call at line 7699; line 7743 records exit afterward. Fast-path reentry follows
that exit trace, so it does not justify omitting exits. Exit-to-entry tracepoint
pairs delimit conservative outside-guest subsets. Entry-to-exit pairs enclose
both the guest and transition-side code; they do not measure pure guest cycles.
No whole-pair or unobserved interval is charged to a guest instruction.

## Captured residual

The first trace has no eligible post excess. The second has one: CPU/APIC 0,
probe 3/index 125, TID 688171, host CPU 1. Its original allowance is 3,188 cycles;
the envelope is 9,006 (488 leading + 8,518 trailing), with a separate 5,876-cycle
interior. The conservative CPUID exit/entry pair lasts 1,062 cycles within that
interior and does not intersect the envelope. Complete scheduler data shows no
switch of this TID over the enclosing local interval. Proven envelope coverage
is zero; all 9,006 cycles remain unattributed. No frequency conversion, observer
subtraction, tolerance change or original-probe exclusion follows.

In the frozen ELF, the trailing timestamps are RDTSC at `0xffffffff820d2ae1`
and `0xffffffff820b3e13`. Between them are tail record stores, register restore,
IRET and ordered timestamp fences. `g_irq_probe_tail` has 16-byte per-CPU slots;
multiple slots occupy a host cache line. Contention of those writes is a specific
next hypothesis requiring discriminating evidence. These bytes do not prove
contention occurred, do not exclude untraced hardware activity, and authorize
no runtime alteration or additional population by themselves.

The unchanged native results are rejected/qualified/rejected/qualified across
the four roles. The small control pair leaves instrumentation effect
indeterminate. Both qualified diagnostics stay separate from the original
12-slot comparison; that series remains incomplete. All 39 functional boots,
seventeen native families and production results retain their original identity.

---

# Bounded host observer capture

The current live result is `BLOCKED_TRACE_COVERAGE`. Both diagnostic traces
failed coverage; neither is evidence that the host caused a rejected endpoint.
The earlier alignment-only checkpoint remains below as history.

`scripts/irq-host-trace.py` configures only task-owned tracefs instances and
executes the existing native runner as the checkout owner. A pre-exec PID gate
and event-fork bind VM creation to the QMP vCPU/TID/APIC identities. Scheduler
capture includes incoming switches under another task's common PID. The
continuous instance retains TSC-offset writes and filtered VM/vCPU/TSC ioctls;
a second instance gates KVM entry/exit events over the native calibration
commands. Native serial markers delimit collection, never clock alignment.

The installed-source bridge requires constant-TSC default initialization,
complete configuration coverage and no nonzero KVM_SET_TSC_KHZ request. A
causal slice also requires an unchanged offset committed before the capture
window, complete local guest-entry/exit pairs, one physical host CPU over the
entire enlarged calibration window, and no event loss. Migrating lifetimes
remain insufficient. Read-only cross-CPU MSR brackets constrain their sampled
state only and are not extrapolated over guest execution. An entire
sched_switch marker pair is not charged as architectural off-CPU time.

`irq-host-observer-correlate.py` preserves the original four endpoints and
observer allowance, unions overlapping proven intervals, and refuses either
live capture before assigning any causal result. `irq-host-capture-audit.py`
streams the retained raw bytes, compares decoded records with kernel read
counts, and reports overruns and capture bounds. `irq-host-*-fixtures.py`
exercise the adapters with synthetic positives and causal negatives; these
fixtures do not establish a host cause.

The live population consumed three slots, all native post-observer refusals.
The first capture has 539,315 overruns; the repaired capture has 4,314,120 in its
KVM window and none in its continuous scheduler/configuration stream. The
fourth slot was not executed after the target became unobservable. Details and
preserved input revisions are in the current resume and external delivery.
The product stays blocked; no runtime, tolerance, workload, timeout, host
scheduler setting or clock provider was changed.

---

# Host observer correlation

Recorded 2026-10-15. The executable remains `ee56ce1be0413dacae5b76ddb71d92763c073c08`.
The preceding harness/documentation commit is `66bce97308e083b3806aa15c46021abc692406ef`.
The current review accepts the delivered functional inventory. Its 39 ordinary
boots and 17 families are not reopened by this diagnostic work.

## Admission result

`BLOCKED_CROSS_DOMAIN_ALIGNMENT`: a bounded transformation from each guest TSC
epoch to the host trace timeline has not been demonstrated. This is a limitation
of the prepared diagnostic path, not a finding that the hardware cannot support
such a measurement. It does not establish a defective guest clock or host
scheduling interference.

No diagnostic VM was launched. All four proposed slots remain `NOT_EXECUTED`;
there was no replacement attempt, new tracing session, host tuning or runtime
change. The private tracing-instance interface and required events are visible,
but instance creation and capture capability were not exercised after the
alignment admission failed. Trace loss, causal coverage and instrument overhead
are **unmeasured**, not zero.

The product remains `BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES`.
Approved progress remains 1/13. Physical capture belongs to the maintainer's
final closure. Subsequent implementation is not authorized.

## Facts established before capture

Read-only inspection observed UID 0, twelve schedulable host CPUs, sufficient
quota/cpuset capacity for eight vCPUs, and no lockdown restriction. The host is
Ubuntu `7.0.0-28-generic`, source package `linux-hwe-7.0 7.0.0-28.28~24.04.1`;
QEMU is `1:8.2.2+ds-0ubuntu1.16`. Package verification reported no modified files.
The exact-version source archives and distribution patches were checked against
their DSC SHA-256 values. Selected source files were reconstructed with the
applicable patches. These are version-bound source inspections, not rebuilt
host binaries or captured interference.

The global tracer was `nop`, `tracing_on=1`, and its selected clock was `local`.
No global buffer was read, cleared or consumed; no trace setting was written.
Available clocks included `mono_raw` and `x86-tsc`. The latter calls
`rdtsc_ordered()` and reports cycles, not nanoseconds. The source applies clock
selection to the selected trace array; changing the global clock is unnecessary
and prohibited in this task.

Actual event formats were retained for KVM entry/exit, TSC offset/tracking,
master clock, pvclock, scheduler transitions/lifetimes and ioctl boundaries.
They establish the available fields, not that a corresponding event occurred
in a HobbyOS boot.

## Clock and identity gaps

| Prepared route | Established fact | Remaining requirement |
| --- | --- | --- |
| KVM offset event | `kvm_vcpu_write_tsc_offset` emits the previous and next offset before installing the new value. | Capture the correct VM's initial state and every subsequent epoch; the event does not carry the TSC multiplier. |
| External read-only vCPU ioctl | `KVM_GET_DEVICE_ATTR` exposes the offset inside the owning address space. | `kvm_vcpu_ioctl` rejects a caller whose `current->mm` differs from the VM's. Duplicating an fd does not bypass that check. No failed ioctl or new VM was fabricated to restate this source-level restriction. |
| Native launcher identity | QMP can bind the real vCPU index, TID and APIC property; the native collector queries after launch. | Post-launch discovery cannot recover an already-missed initial offset. Starting paused alone does not move QEMU's vCPU initialization after discovery. |
| Owned pre-exec tracing | Per-instance `event-fork` and event PID filtering can follow descendants. The installed source special-cases scheduler switch-in as well as switch-out. | This is a possible initial-state capture design, not a completed collector. It still needs scale-transition coverage, process lifetimes and a bounded clock bridge before VM admission. |
| Raw host TSC | Current clocksource is TSC; constant/nonstop TSC and ART are exposed. Read-only `IA32_TSC_ADJUST` values were zero on all twelve CPUs. | These observations do not provide a measured upper bound on cross-CPU alignment error throughout migration. Zero adjustment is not an independently established zero-error bridge. |
| `kvm_pvclock_update` | Carries guest TSC timestamp, system time, multiplier, shift and flags. | Its multiplier converts the published pvclock tuple; it is not itself the VMCS guest/host TSC scaling ratio. The tracepoint timestamp is later than the tuple's sampling instant. The relation to the selected host trace clock and its error still require proof. |
| `mono_raw` | Provides a coherent host clock choice. | Guest-cycle endpoints still need an explicit rate/origin/epoch transformation; serial receipt times cannot supply exact anchors. |

The missing uncertainty is recorded as unknown, never as an invented number.
No offset was fitted to a latency peak. No rejected cycles were converted into
qualified times. A future narrowly specified bridge producer must supply its
sampling boundaries, scale/offset epochs, migration treatment and conservative
error before this population can be admitted. This report does not claim to
have exhausted every possible bridge design.

## Offline correlation contract

`scripts/irq-host-correlation-model.py` is deliberately an **offline contract
model**, not a live ftrace decoder or a privileged collector. It accepts only
explicit synthetic fixtures and rejects live-capture or timing-acceptance
claims. There is no unvalidated switch that grants real-host authority.

It reuses the reviewed observer's endpoint decomposition and original probe
validity. The contract binds VM, boot, candidate, process/thread lifetime,
vCPU index, KVM vCPU ID, guest slot and APIC separately. It keeps raw endpoints,
allowance, host events, epoch transformation, uncertainty, losses and residual
coverage. It rejects missing, duplicate and mismatched boundaries and never
adds overlapping KVM and scheduler intervals twice.

A scheduler switch-out tracepoint precedes the architectural context switch.
The model therefore retains the marker interval without charging its whole
duration as proven off-CPU time. A matched blocked-task wake/return fixture can
supply a narrower interval, subject to a future live adapter proving that
producer's semantics. KVM exit-to-entry tracepoint intervals similarly describe
only a provable subset outside the guest, not pure instruction cost. Synthetic
positive cases prove these arithmetic rules, not an event on the real host.

Ten positive cases and thirty-one exact-reason rejection controls cover
switch-in under another `common_pid`, migration, KVM with/without scheduling,
interval union, scale/offset epochs, uncertain alignment, loss/truncation,
identity reuse, nonintersecting events, missing/duplicate events and attempted
promotion to temporal acceptance. Endpoint, offset and identity changes each
invalidate the previous report. The original observer fixtures are retained.

Run the synthetic contract with:

```sh
python3 -B scripts/irq-host-correlation-fixtures.py
```

The live raw-event adapter, independently verified bridge and joint-capture
consumer remain unimplemented and receive no replay or causal credit.

## Retained experiment and delivery

The proposed finite plan keeps Q35/KVM/SMP8, 2 GiB, one socket/eight cores/one
thread, `-cpu host`, the current latency image and the original acquisition
commands. It preserves the 120-second calibration deadline, 180-second native
command deadline and all probes. Its four roles are control-before, trace-first,
trace-second and control-after, with no retries. Admission failed before the
first role; neither control was spent merely to produce activity.

The twelve historical timing slots remain separate: reference-before 2/3,
current-acquisition 0/3, current-primitives 1/3 and reference-after 1/3. Their
49,152 probes retain 48,935 eligible and 217 invalid attempts, 192 CPU/calibration
rows without clock errors under the original oracle, and fourteen refused
post-observer rows. Their missing host trace cannot be reconstructed afterward.

The work directory is
`backups/timing-authority-diagnosis-work-20261015T135431Z/`. Its plan, preflight,
received instruction/review, source-version receipts, model controls and replay
scope distinguish available bytes from local-only history. A new delivery under
`backups/timing-authority-diagnosis-<UTC>/` records the eventual scripts/docs
commit separately from the frozen executable. No production rebuild or repeated
functional campaign is required by these changes.

Primary version references: [Ubuntu kernel source package](https://launchpad.net/ubuntu/+source/linux-hwe-7.0/7.0.0-28.28~24.04.1),
[Ubuntu QEMU source package](https://launchpad.net/ubuntu/+source/qemu/1:8.2.2+ds-0ubuntu1.16).
Conceptual references: [KVM timekeeping](https://docs.kernel.org/virt/kvm/x86/timekeeping.html),
[ftrace](https://docs.kernel.org/trace/ftrace.html),
[OSNOISE](https://docs.kernel.org/trace/osnoise-tracer.html).
None of these documents proves interference in the retained boots.
