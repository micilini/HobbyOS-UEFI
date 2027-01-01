# Isolated host observer experiment

Recorded 2026-10-15 after the owner restarted the host into the prepared one-time
entry. The host boot ID is `dfd41302-6f8b-4f1f-9f72-845fb563ead8`; UID 0 and
`feat/smp-concurrency` at `ef230aaeed325afe18a156e1fe06c26a9eded252` were
verified before edits. Its tree was `3228ea178e9862709cfa2ee5665b54f7c533d47d`.
The worktree was clean. These scripts/documentation changes do not change the
runtime `ee56ce1be0413dacae5b76ddb71d92763c073c08`, its tree
`7b5101ba4de21fc5bf3fa514d70957c98940e7b1`, or C/build input digest
`fe18a8f08203755c0bb4e7c522c370f6c6bccfdc56b1136e06d0eb4830d11a51`.

## Actual environment and scope

Host kernel `7.0.0-28-generic` booted with `nohz_full=4-11`,
`isolcpus=domain,managed_irq,4-11` and `irqaffinity=0-3`. The live full-tick and
isolation masks are 4-11; workqueue and default IRQ masks are 00f. All twelve
host CPUs remain online. The eight selected CPUs are distinct cores without
SMT siblings. QMP binds each of the eight guest CPUs to its actual native TID;
the owned QEMU vCPU threads were assigned to CPUs 4-11, one per CPU, and its
support threads to 0-3. Initial/readback facts and mutation journals are retained.
Point snapshots prove the observed assignment, not uninterrupted residence.

The guest stayed Q35/KVM/SMP8, 2 GiB, host CPUID, one socket/eight cores/one
thread. The ordinary latency candidate is
`431e7ada3825535f7401e99928a011d3ef870b4d7482ffbd0db90061e5b168a3`, ELF SHA-256
`97ee5039e2f3b5e83c4c7da48db59ee935f786845e20e4a1435968d59dff92c4`, FAT SHA-256
`34780bf972fdf0c275241146cc8623e90b2f281c812de9005ad814d15b166462`.
Its flags remain DEBUG_ASSERT=1, SELFTEST=1, SELFTEST_AUTORUN=0, IRQ_LATENCY=1.
No entry-checkpoint flag, new build, runtime patch or changed guest allowance
was used. Scheduler policy, quotas, priority, governors, frequency, halt polling
and third-party workloads were not changed.

The hypothesis was that adaptive ticks and separation of housekeeping would
reduce host timer interference in this unchanged observer. The four slots were
declared before launch, each with the original six-command acquisition sequence,
120-second calibration limit and 180-second command timeout. Failed finish
handlers stop their command sequence normally; no audit/report was invented.
All earlier populations remain closed. No fifth VM or comparison campaign was
started after these outcomes.

## Results and causal limits

| Slot | Guest observer/native diagnostic | Eligible / invalid probes | Host trace |
| --- | --- | --- | --- |
| tickless-control-before | POST_OBSERVER_REJECTION | 4073 / 23 | None |
| tickless-trace-first | POST_OBSERVER_REJECTION | 4073 / 23 | Complete, no attributed endpoint gap |
| tickless-trace-second | OBSERVER_QUALIFIED_DIAGNOSTIC | 4080 / 16 | Complete, no post excess reproduced |
| tickless-control-after | POST_OBSERVER_REJECTION | 4079 / 17 | None |

There are four distinct boots, 16,384 attempts, 16,305 eligible probes, 79 invalid
probes and 64 CPU/calibration rows. The unchanged oracle reports zero clock-error
rows and three observer-error rows. The two binary captures retain 22,818,790
events with zero loss. Contemporaneous SMI counters on all twelve host CPUs show
no counted SMI in each VM bracket under the existing counter-epoch assumptions.
No result is a qualified comparison boot; the explicit host role remains
diagnostic and cannot be promoted through the default-placement verifier.

All three rejected maxima are the first probe of their attempt, with a dominant
leading segment. Values below are original cycles, without subtraction:

| Slot | Guest CPU | Attempt / probe | Allowance | Leading | Interior | Trailing | Envelope |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: |
| control-before | 7 | 368 / 0 | 3404 | 3328 | 14234 | 504 | 3832 |
| trace-first | 4 | 508 / 0 | 3756 | 4102 | 16144 | 538 | 4640 |
| control-after | 2 | 323 / 0 | 3340 | 6646 | 11282 | 464 | 7110 |

For trace-first, the complete local stream binds the rejected probe to host
CPU 8. All four endpoints have a unique enclosing guest window under the
captured unit-scale, VMCS-offset bridge. There is no scheduler switch over
that local residency and no conservative KVM exit-to-entry interval intersecting
leading or trailing. The entire 4,640-cycle envelope remains unattributed.
The CPUID exit within the separate interior cannot explain the endpoint excess.
No calibration maximum in either trace has a proven outside-guest intersection.
This does not exclude microarchitectural stalls or unobserved hardware effects.
It also does not establish a clock, cache, instruction-ordering or guest defect.

The environment did not satisfy the stability requirement. A small four-boot
diagnostic, containing different traced/untraced roles, cannot establish a
latency improvement percentage, constant tracing cost or a reliable failure
rate. Earlier ordinary measurements ran in another host placement and cannot
be combined with this population. The mechanism counts remain intact; they do
not substitute for the missing qualified HobbyOS comparison.

## Harness repairs and replay

The first preflight stopped before any QEMU launch because the inherited
default-placement check counted the collector's housekeeping mask (four CPUs).
The corrected admission checks the declared eight-CPU set against captured
cgroup ancestry. An offline negative still rejects a shared quota of four.
The initial zero-VM plan, failure and source are retained; its successor uses
the same four named slots and commands, with new explicit harness identities.

Five trace-event IDs changed across the host restart. All twelve field/printing
layouts match the prior boot after replacing only the ID line. The new original
format files are preserved and consumed. The original failed hash check is
recorded; no old-boot ID was substituted into the new trace.

Four positive and thirty negative authority controls, seven launch-profile
negatives and a negative using the actual qualified diagnostic proof protect
the integration. The fifteen earlier default-placement negatives still pass.
Existing trace/identity/decoder controls pass, and an earlier native result
replays identically. A final consumer check additionally rejects a placement
application from another host boot; all four actual native outcomes replay
identically after that strengthening. The frozen collection harness is retained
separately from this later consumer change.

Work is retained at
`backups/host-tickless-measurement-work-20261015T223516Z/`. All owned VMs and
private trace instances ended; global tracing is unchanged. Native retirement
refused its first working-copy deletion because lsof could not inspect the
desktop FUSE mounts. The guard and failure are preserved, and inactive working
copies remain local. No original evidence or candidate was removed to fit the
delivery. The one-time GRUB selection was consumed; current isolation lasts
until the next normal host restart. No additional host restart was executed.

## Product disposition

`BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES` remains the product
status; diagnostic status is `UNRESOLVED_WITH_COMPLETE_TRACE`. Approved progress
stays 1/13. The 39 ordinary boots, seventeen families, production payloads,
physical cache history, synchronous release and quarantine remain unchanged.
Physical capture stays `PENDING_PHYSICAL_CAPTURE` with the maintainer.

The new discriminating observation is the first-probe leading excess with
complete local host coverage. A subsequent decision can target the entry
residual versus register-save portion using the existing checkpoint profile,
or obtain evidence of a hardware execution-rate/cache effect. Neither is
established here. Repeating the same slots, relaxing the allowance or blaming
the host without another witness cannot close the requirement. No subsequent
roadmap implementation or push occurred.
