# HobbyOS-UEFI

Kernel x86_64 freestanding em C. O layout principal é `bootloader/`, `kernel/`,
`shared/` e `scripts/`; o Makefile raiz é a interface canônica.

## Current maintainer acceptance

William accepted the platform power checks for HobbyOS 0.5 on 2026-12-31.
Both commands passed in the two virtual guests and on the physical i9.
See docs/platform/VALIDACAO.md and docs/platform/HARDWARE.md. Direct
ACPI S5 on the PRIME Z690-A is the first follow-up. Preserve the verified
UEFI shutdown path and production serial output policy.

The release branch consolidates the work above Kernel-Version. Historical
commit IDs and file inventories identify the original validation inputs.
Use the matching archived sources for historical replays. The active host
checks use C sources in scripts/ alongside their runners. Generated images,
QEMU state and test output stay outside the published tree.

## Previous SMP and NUMA acceptance

On 2026-12-30 William accepted closure upon the executor's approval.
PASS_TOTAL_EXECUTOR_C16 closes the original cycle (13/13) and the
SRAT/NUMA extension (4/4). See docs/concurrency/c16-executor-closure.md.
Preserve production TX-only, the measured EXCEEDED result and the 50 µs
waiver. Physical coverage was one compatibility node. The display change
in `241da27` followed the physical campaign. William authorized publishing the
consolidated feat/smp-concurrency branch and will handle the PR and merge.

William requested removal of the local working backups, build artifacts
and extra root Markdown files. Historical references below predate the
cleanup and branch consolidation. Use the private evidence packages for
replay. Keep the build scripts and their original contracts.

## Historical C16 work

C16-A passed on 2026-12-29 at frozen runtime
`1f4691b2051b21583c7cdec045986dc2445a1030`. The extracted full replay
passed all 65 commands with original reads denied in parent and child.
See docs/concurrency/c16-a-software.md and NUMA_RESUME.md. Preserve the
full local evidence including the interrupted timer attempt and compiler
failure. C16-B starts with the i9 running its host system, then separate operator steps
for GRUB, serial and bare metal. Keep exact software-tested profiles,
the physical C12 contracts, three interleaved pairs per workload and the
50 µs waiver. Production stays TX-only. No C16 total or acceptance yet.
Extension progress remains 3/4. No push.

William authorized the recommended allocator fixture budget separation with
“faça o que acha melhor e mais recomendado”. Preparation has a 30-second
bound; worker barriers retain ten seconds starting before the existing bypass
and release. Keep every admitted worker, 1024 rounds, one-second CPU requests,
thirty-second reaping and the 180-second command observer. Export actual phase
timestamps and independently verify their bounds. Preserve the original failures
and require fresh validation; this decision supplies no PASS. The provisional
mapping IPI broadcast is retained as an experiment, not selected for this fix.

William requires technical names in kernel and bootloader source, including
identifiers, diagnostic text and comments. Roadmap labels C1–C16 belong in
documentation and validation tooling. Rename phase-derived names and update
their consumers together; preserve behavior and archived raw evidence. Legacy
Python readers may retain the old vocabulary for explicit historical replay.
Hardware/compiler notation and algorithmic state phases are not roadmap names.

C16 integration found a shared SELFTEST wake row retained across the NUMA and
load-balance commands. Preserve pair-default's error 16 and the actual-C
reproduction. Runtime 07ce4a605c1e1b3dd765ab9c554429a5748c525a resets only the
selected observer row when armed under S, and retains it when disarmed.
Normal/UBSan/ASan positives and old-counter mutants passed. Keep the exact
one-delivery oracle and require the integrated matrix on this new freeze.

William accepted the C15 closure and authorized C16 with “Então ja podemos
iniciar... Vai fundo!”. Accepted extension progress is 3/4. Complete the
integrated local C16-A matrix on a frozen revision before i9 host, COM or
media work in C16-B. Preserve the full roadmap, explicit CPU/RAM/NUMA
geometries, actual-C and guest proofs, resource admission, failures and fresh
portable replay. C16-B uses the exact software-validated candidates through
GRUB/serial and retains C12's physical contracts and recorded 50-us waiver.
Production remains TX-only; laboratory RX is explicit. No push. See
ROADMAP_SRAT_NUMA.md, NUMA_RESUME.md and docs/concurrency/numa-integration.md.

The C15 executor reached PASS_TOTAL_EXECUTOR_C15. Runtime
6ee06d08320a8dabad84998e806783bb706de67d retains creator/last-CPU and topology
priority while using generation-bound private-stack NUMA hints for equal-tier
destinations. 515 hosted C executions, 33 command-policy cases, six local QEMU
roles, 28 dispatcher returns and a full extracted replay passed. Original reads
were denied in parent and child. Preserve all prior failures, the raw reader
correction and the first ZIP executable-mode refusal; final replay restored
modes from the unchanged archive. Executor progress is 3/4; separately recorded
maintainer acceptance is C13/C14 (2/4). C16 is next: integrated local software
first, then i9 host and bare metal via GRUB/serial. No physical work or push
was performed in C15. See docs/concurrency/c15-executor-closure.md.

William accepted C14 and authorized C15 with “Vamos para a próxima!” after
the C14 executor closure. Accepted extension progress is 2/4. Implement a
private-stack, generation-bound memory hint and NUMA distance tie-breaking
only among otherwise equivalent scheduler destinations. Preserve affinity,
readiness, class admission, creator/last-CPU priority, topology tiers, bounded
inspection, idle progress, periodic stability and exact physical transfer.
No allocation, firmware parsing or additional wait under scheduler locks.
Complete actual-C, local QEMU, production, portable replay and local commits.
The C14 acceptance reservation below is historical. Keep i9/COM/media work
for C16; no push. See docs/concurrency/numa-scheduler.md.

The C14 executor reached PASS_TOTAL_EXECUTOR_C14 on 2026-12-28. Runtime commit
764b0a1f7a4aafc683f5bd84f01f5d0149aa71a2 implements optional local-preference
physical page allocation, directed distance fallback, immutable provenance and
coherent node/global census. Six final resource-admitted QEMU roles, 230 hosted
C executions, 33 command-policy cases and a fresh extracted replay passed.
Original-project reads were denied in parent and child during replay. Preserve
the initial six functional captures without final campaign credit: their
collector omitted storage admission. See docs/concurrency/c14-executor-closure.md.
Extension executor progress is 2/4; separately recorded maintainer acceptance
is C13 (1/4). C15 scheduler proximity is next. Keep i9/COM/media work for C16.
The existing scheduler, clocks, ownership and production TX-only remain intact.
No push.

William accepted C13 and authorized C14 on 2026-12-28 with “BOA, pode seguir
para a próxima”. Accepted extension progress is 1/4. Implement physical page
allocation with local preference, distance-ordered fallback, real provenance
and coherent per-node accounting. Preserve constrained/DMA/contiguous global
requests, cache ownership, pressure draining and scheduler policy. Complete
hosted actual-C, local two/four-node QEMU, documentation, portable evidence
and a local commit. The completed executor result is above; C14 maintainer
acceptance remains separate. No i9, media or push.
See ROADMAP_SRAT_NUMA.md and docs/concurrency/numa-allocation.md.

The C13 executor reached PASS_TOTAL_EXECUTOR_C13 on 2026-12-28, with immutable
descriptive SRAT/SLIT topology at `6f42772c0ca0dc5f4dcefde1e6c0d9bde9a9c92d`.
Six final local QEMU guests, actual-C/sanitizer controls, CPUID regressions,
production return observations and a fresh extracted replay passed. The replay
denied original-project reads in parent and child. C13 changes no allocation
or scheduling policy. That receipt predates the separate C13 acceptance above.
See docs/concurrency/c13-executor-closure.md and NUMA_RESUME.md.
The completed C14 successor is recorded above. Keep C13–C15 local;
the i9 host and bare metal stay reserved for C16. No push.

On 2026-12-28 William accepted C12's completed executor result and authorized
starting SRAT/NUMA on the existing `feat/smp-concurrency` branch. The original
cycle is closed at 13/13. Name the four new phases C13–C16: discovery and
immutable descriptive topology; local-preference page allocation; scheduler
proximity; integrated software and final i9 validation. The former N4 and N5
are combined in C16 without removing requirements. C13–C15 validation stays
on the notebook using hosted C and QEMU. Use the i9 host and bare metal
only in C16. The COM is disconnected; no early physical execution or media
write. C13 is authorized now, with its complete local gates, documentation,
evidence and local commit. Preserve global allocation and scheduling policy
in C13, production TX-only, CPU admission, clocks, IRQ and lifetime contracts.
No push. See ROADMAP_SRAT_NUMA.md and NUMA_RESUME.md. Initial extension progress
was 0/4; the completed C13 executor result is recorded above.

## Historical C12 collection checkpoints

On 2026-12-28 the C12 executor completed all required collected-evidence gates:
thirteen physical roles, twelve physical R1 returns, final local keyboard input,
five retained SMP24/KVM roles and four virtual R1 returns, prior H2/SELFTEST/IRQ,
36 workload rows, 1458 lock-class rows, 864 CPU rows and 18 paired comparisons.
The final ZIP passed CRC and a complete replay from a new extraction with
original-project reads denied by Landlock in the parent and children. Status is
PASS_TOTAL_EXECUTOR_C12. Archive SHA-256:
`ca7df2c8b2916c0f747ed3d2332ebc12cdb71da5502d64c4ef4756bc35990e45`.
See docs/concurrency/c12-executor-closure.md for evidence, identities and limits.
The maintainer's 50-us waiver remains explicit; no universal latency improvement
is claimed. Original interruptions and reader refusals remain preserved. Formal
progress remains 12/13 until maintainer acceptance. SRAT/NUMA is not started.

Attempt040 completed all thirteen physical roles and twelve R1 returns.
Final Production passed the unchanged full verifier with local keyboard `mem`
and `cpu`, all 24 CPU rows, and clean capture/service closure. The identified
CPU-output guard completed successfully without changing the frozen collector,
images or workloads. The final numeric comparison, ZIP and independently
extracted replay remain pending; do not declare total closure yet. File-only
Landlock controls deny original-project reads in both parent and child while
admitting only the extracted input and output paths plus system runtime.
Preserve the two refused namespace preflights separately. C12 stays 12/13
pending final evidence and maintainer acceptance; SRAT/NUMA is not started.

Before final Production in attempt040, source inspection found that the CPU
summary precedes its 24 rows, but the old supervisor closed 0.5 seconds after
that summary. The retained physical query needs at least 0.699 seconds even at
the ideal 115200 8N1 rate. File-only partial/malformed/stall controls and a
paced real-process control reproduce the premature close and validate waiting
for every complete row. Future supervisors use a 15-second export bound after
the header, excluding human input time. The already-running frozen supervisor
stays unchanged: at its final CPU-input request, an identified ordinary-UID
guard may pause only that supervisor while its separate capture keeps running,
then release it after all 24 rows. Verify process identity/start time and retain
the guard receipt. No serial command, kernel change, workload deadline change
or repeated physical load follows. Production still needs its full replay.

Attempt039's fresh third Current completed all three streams and closed cleanly,
but the legacy window reader refused one task-state wait published outside the
inner mixed-priority cut (85 ns). Preserve its original refusal and unchanged
5905238-byte capture, SHA-256
`7b3b3e28aba3f600089cfdef17f2f96892df41b45a1b0f5c78aa0f44d6ff6aa9`.
The explicit host policy `task-state-pending-v1` is restricted to the exact
current/prebalance/postbalance source trees. Actual C proves their IF-clear
entry guard, delayed graph publication and 32-entry per-CPU task-state bound.
Eighteen normal/UBSan/ASan cases passed and twelve compiling causal mutants
were refused. Keep the global publisher bound below 24, all arithmetic, holds,
CRC, source, clock, workload and deadline checks. The extra wait stays outside
the measured window; its exact CPU/instruction order is not established.
Legacy readers and their task-state refusal remain unchanged by default.
The original complete capture passed the explicit corrected replay; 26 policy
refusals, unchanged reference semantics and the five-role 39-refusal suite
passed. Before continuing at 06-prebalance, prove the fresh terminal R1 return
and the six-role retention controls. Preserve both reader corrections, owner
pause and power interruption. No image rewrite or kernel change; C12 is 12/13.

William reported a power outage during the third current capture, then
confirmed the five-entry HobbyOS menu after restarting the i9. Attempt038 had
already completed five roles and their five R1 returns. Keep those exact raw
captures and replays. The interrupted 05-current has 2901148 bytes, SHA-256
`827053a0a271a20df9f2d7cf677ae085bb4de1aa887ebca53bde3b495489a353`,
and receives no partial credit. The supervisor was deliberately stopped after
the report; no kernel initiating cause is established. All interruption and
cleanup records remain preserved.

Attempt039 extends only the host continuation: the five-role prefix is bound
to the reported interruption, recovery confirmation and unchanged source/menu,
firmware, CPU population, profiles and thermal conditions. Fresh semantic and
R1 replays plus 39 refusals passed, with a no-device boundary at 05-current.
The former three-role continuation still passes 32 refusals. Start a new third
current capture from the already confirmed GRUB after the same preboot thermal
gate. Record the additional power recovery inside the third whole-evolution
pair; do not describe the series as uninterrupted. No image, workload, deadline,
production RX policy or physical acceptance criterion changes. C12 stays 12/13.

Attempt037 completed the second C3 with all three W1 streams and a closed
capture. Its reader refused the single non-ASCII byte in the two-byte pre-editor
interval before the first GRUB transmission. Attempt038 preserves that refusal
and the unchanged raw bytes. The bounded host-only decoder permits at most 16
opaque NUL/high bytes before the recorded editor TX, requires fresh correlated
GRUB identification/selection and one complete UEFI boot, and keeps every later
byte strict ASCII. Raw CRCs, source contracts, workloads and measurement guards
are unchanged. The original capture passed the corrected semantic replay; 21
causal text/CRC refusals and the 25 first-pair controls passed. No kernel change,
media write or repeated physical workload follows from this correction.
The optional three-role retained prefix must additionally preserve the original
reader refusal, bind the corrected replay to the unchanged capture, and prove
its fresh R1 return before continuing exactly at 03-current. Test that boundary
and all retained-role controls before opening the next workload capture. C12
remains 12/13; physical continuation and final delivery remain pending.

William subsequently confirmed the i9 already at the SanDisk GRUB and requested
continuation. Attempt037 retains the complete first pair only after fresh
byte-identical semantic replays, raw W1/R1 checks, matched source/menu/thermal
conditions and the preserved owner interruption. Its file-only controls passed
25 refusals and a no-device boundary starting exactly at index 02, plus the
unchanged legacy one-role controls. Keep the new capture separate and disclose
the recovery gap. Resume from the existing GRUB; do not request another reboot
merely to satisfy the earlier planned order. Images and media are unchanged.
Physical continuation and C12 closure remain pending.

On 2026-12-28 William requested stopping and continuing the next day. Attempt036
passed its first complete physical C3/current pair, both full lock-window
replays, two R1 returns to GRUB and current's local keyboard `mem`. The following
C3 capture was deliberately interrupted during its first stream. Preserve its
709713 bytes and explicit owner-pause receipts without assigning PASS or a
kernel-failure cause. The supervisor and serial reader are closed. Resume only
after a prepared, tested host continuation retaining both complete roles and
their reset proofs, followed by a new operator boot to the identified GRUB.
The existing one-role `retained_c3` path does not retain a complete first pair.
No media rewrite is currently needed. C12 remains 12/13; SRAT/NUMA is not started.

On 2026-12-28 William explicitly retained the complete C12 roadmap, including
additional paired lock wait/hold measurements. The prior W1 profiles lack those
durations and exact per-worker CPU batch endpoints; workload counters alone do
not fill that gap. Attempt035's current role passed its three workloads, replay
and local keyboard `mem`. Preserve that result separately. Pause after its R1
return to GRUB before selecting another old-profile role. The identified
`SERIAL_WORKLOAD_MEASURE=1` derivative now includes the existing
generation-bound lock windows, real enclosing `lockdiag stats`, batch endpoints
and lossless post-window event encoding. Apply the same instrumentation to all
compared derivatives, retaining their clocks, schedulers and workload contracts.
Canonical builds, causal hosted checks, all five SMP24/KVM roles on the i9,
four terminal resets and identical extracted replays passed. The software
archive is identified in SERIAL_RESUME.md. Identified media and fresh complete
physical pairs remain required. No missing-metric waiver, C12
closure or permission to begin SRAT/NUMA follows from this preparation.

Attempt034 passed the first C3 workloads/replay and physical R1 return to GRUB.
The following current boot completed wake-churn and CPU batch, but its mixed
stream announced 32780 events. With 289 seconds left, even one-digit event
fields alone required at least 347 seconds at 115200 8N1. The collector was
explicitly stopped before its impossible delivery deadline; keep that capture
incomplete, not a kernel failure or PASS. William confirmed recovery to GRUB.
The existing authority to correct host collectors covers the identified
`uart-115200-v2` delivery profile (720/600/1800 seconds). It changes no kernel
workload duration, population, qualification, receiver or binary. Preserve
legacy budgets/receipts, finite ceilings and all CRC/status checks. A retained
first C3 requires fresh identical replay, closed captures, matching conditioning
and the observed reset. Disclose the intervening failed current attempt and
operator recovery; never present the combined series as uninterrupted.

After attempt033 established physical GRUB COM but timed out before boot with
16 package readings at 51–53 C, William explicitly authorized "Usar 50–56 °C em
todas as rodadas". New physical GRUB rounds use the named host-only
`grub-50-56` window, equally for all thirteen roles. Preserve the failed 36–46 C
attempt and keep three consecutive samples, the one-second minimum query
interval, the 60-second thermal deadline and all workloads/payloads unchanged.
Legacy collectors retain their original default and receipt shape. Resume the
existing GRUB with a fresh menu/session correlation; no media rewrite follows.
This changes preboot conditioning, not in-run thermal evidence or C12 status.

After selecting C3 manually, William reported `failed to open root volume`
and requested returning to the host and fixing GRUB serial as well. This resumes
the automatic-menu correction; retain both failed physical attempts and the
explicit manual fallback's limits. A larger virtual disk reproduced the EFI
filesystem-handle failure. The GRUB generator now binds its root to the firmware
boot volume (`fw_path` or `cmdpath`), checks the menu marker there, and refuses
an unavailable origin. Its identified PCI UART profile may enable only PCI
COMMAND I/O bit 0 after exact function, device, class and BAR checks, with exact
readback and hardware flow control disabled. Do not assign BARs or enable DMA.
Actual GRUB volume and PCI UART software controls passed; physical PCI identity,
updated-media validation, serial operation and C12 closure remain pending.
Kernel and role EFI payloads remain the frozen attempt031 inputs. No partition,
firmware, internal-disk, workload, clock or qualification changes follow.

After the first GRUB physical boot displayed all five roles but could not
initialize the PCI serial port, William explicitly chose local menu selection:
"EU clico na primeira opção, dps voce faz os testes, reinicia, e vamos para a
segunda e assim por diante". Keep the installed role payloads unchanged. The
operator selects each announced role only after capture readiness; W1 still
requires the exact source and complete boot, workloads and replay. The explicit
manual-menu R1 profile proves its correlated ACK only, never serial return to
GRUB. Keep observing its terminal failure boundary and require the operator's
next selection plus a fresh verified boot. Preserve the failed GRUB attempt.
Automatic preboot thermal observations are unavailable in this mode; record
that limitation and do not grant qualified performance-comparison authority or
C12 closure merely from functional passes. Production runtime stays TX-only.

On 2026-12-27 William requested all physical test versions on the SanDisk,
GNU GRUB controlled through COM, and remote restart between completed rounds.
BOOT_MENU=1 permits the EFI loader to open its own bounded role directory on
the same filesystem. SERIAL_WORKLOAD_REBOOT=1 permits only a terminal R1 reset
after the three successful W1 workloads and their correlated final statistics.
Keep local keyboard input available then. The host must save and replay each
result before requesting reset; never advance automatically after failure.
Apply the same laboratory restart and boot-path adaptations to compared
references, identify their new binaries, and retain earlier direct-boot proof.
Production kernel RX remains disabled. No firmware, permanent boot-order,
partition, internal-disk or workload/qualification changes are authorized.
Five virtual roles and four terminal resets passed in an identified software
continuation. Physical menu/restart behavior remains pending; no C12 closure.

William reported an unresponsive local keyboard at a blinking HobbyOS prompt
after the first physical W1 reference run and requested correction before
continuing SMP tests. The finite receiver must release the shell after its
correlated final statistics; shell initialization must not advertise an input
prompt while that task is reserved. Keep the same UI correction in compared
derivatives and preserve previous physical evidence under its original profile.
Hosted and virtual input controls do not close the physical keyboard report.
C12 remains open at 12/13; the SRAT/NUMA phase waits for its closure.

Attempt 029's first W1 SMP24 run exhausted 32768 event slots (33031 events,
263 dropped); retain its FAIL. W1 now uses the existing 65536-event laboratory
reservation, equally in compared derivatives. Overflow remains a failure.
New derivative registrations identify a one-comparison reader adaptation for
that exact storage bound and preserve both original and executed reader hashes.
Older profiles retain their original bounds and identical replays. Five fresh
SMP24 software roles and extracted replays passed, including USB-only local
input after W1. This supplies no physical keyboard or C12 closure by itself.


On 2026-12-27 William explicitly authorized comparing historical references
adapted with the same command reception support, without changing workloads:
"Sim, comparar referências adaptadas com RX". This supersedes the exact
historical binary requirement for that physical comparison only. Identify
each derived source, patch, build and binary; preserve the exact originals
and never label an adapted image as the historical binary. Keep populations,
seeds, windows, deadlines, qualification and production TX-only unchanged.
The 50 us reference is no longer an owner acceptance target; preserve its
actual measured values and EXCEEDED status. Neither decision supplies total
C12 acceptance. William paused and then explicitly resumed work, confirming
the i9 running its host system on 2026-12-27. See SERIAL_RESUME.md and private attempt
026-cargas-rx for the identified preparation and current evidence.

The explicit SERIAL_WORKLOAD_CONTROL=1 laboratory profile receives only the
three fixed concurrency workloads, in order, once per boot, through the shell
task itself. There is no separate receiver executing during a handler. Keep
SELFTEST, DEBUG_ASSERT, LOCK_VALIDATOR, CONCURRENCY_MEASURE and 32 wake batches;
do not combine this profile with ordinary H2, IRQ proof, autorun or production.
The current W1 candidate has software coverage only, not C12 physical closure.
Derived references must retain their original workloads, scheduler and clock
contracts and their own identified readers. See docs/serial-console.md.
The pre-balancing reference and its exact original both failed AP bootstrap
retry admission in i9-hosted QEMU before any RX command. Preserve those
failures and the separate QEMU8 control; see SERIAL_RESUME.md. A correction
must retain both existing poll budgets, physical departure and retirement
proofs, and identify any reference change beyond the RX adaptation.

The bounded AP followup correction now distinguishes resend, wait and invalid
admission without changing either 10,000,000-poll budget. The three derivatives
identify this additional bootstrap patch separately from RX. Their unchanged
historical readers require authenticated original trees plus an exact registered
derivative inventory. Preserve the initial source-guard rejection and its
separate replay continuation. Also preserve the C3 one-byte transport failure,
the diagnostic run that did not reproduce it and the subsequent bounded-batch
host-bridge control. A new successful run does not prove the initiating cause
of the earlier discrepancy. None of these software results closes C12.

On 2026-12-26 William requested command reception on subsequent physical
test images. The C12 controlled IRQ profile adds the explicit
`SERIAL_PROOF_CONTROL=1` opt-in alongside SELFTEST, IRQ_LATENCY,
SERIAL_CONSOLE and SERIAL_PROOF_DIAGNOSTIC. Its schema-6 H2 envelope must
prove the receiver's private semaphore wait and physical off-CPU state
before the real reference handler. Resume only after the raw proof and H2
completion. Keep qualification, populations, deadlines, legacy replays and
default production TX-only unchanged. See docs/serial-console.md. This
authorization supersedes the older diagnostic RX prohibition for this
explicit test profile only; it supplies no C12 acceptance by itself.

William closed C11 R1 at 5e39db919cb0ce74126d978e55d6c3ed3a497664
with PASS TOTAL by maintainer decision on 2026-12-24. The executor passed
the incremental software gates. Independent review was waived before
completion. Local checks of original parts 09–13 do not establish delivery
to the reviewer. Formal progress is 12/13.

William subsequently authorized an SMP and RAM capacity phase across
the bootloader and kernel. Its software baseline is the local C11.5
serial R1 correction at dc18686c25eb2dad450d498cf480bfb66c124ee0.
See docs/concurrency/cpu-memory-capacity.md. Keep the default production
UART TX-only and keep validation local. Formal progress stays at 12/13.

## C11.5 serial correction

CODEX_HOBBYOS_FIX_C11_5_SERIAL_R1.md authorizes the local serial
correction at 58f76f22c7992e42162499fbffe7c19aff1c75a6. The independent
review confirmed the original captures and found premature H1 credit,
SMP24 output loss and transient UART failure. Preserve both old SMP4
refusals. Require fresh request correlation, full topology and bounded
TX progress. Four QEMU roles including SMP24, hosted tests, local commit
and incremental delivery are in scope. Keep 12/13 and await review before
physical access. No push. See SERIAL_RESUME.md.

## Original serial mandate

CODEX_HOBBYOS_C11_5_SERIAL_QEMU.md authorizes C11.5-SERIAL for local
development, hosted validation, three focused QEMU roles, local commit
and incremental delivery. Keep the console opt-in, SELFTEST only, and
exclusive with proof export. Preserve shell ownership, modal routing,
logs, panic priority, the R1 delivery reservation and default production
TX. No physical devices, physical execution, USB writing or push.
See docs/serial-console.md and SERIAL_RESUME.md.

## Historical C11 review and R1 authorization

The 2026-12-22 decision REVISAO_INDEPENDENTE_HOBBYOS_252FDD39.md closes
R1 and accepts per-CPU allocators including the mem fix at
252fdd39bbf3b4e63c2c9d6fb57ce04fe33405fe with status
APPROVED_SOFTWARE_SCOPE_WITH_REVIEW_LIMITATIONS. Progress stays at 11/13
pending the next independent decision. The reviewer ran 63 valid cases in
74 attempts with 42 compilations. Preserve the eleven LeakSanitizer refusals,
the limited continuation without leak checking, FAT reader adaptation,
different compiler and isolation refusal. No fresh reviewer guest, exact
full rebuild, physical measurement or IRQ latency acceptance follows.

CODEX_HOBBYOS_RCU_C11.md authorizes flat non-preemptible RCU, the task
registry as its sole production consumer, diagnostics, validation, local
commit and delivery. See docs/concurrency/rcu.md and RCU_RESUME.md.
Preserve C10, queued and reference ticket locks, exact transfer, placement,
lifetime, preimages, four attempts, timer and clock contracts. Only an
exclusive post-claim reclamation obligation may own retired task storage in
deferred work. Other asynchronous users keep handles. No hotplug, core
weighting, push or physical execution.

The 2026-12-24 independent review REVISAO_INDEPENDENTE_HOBBYOS_E79BB03B.md
requires C11 FIX R1. Progress remains 11/13 pending a new decision.
CODEX_HOBBYOS_FIX_C11_R1_E79BB03B.md authorizes the local remote wake
correction, incremental software validation, commit and delivery. Preserve
the original evidence and its partial transfer status. The drain must try
per-task registry admission once before claiming a bit and retire the
existing pin without reacquisition. See docs/concurrency/remote-wake.md.
Serial, physical testing and push remain outside this work.

## Historical per-CPU allocator authorization

The 2026-12-20 decision REVISAO_INDEPENDENTE_HOBBYOS_C2B55B8B.md accepts
queued spinlocks at c2b55b8be7e73609e6f82f41b60ad1d4e3e88b0b with status
APPROVED_SOFTWARE_SCOPE_WITH_REVIEW_LIMITATIONS. Progress is 10/13
until the next independent decision. The review authenticated retained
records, replayed fifteen reports with a separate continuation and ran
84 valid hosted cases in 85 attempts. The isolated entry, missing compiler
and LeakSanitizer failure remain separate from the limited continuation.
No new reviewer guests, exact rebuild, complete hosted aggregate or
physical measurements follow from that decision.

The maintainer authorizes per-CPU frame and measured object caches,
provenance, retirement, census, pressure, validation and a local commit.
See docs/concurrency/per-cpu-allocators.md. Keep constrained and contiguous
requests global. Preserve queued and reference ticket locks, CPU-local
and IRQ protection, timers, clocks, lifecycle and scheduler contracts.
Core-type weighting remains off. No physical execution or push.

## Historical queued spinlock authorization

The 2026-12-19 decision REVISAO_INDEPENDENTE_HOBBYOS_282B4487.md accepts
per-CPU software timers at 282b4487c8e9dff793be4c7dcf152211bfe56dc7 with
status APPROVED_SOFTWARE_SCOPE_WITH_REVIEW_LIMITATIONS. Progress is 9/13
until independent review. The reviewer authenticated retained records and
ran 150 valid hosted C cases in 152 attempts. The original tracing and leak
checking failures, unavailable isolated launcher, toolchain and lexical
path refusals remain separate from limited continuations. There were no
new reviewer guest boots, exact kernel rebuild, full isolated replay or
physical measurements.

The maintainer authorizes the queued spinlock backend, its integration,
validation and local commit. See docs/concurrency/queued-spinlock.md.
Keep the ticket implementation as an executable test reference. Preserve
one-shot try, FIFO, lifetime, validation, exact switch transfer, per-CPU
timers, clockevent and scheduler contracts. Core-type weighting remains
off. Physical measurement remains with the maintainer. No push.

## Historical timer authorization

The 2026-12-18 decision REVISAO_INDEPENDENTE_HOBBYOS_3E7F87CF.md accepts
scheduler placement at 3e7f87cf37d2aaa6614a243f497c970ee3533bef with status
APPROVED_SOFTWARE_SCOPE_WITH_REVIEW_LIMITATIONS. Progress stays at 8/13
pending independent review. The reviewer authenticated records and ran a
limited local continuation including 615 hosted cases. The unsuccessful
isolated entry and LeakSanitizer runs under tracing retain their outcomes.
The separate continuation disabled leak checking for the affected role.
No new reviewer guest boots, aggregate reproduction or physical runs follow.

The maintainer explicitly authorizes local software timer ownership, remote
cancellation, clockevent integration, diagnostics, validation and a local
commit. See docs/concurrency/per-cpu-timers.md. Preserve scheduler placement,
class admission, bounded registry try before S, handoff and lifecycle.
Core-type weighting stays off. Physical measurement remains with the
maintainer. No push.

Each admitted CPU services its own software timer base from its qualified local
LAPIC tick. The LAPIC period remains 1000 microseconds. The BSP retains
ownership of global time maintenance and the existing global deferred services.
Local timer service begins only after that CPU's timer base, clock, interrupt
and scheduler readiness requirements are satisfied. A CPU never drains another
CPU's timer base as its ordinary tick path.

## Historical placement authorization

The former BSP-only software timer rule applied through placement. The BSP
LAPIC was the only global clockevent and dispatched all software timers.

The 2026-12-17 independent decision REVISAO_INDEPENDENTE_HOBBYOS_C9AD7DBB.md
accepts task lifecycle and the scheduler foundation through
`c9ad7dbb884774e8b4638627bf5e35fb130de1ba` with declared review limits.
Progress is 7/13. The reviewer authenticated preserved records, ran a
limited hosted continuation and did not boot guests. The failed namespace,
tracing and interrupted attempts retain their own status.

The current mandate authorizes stable initial affinity, placement on wake,
topology-aware idle search and periodic READY pull. Preserve exact global
class admission, the bounded preimage try before S, lifecycle, delivery,
clock and handoff contracts. See docs/concurrency/load-balancing.md and
LOAD_BALANCE_RESUME.md. Local commit is authorized. Physical measurement
remains with the maintainer. Core-type weighting is disabled. No push.

## Historical lifecycle authorization

The independent review of 2026-12-16 accepts bounded idle pull at
`66831fad6e6153e37c870e1a704e86f3f2a9c80d`. The reviewer authenticated
the executor's isolated replay and ran 333 hosted cases locally. Their
namespace entry and LeakSanitizer under tracing failed. The limited
continuation does not replace either failure. No new reviewer VM or
independent kernel rebuild is implied.

Only task lifecycle consolidation and the scheduler closure matrix are
authorized. Progress remains 6/13 pending independent review. Affinity,
topology-directed balancing, physical execution and push remain outside
the mandate. See `TASK_LIFECYCLE_RESUME.md` and
`docs/concurrency/task-lifecycle.md`.

Preserve the try-only selection boundary during an active observation
cut. While holding T and Q, an IRQ or idle selector may try R once to
copy both preimages. A busy registry refuses the attempt before charge,
movement and assignment. Release R before S. The existing blocking
voluntary path and mandatory physical finish keep their separate rules.

## Historical idle selection authorization

The 2026-12-15 decision `APROVACAO_HOBBYOS_C6_7_DBCE12B9.md` accepts
system-wide class service at `dbce12b9bb9c030e86da71f8007a899d9303794d`
with status APPROVED_SUBIMPLEMENTATION_WITH_REVIEW_LIMITATIONS. The first
transfer lacked external receipts. A separate authenticated supplement
closed that gap. The executor's isolated replay and the reviewer's local
namespace and LeakSanitizer failures remain separate results. The reviewer
did not repeat the guest campaign, aggregate or exact kernel rebuild.
The loaded class test observes NORMAL progress around the INTERACTIVE
census. It does not establish simultaneous NORMAL progress inside it.

Only bounded work selection from real idle before halt is authorized.
Approved progress stays at 6/13 until independent review. Preserve class,
IPI and remote delivery obligations. Affinity, periodic or topology-aware
balancing, physical execution and push remain outside this authorization.
See `docs/concurrency/idle-pull.md`.

## Historical global class authorization

The 2026-12-14 independent review `REVISAO_INDEPENDENTE_HOBBYOS_AAA7E889.md`
accepts per-CPU remote wake delivery at
`aaa7e889f29e303a47d8c98695937f982611c276` with status
APPROVED_SUBIMPLEMENTATION_WITH_REVIEW_LIMITATIONS. The reviewer checked
Git, transport, retained records and hosted C. Namespace isolation failed
there and a scheduler component needed its original path. The original
LeakSanitizer failure and the separate limited continuation stand. No new
reviewer boots, exact rebuild, hardware test or performance claim follow.
Only system-wide service for the existing classes is authorized. Approved
progress remains 6/13. Preserve the remote queue and IPI contracts. See
`docs/concurrency/global-class-rule.md`.

## Historical remote wake authorization

The independent review `REVISAO_INDEPENDENTE_HOBBYOS_9592702F.md` accepts
the reschedule IPI at `9592702f6d407ad8674064c741ecd88a0b37ce93` with
status APPROVED_SUBIMPLEMENTATION_WITH_REVIEW_LIMITATIONS. Its retained
record and hosted C checks have environment limits. The reviewer could
not reproduce the full isolation entrypoint or exact ELF builds and used
ASan without LeakSanitizer after the original failures. Executor settings
remain unchanged. There were no reviewer boots, physical runs or qualified
performance comparisons. Progress remains 6/13. Only per-CPU remote wake
queues and their necessary lifetime, notification and safe drain integration
are authorized. See `docs/concurrency/remote-wake.md`.

## Historical reschedule authorization

The independent review `REVISAO_INDEPENDENTE_HOBBYOS_5B9E6075.md` accepts
wake destination and publication at
`5b9e6075ec7f6b6e18c97259ca46242305c6a704` within its source, retained
records, hosted C, rebuild and comparison limits. The reviewer ran the
original worker as UID 1000 with an independent FAT reader, launched zero
VMs and did not reproduce the executor's namespace. Formal progress is 6/13.
Only the dedicated reschedule IPI and its safe coalescing are authorized.
The current protocol is in `docs/concurrency/reschedule-ipi.md`.

## Historical wake collection

The 2026-10-29 independent review
`REVISAO_INDEPENDENTE_HOBBYOS_3685B292.md` accepts CPU-owned execution queues at
`3685b292c3e84d730023fe30aae44f44ee730781`, within its retained-record, hosted-C,
independent-build, Python-provenance and FAT-reader limits. The reviewer
launched no VMs. The original aggregate provenance rejection remains separate
from the explicitly resumed component PASS. Approved progress remains 6/13.
Only wake destination and safe publication/completion are authorized next;
no reschedule IPI, remote MPSC wake list, affinity, balancing or physical run.

The current wake implementation is under validation, not accepted. It acquires
T after a lifetime reference/current ownership, then the unique source,
preferred last-CPU and waker Q set in slot order. Q stabilizes remote current
occupancy. The first valid wait generation/reason chooses the destination;
an off-CPU task is published once there. Capacity preflight under the same T/Q
set precedes withdrawal of a linked wait or consumption of its winning reason.
An explicit refusal preserves the generation and wait; consumers with no
refusal result terminate instead of reporting successful delivery.
An on-CPU winner records a pointer-free
departure intent. Physical finish still transfers only local Q and two T;
it pins outgoing lifetime, marks a typed completion interval, releases that
exact set and consumes the intent in a new ordered T/Q/S transaction. Pending
eligible INTERACTIVE completions participate in exact global admission. A
common-cut preimage includes the typed intent. Tick/accounting and bounded
selection remain unchanged; immediate remote response is not claimed.
Exit cleanup and lifecycle notification may still wait before ZOMBIE commits.
Their live wait generations use the same winner and completion protocol;
`exit_started` alone does not invalidate a wake. Terminal state and reap
guards remain authoritative. The preceding candidate failed the real
`killtest all` cleanup cases; its results remain tied to that candidate.
See `docs/concurrency/scheduler-wake.md` for policy, inventory and validation.
The SELFTEST departure fixture establishes a resident, preemption-pinned
observer before entering its IF-clear hold, so observer startup does not
depend on the BSP clockevent during that hold. Its deadlines remain fixed.
The subsequent candidate passed all eleven native scheduler positives/soaks,
but its first stale-entry negative exhausted the unchanged 900-second deadline
without detection. That failed capture and its terminal observation are retained.
The current negative-only preparation replaces spontaneous migration with one
INTERACTIVE subject and one bounded NORMAL holder using the existing SELFTEST
CPU binding. It requires a real changed CPU/APIC witness and completed holder
before the original detection marker. The sixteen original workers and 200000
iterations remain. A static review then found allocation under the fixture's
preemption pin, which fresh stack mappings reject; that candidate started no
guests and its hosted creation seam was incomplete. The corrected preparation
releases the pin before allocation and blocks without locks while waiting for
residency. Only this negative profile initially places the private holder on
its validated test queue, before any queue acquisition. A compiling mutation
must reject pinned creation. Current hosted and guest closure remain pending.
Ordinary and production builds exclude this negative fixture.

The blockable-entry successor passed its stale-slot fault/control pair and five
wake focal boots, but its sixth focal failed queue independence before any of
the required operations. Its wake command itself passed. A real-thread actual-C
control reproduced an unsafe fixture barrier: a peer's IRQ wake could wait for
a queue held by the member waiting for that peer. This proves a possible cycle,
not the failed guest's unrecorded instruction ordering. The SELFTEST queue
fixture now rendezvouses with both IRQ states excluded before acquiring T/Q,
and restores IRQs only after both release T/Q. Eight rounds, 32 operations per
member and the original deadlines remain. Focused normal/UBSan/ASan positives
and compiling causal mutations passed; the corrected candidate requires fresh
complete hosted and guest coverage. No production wake or placement rule was
changed by this fixture correction.

The corrected queue fixture candidate passed all 43 native negative/control
roles and nine ordinary/quantum scheduler positives. Its first four-CPU soak
was rejected by the collector after a successful run-specific async-wait:
concurrent human completion/observer messages interleaved in the serial bytes.
The original incomplete soak remains a failure. The collector's YIELD adapter
now binds completion to the exact CRC/sequence/run-specific wait return and
records that observation boundary without inventing a printed-marker order.
Actual C publication/wait tests use real threads and normal/UBSan/ASan builds;
stale, incomplete and failed runs and compiling mutants remain rejected.
The runtime source/ELF, populations and deadlines are unchanged. Existing valid
boots keep their original collector identity; one finite replacement soak and
the remaining current campaign are still required.

On 2026-11-01 the maintainer confirmed deletion of the accepted delivery ZIP
and its parts and authorized implementation to continue. The maintainer then
removed that deleted archive from this delivery's replay scope and required a
complete PASS from the new implementation. Historical evidence availability
must be reported honestly; hashes do not restore missing bytes.
No historical boot or qualified QEMU executable is replaced by a new candidate
without its required evidence. The following collection-time text is retained
as historical status, not a description of current acceptance.

Historical acceptance and implementation chronology retained:

The 2026-10-26 UTC independent review
`REVISAO_INDEPENDENTE_HOBBYOS_E01B948D.md` accepts task-state serialization at
`e01b948d4288ed9439540a40b7a78c09731146bc`, within its retained-record, hosted-C,
independent-build and replay limits. It launched no new VMs. Registry/accounting
and task-state preparation are accepted; approved progress remains 6/13. Only
CPU-owned execution queues and a bounded synchronous compatibility bridge are
authorized next. No reschedule IPI, remote wake list, affinity, periodic
balancing or physical execution is authorized. Preserve the original parser
provenance rejection separately from the review's component continuation.

The authorized migrated blocking order is object -> identity-ordered task
state -> slot-ordered runqueue -> registry. Any necessary retained scheduler
coordination has a single declared position between runqueue and registry and
must not wrap all local queue operations. The ownership design in
`docs/concurrency/per-cpu-runqueue.md` confines that coordination to class
admission, shared wait-list links and aggregate lifecycle/statistics controls.
The working runtime uses per-CPU queues and transfers only the local queue and
two task locks across the physical switch. Selection has a closed validator
exception for try-only task acquisition under one or two ordered queues; it
never waits for a task ticket in that order. Class admission, wait-list links
and aggregate lifecycle controls retain S after Q and before R. The current
voluntary selector first uses that same closed try-only window. Only BUSY
enters the existing reference/reservation, ordered blocking and revalidation
transaction. Successful acquisition still revalidates global class admission
and transfers the exact local queue/task set. The fixed sustained-switch
negative preparation previously exceeded its deadline while workers advanced;
the new path requires fresh guest regression, without reducing its population
or extending the deadline. Historical boots retain their actual source identity.
The first try-first candidate passed 363 hosted C executions but again exceeded
that guest deadline. That candidate's successor passed 393 hosted executions but also exceeded the
same guest deadline, with a separate terminal capture showing incomplete worker
progress. The current preview uses existing per-queue atomic hints; exact global
class admission remains under S at commit. The physical task-transfer APIC
witness is shared with the enclosing handoff within the same IF-clear Q/T scope.
Arrival still checks a fresh physical APIC reading, with cached-identity and
forged-witness mutants rejected. IRQ/deferred preemption observation retains
its coordinated identity and transferred-lock checks. The isolated C and source
controls passed; all dependent gates remain required for the new candidate.
The fixed sustained-switch guest still exceeded its deadline after that change.
A bounded hosted profile identified the complete stack-canary scans as a
concrete local operation. Guard loads now use alias-safe integer copies while
checking every byte at every existing call site. Exhaustive single-bit,
alignment, page-boundary and compiling-mutant controls passed; they do not
supply guest credit or permission to remove guards. The full current campaign
remains pending and its capacity refusals and failed attempts stay preserved.
The next departure protocol samples physical APIC once at scheduler entry,
within an uninterrupted IF-clear scope. A single-use identity/sequence witness
is revalidated before dequeue and consumed by typed begin; arrival independently
reads physical APIC. All exact T/Q, identity, lease and reference checks remain.
Its isolated C and caller mutation controls passed; the new runtime still needs
complete builds, hosted and guest regression. The preceding guard-load runtime
passed 429 hosted executions but exceeded the fixed guest deadline. It receives
no replacement credit from this proposal. Guest execution will not overlap owned
hosted producers, builds or retention work.
The current common-cut task observation uses a permanent bounded preimage workspace. A short
marker acquires initialized queues in slot order, publishes the timestamp/epoch
and releases the queues before copying any task. Existing T/Q writers preserve
the first preimage before mutation; accounting ticks acquire no new lock.
Sequentially consistent admission/recheck and in-flight counts protect workspace
reuse, and registry references preserve task lifetime. Only CHANGED/BUSY retry,
at most four times; failure preserves output and first cause. The localized
actual-C and caller tests have passed on their recorded inputs; the current full
campaign and guest proof are pending. A non-zombie reaper scan remains read-only.
Actual zombie mutation revalidates all claim conditions after write admission.
Remaining on the same local idle task still uses Q/S observation, with no task
writer or fictitious switch. Snapshot readers remain pinned while restoring IRQs
between rows; remote transitions and local IRQ accounting may progress.
Implementation and validation
status are recorded in `PER_CPU_RUNQUEUE_RESUME.md`. Existing deadlines,
classes/quanta, local accounting, lifetime and physical handoff remain required.
The concurrent-churn laboratory consumer discards a rejected page and retries
only a valid typed transient exhaustion, within its fixed whole-command budget
and existing deadline. It retains pending boundary removal and first/last
causes; no refusal counts as a completed snapshot. Its C/record controls passed
on their recorded inputs; the new candidate's guest campaign remains pending.

Historical acceptance retained:

The 2026-10-24 UTC independent review
`REVISAO_INDEPENDENTE_HOBBYOS_7EBCE606.md` accepts the task registry and CPU-local
accounting preparation at `7ebce606b8ead199d33c5b46e7090a9b2a613dc2`, within
the review's retained-record, hosted-test, rebuild and replay limits. The
reviewer launched no VMs. Approved progress remains 6/13. Only task-state
serialization is authorized next; the two class queues and scheduling policy
remain global. Per-CPU runqueues, reschedule IPIs, remote wake queues, balancing
and affinity require another decision. The authorized combined blocking order
is `object -> task-state lock(s) -> scheduler -> task-registry`. A lookup may
pin lifetime under the registry first, but must release that lock before
acquiring task or scheduling state. Multiple task locks use immutable identity
order. A closed nonblocking selection exception or typed physical transfer
requires explicit validator support and causal tests before caller integration.
The design and implementation status are recorded in `TASK_STATE_LOCKS_RESUME.md`.
Optional comparison, physical reservations and unproved historical causes
remain unchanged. The review's original AST receipt rejection and explicit
compatibility continuation must not be described as an unchanged-entrypoint PASS.

Historical acceptance retained:

The 2026-10-23 UTC independent review
`REVISAO_INDEPENDENTE_HOBBYOS_7CDAE952.md` accepts descriptive CPU topology at
`7cdae95286a0a59c8cba7d5077d004d7140383d6`, advancing approved progress to
6/13. Its hosted tests, retained guest audit, replay and independent builds have
the environment limits recorded in that review; the reviewer started no VMs.
Only separation of the task registry and CPU-local execution accounting is
authorized next. The existing two global class queues, scheduling policy and
physical switch handoff remain in force. A registry lock and its intermediate
validation order are authorized; task locks, per-CPU runqueues, reschedule IPIs
and remote wake queues require another decision. Waits continue to use
`object lock -> scheduler lock`. Topology remains descriptive, including its
explicit synthetic fallback. Approved progress remains 6/13 during this work.
Optional comparison limits and the reserved physical capture are unchanged.
The initiating causes of historical HPET, QEMU and host PID 1 failures remain
unproved; this acceptance supplies no retrospective attribution.

Historical acceptance retained:

The 2026-10-22 UTC independent review
`REVISAO_INDEPENDENTE_HOBBYOS_1B7AEBAB.md` accepts the snapshot consistency
correction and qualified native TSC functional closure at
`1b7aebab61834ce0d3234ca4a6c99f03975bc7a9`, advancing approved progress to
5/13. Its composed replay, independent hosted tests and retained guest checks
have the limits stated in that review; they are not fresh reviewer boots,
physical approval or measured parity with the reference system. Descriptive CPU and
cache-sharing topology is now authorized. Scheduler placement, affinity,
runqueues, balancing, lock order and clockevent ownership remain unchanged;
subsequent implementation requires another maintainer decision. The historical
HPET image panic and host PID 1 failure retain their unproved initiating causes.

Historical acceptance retained:

The 2026-10-18 UTC independent review
`REVISAO_INDEPENDENTE_HOBBYOS_0797BBBF.md` accepts debug lock validation and
statistics at `0797bbbf1232528d6265d37a1150e81ede463afe`, advancing approved
progress to 4/13. Its source, retained-record and replay checks have the
environment limits stated in that review; they are not a new VM campaign,
physical approval or qualified comparative latency result. This supersedes
earlier no-advance statements for that implementation only. The
device-mapping acceptance with timing limitation remains unchanged. Continue
valid reference guest comparisons in QEMU; a comparison without sufficient
authority is optional and nonblocking. Functional, integrity, production and
regression gates remain mandatory. Preserve historical failures and do not
claim unmeasured speed parity. Qualified native TSC timekeeping is currently
authorized; subsequent implementation requires another decision. Qualification
of a provider used for deadlines is functional correctness, not an optional
comparative benchmark.

## Accepted registry and accounting baseline

The authorized preparation adds `scheduler -> task-registry` to the existing
object-to-scheduler order. Registry-only identity/lookup operations release the
registry lock before acquiring scheduling state. A synchronous lifetime
reference stabilizes a task across that gap and is balanced on every exit.
Publication and terminal claim acquire scheduler then registry. The registry
lock never spans allocation, output, clock calls, cleanup, blocking or a switch.
It is registered in the validator graph. No per-task lock or per-CPU queue is
introduced by that accepted preparation. Current/idle and the physical scheduler-lock handoff remain under
the scheduler protocol; the common accounting writer owns its CPU-local state
with local interrupts excluded and never takes the global queue lock.

## Build canônico

```bash
make deps-check
make kernel-check
make image
```

Toda mudança de kernel executa `make kernel-check`. Mudanças que afetam a
imagem executam também `make image`. Frames automáticos do kernel não podem
ultrapassar 2048 bytes; use `make stack-check` quando o caminho alterado roda
em task do kernel.

Para candidatos bare-metal de produção, use obrigatoriamente
`make production-image`. `SELFTEST_AUTORUN=1` exige `SELFTEST=1`. Breadcrumbs
de boot usam uma linha serial atômica por marker. Não introduza limite de CPUs
como atalho diagnóstico; o LAPIC permanece em 1 ms salvo experimento posterior
explicitamente autorizado.

Production images exclude laboratory shell commands. Build with `SELFTEST=1`
to use `irq`, `accounttest`, `taskdiag`, stress and regression commands;
`irqlatency` also requires `IRQ_LATENCY=1`. Keep the same build role across
kernel and image rebuilds. `python3 -B scripts/test-command-policy.py` checks
the actual registry in production, DEBUG and SELFTEST roles.

## QEMU para agente

```bash
make qemu-agent-start SMP=1 ACCEL=tcg
make qemu-agent-status
make qemu-agent-monitor HMP='info status'
make qemu-agent-type TEXT='taskman' ENTER=1
make qemu-agent-key KEY=esc
make qemu-agent-logs
make qemu-agent-stop
```

Use HMP, não automação de janela. Acompanhe serial, debugcon e trace. Sempre
pare o QEMU e remova apenas sockets/PIDs temporários pertencentes à execução.
Somente um harness pode possuir `.qemu` por vez.

## Regras de runtime

- Em modo IOAPIC, o PIC legado permanece mascarado e toda redirection entry
  desconhecida começa mascarada. IRQ ISA é resolvida por MADT ISO e GSI base.
- Timers LAPIC são calibrados em 1000 us, preparados mascarados e ativados
  somente no release. Inicializar o contador HPET não arma timer0.
- An invariant TSC may provide native monotonic time only after bounded
  frequency, cross-CPU and conversion qualification for every participating
  CPU. Provider selection is frozen at the boot barrier. HPET remains mandatory
  for bootstrap, calibration, reference checks and fallback; its Timer0 remains
  quiescent. The existing qualified KVM provider retains its own contract.
  A failed selected provider cannot silently reset time, extend deadlines or
  switch providers at runtime. The BSP LAPIC retains global maintenance and
  deferred polling. Each ready CPU runs its own software timers from its
  local LAPIC with the unchanged 1000 us period.
- APs aguardam o barrier de interrupções com IF=0. Preempção por hard IRQ exige
  handoff voluntário do contexto bootstrap e gate por CPU.
- Serviços externos e MSI só são liberados depois que seus handlers e
  consumidores estão prontos. Nova lógica por CPU usa a topologia descoberta.
- Scheduler e switch devem preservar runqueue, on-CPU, stack guards e o
  handoff físico exato.
- Wait objects retain prepare/commit/abort. Queue integration follows the
  authorized `object -> task state -> runqueue -> coordination -> registry` order. Pending
  cancellation and interruptible wait preparation remain serialized together;
  no new task lock may be acquired by blocking while the scheduler lock is held.
- Nunca guarde `task_t *` em callback futuro. Depois de publicar uma task, use
  handle ID/generation. Reaper libera somente depois de cleanup, notification,
  off-CPU, filas limpas e referências zero.
- Kernel threads são non-killable por padrão. Kill é cooperativo, tasks
  killable precisam de cancellation points e contexto com ownership não é
  liberado manualmente.
- Clock monotônico não é contagem de IRQ. HPET usa leitura high-low-high; uma
  capability de contador largo não torna a transação MMIO atomicamente larga.
- O gate `accounttest lapic-rate` preserva o threshold 700. Resultado virtual
  só tem autoridade de cadência quando CPUs schedulable do host >= vCPUs do
  guest; oversubscription preserva o FAIL bruto e exige controle KVM não
  oversubscribed, sem retry, pinning ou alteração do kernel.
- Input escolhe destino e enfileira atomicamente sob o router lock. Consumer
  não adquire router/modal lock a partir da queue. Input modal não pode vazar
  para a shell.
- Owner modal é task ID mais lifecycle generation, nunca nome. Toda API de
  input/end exige token. O worker é independente e a shell aguarda completion.
  Cleanup primário e recovery de owner executam exatamente uma vez.
- Testes concorrentes precisam observar concorrência real. Não declare PASS
  por ausência de fault, por contador global não causal ou por sequência
  artificialmente serializada.

## CPU-local protection

CPU-local pointers and multi-instruction local state access require an explicit
non-preemptible scope or a documented non-switching interrupt/boot context.
Local interrupt masking is additionally required when a maskable interrupt
handler can access the same state without another valid synchronization
protocol. Disabling preemption does not disable interrupts, protect against
other CPUs, make NMI access safe, or permit blocking. Never retain a current-CPU
pointer beyond the scope that stabilizes CPU identity. Preserve the existing
IRQ-save APIs and their exact interrupt-state restoration contracts.

## TASKMAN

Os contratos públicos vivem em `docs/taskman-v1-*.md`. TASKMAN usa snapshot
copy-only, ordenação por PID, paginação, refresh entre 50 e 2000 ms e ESC como
única tecla de saída. `USER=Root`, `AFF=Any`, `MEM~` é estimativa de kernel,
`%CPU` é amostra por delta e seleção não executa kill.

Frames estáveis não podem limpar a região inteira. Header e rows compartilham
um único schema de offsets. A apresentação usa `ConsoleCell` e cores nativas;
escapes ANSI crus são proibidos. `graphics.c/.h` e `task_format.c/.h` ficam
protegidos em manutenção estritamente visual.

Gates ativos da apresentação:

```bash
scripts/test-taskman-visual.sh naming
scripts/test-taskman-visual.sh image-payload
scripts/test-taskman-visual.sh focused
scripts/verify-taskman-visual-evidence.py all
```

O SHA-256 bruto da imagem FAT identifica um candidato concreto, mas não é um
oráculo de igualdade entre formatações. Continuidade de uma imagem recriada é
provada pelo kernel e pelos cinco payloads extraídos; serial de volume e
timestamps pertencem aos metadados do container.

A revisão visual humana é separada dos gates automatizados. Não marque o
checklist automaticamente e não substitua artefatos congelados de release por
um candidato de revisão.

## Disciplina de trabalho

Preserve mudanças preexistentes. Não use Git destrutivo, não esconda falhas,
não antecipe campanhas e não faça push sem pedido explícito. Uma falha deve ser
classificada como build, transporte, shell, guest fault ou comando estruturado.
Use status exato do handler e registros machine-readable; marker humano
intercalável não é um segundo oráculo.

Create every final review ZIP and its companion files under the actual
repository's ignored `backups/` directory. Preserve the tested source identity
and original evidence when preparing a smaller transfer. Declare the included
inputs and offline replay scope; delivery and executor PASS do not imply
maintainer approval. See `docs/memory/artifact-retention.md`.

Gates permanentes do bring-up:

```bash
irq check
irq controllers
irq routes
irq boot
scripts/test-interrupt-bringup.sh all
scripts/test-timer-clockevent.sh all
```
