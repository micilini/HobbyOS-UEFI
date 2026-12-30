# Entry-residual diagnosis under the isolated host

Recorded 2026-10-15 after the owner renewed continuation and asked whether
Debian/Linux under QEMU also experiences latency variation. UID 0, clean
`feat/smp-concurrency`, commit `323fd86975cd4af9d3856182a2ea0ba6011769ad` and
tree `e57d15d0dbf681aa5812544e9f9939eca2e4d898` were verified before work.
All previous populations remain closed. This report does not grant acceptance.

## Question and unchanged conditions

The preceding ordinary-candidate experiment located refused envelopes mainly
in the leading segment, without a proved outside-guest intersection in the
traced failure. The renewed question partitions that segment using the existing
entry-checkpoint candidate. It distinguishes the interval before the checkpoint
from the subsequent register-save interval and separately intersects the
original host trace. It does not assume one instruction is responsible.

The same host boot `dfd41302-6f8b-4f1f-9f72-845fb563ead8` remains active:
Ubuntu 7.0.0-28-generic, full-tick/isolation CPUs 4-11, housekeeping CPUs 0-3,
and IRQ/workqueue masks 00f. Eight QMP-identified owned vCPU threads use eight
distinct cores; owned support threads use housekeeping. All twelve host CPUs
remain online. There was no further host restart, tuning, quota, priority,
frequency, governor, halt-poll or third-party workload change.

Every new boot is Q35/KVM/SMP8, 2 GiB, one socket/eight cores/one thread and host
CPUID. The existing checkpoint candidate is
`fb035be8980f8e6318deeb7b73fa12974f19b102b8f61e87bb61b81938e76221`, ELF SHA-256
`86e5b72e8440d407ce3dbfb76e02de62d0c156b51c41cf8b2e6d251fd0f2ca3e`, FAT SHA-256
`1cefed3583b0786aea670cc8047c2da8b87a49a22010e6da3adaf2509f8a8b26`.
Its flags are DEBUG_ASSERT=1, SELFTEST=1, SELFTEST_AUTORUN=0, IRQ_LATENCY=1,
IRQ_ENTRY_DIAGNOSTIC=1, IRQ_LOCAL_TSC_ORDER=0, IRQ_LATENCY_DETAILS=1.
This broader diagnostic profile adds more work than two timestamp reads.
Its durations cannot be pooled with the preceding ordinary candidate.

No build or guest source edit was needed. Source runtime remains
`ee56ce1be0413dacae5b76ddb71d92763c073c08`, tree
`7b5101ba4de21fc5bf3fa514d70957c98940e7b1`, C/build digest
`fe18a8f08203755c0bb4e7c522c370f6c6bccfdc56b1136e06d0eb4830d11a51`.
All candidate bytes and five FAT payloads were checked before collection.

The finite plan was frozen before launch with SHA-256
`50b6fc042380765242ee6a24176003e67427b31ceae873a0a0555e7acc4c584a`.
It retained the original six-command acquisition sequence, 4,096 probe attempts
per boot, 120-second calibration deadline, 180-second command timeout, and
allowance of exactly twice the same CPU's pre maximum. There were no retries,
warmup exclusions, changed tolerances or fifth boot. Rejected finish handlers
stop their sequence normally, so the completed population has 18 transactions.

## Results and retained uncertainty

| Slot | Original native result | Eligible / invalid | Host trace |
| --- | --- | --- | --- |
| entry-control-before | POST_OBSERVER_REJECTION | 4062 / 34 | None |
| entry-trace-first | OBSERVER_QUALIFIED_DIAGNOSTIC | 4065 / 31 | Complete; no post excess reproduced |
| entry-trace-second | POST_OBSERVER_REJECTION | 4064 / 32 | Complete; two unattributed post probes |
| entry-control-after | POST_OBSERVER_REJECTION | 4071 / 25 | None |

The four distinct boots retain 16,384 attempts, 16,262 eligible probes and 122
invalid probes. There are 64 CPU/calibration rows, zero clock-error rows and
three observer-error rows. Two probes exceed the allowance in the same CPU/role
row, so there are four exceeding probes, not four rejected boots. Zero clock
errors under this oracle do not prove a perfect clock in every state.

The two binary traces contain 12,303,171 and 12,041,984 events, totaling
24,345,155, with zero loss. All twelve CPUs have unchanged SMI counts across
each VM bracket under the existing counter-epoch assumptions. No calibration
maximum has a proved outside-guest intersection. The two traced exceeding
probes have complete local alignment on host CPU 6, guest CPU/APIC 2, with no
observed scheduler switch or conservative KVM exit-to-entry overlap in their
leading/trailing segments. Both full envelopes remain unattributed.

Original cycles, without subtraction:

| Slot | CPU | Attempt / probe | Allowance | Entry residual | Register-save segment | Tail publication | Return residual | Envelope |
| --- | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| control-before | 7 | 37 / 0 | 3996 | 6106 | 126 | 132 | 366 | 6730 |
| trace-second | 2 | 153 / 0 | 3896 | 5372 | 170 | 166 | 480 | 6188 |
| trace-second | 2 | 362 / 0 | 3896 | 680 | 10330 | 178 | 524 | 11712 |
| control-after | 5 | 213 / 1 | 3724 | 8396 | 158 | 152 | 442 | 9148 |

The new evidence rejects an exclusive first-probe explanation: the final
control's excess occurs at probe 1. It also rejects a single dominant entry
subsegment for every observed excess: three are entry-residual dominated and
one is register-save dominated. Discarding the first probe cannot repair the
retained population. No such exclusion was implemented.

The segment names are intervals, not isolated instruction costs. The frozen
ELF shows that entry residual includes the outer timestamp suffix, timestamp
publication, software INT, vector stub and prefix up to the first checkpoint.
The register-save segment includes checkpoint bookkeeping, register pushes,
scratch setup, the readiness check, MFENCE/LFENCE and the next timestamp.
The observed 10,330 cycles cannot be assigned to a particular PUSH, MFENCE,
cache miss, execution-rate effect or hardware stall from these witnesses.
Source and complete function disassemblies are supplied for this distinction.

One accepted diagnostic and three refusals do not establish a stable failure
rate, constant tracing cost, temporal gain or the required consecutive
qualified comparison. No clocks, scheduler policy, observer precision or
acceptance criteria were changed to obtain a different outcome.

## What the Debian/Linux evidence actually says

The existing three Debian 6.12.111 final boots were replayed from their raw
records and reproduced their original result exactly. No new Linux VM ran.
For the correctly sized 16-KiB BAR, all nine retained complete-cycle observations
range from 15,381 to 169,209 ns; acquisition ranges from 577 to 2,110 ns. These
are instrumented operation durations. They are not the HobbyOS observer
envelope, an IRQ-off bound, an identified clock defect or a speed ranking.

All 27 old samples remain supplied, including the oversized 1-MiB BAR warnings
and the causally unrelated request. Those warned observations are not used for
the illustrative valid-BAR range. Debian lacked CONFIG_IRQSOFF_TRACER and did
not execute HobbyOS's pre/post observer gate. The old kernel/module/initramfs
remain local; this delivery replays raw predicates, not another Linux boot.

Linux documents guest preemption despite disabled virtual interrupts in its
[KVM timekeeping documentation](https://docs.kernel.org/virt/kvm/x86/timekeeping.html).
Its [OSNOISE documentation](https://docs.kernel.org/trace/osnoise-tracer.html)
explicitly identifies a VM example where host interference appears as hardware
noise. [Timerlat](https://docs.kernel.org/trace/timerlat-tracer.html) separates
interrupt-delivery delay from scheduling delay. These primary references,
consulted on 2026-10-15, establish that Linux is also exposed to latency variation.
They do not prove that Debian would fail the same HobbyOS observer criterion,
nor attribute a particular new HobbyOS interval to the host.

## Replay, preservation and disposition

The original return-partition, capture, binary, residency, trace, correlation
and boot fixture suites passed before collection. Native results, raw probes,
all entry checkpoints, per-role/CPU/probe strata, complete binary streams,
source/ELF identities and SMI brackets are retained. The delivery reconstructs
the 461-file candidate build harness from current source plus four authentic
Git-object overrides and consumes the actual five FAT payloads. The unchanged
collection harness has its own frozen manifest.

Work is in `backups/observer-entry-residual-work-20261015T232634Z/`. All owned
VMs and private trace instances ended; global tracing and production ELF/FAT
hashes are unchanged. Inactive working copies are retained after the previous
lsof/FUSE refusal; no retirement was retried and no evidence was deleted.
The current isolated boot lasts until the next normal host restart.

Product status stays BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES;
diagnostic status is UNRESOLVED_WITH_COMPLETE_TRACE. Approved progress stays
1/13 and physical capture remains PENDING_PHYSICAL_CAPTURE with the maintainer.
The 39 ordinary boots, seventeen families, synchronous release, cache history
and failure quarantine are unchanged. No subsequent roadmap work or push occurred.

The remaining causal boundary is an interval inside guest execution containing
multiple instructions and possible hardware effects. Distinguishing store/fence,
cache or execution-rate effects requires an additional discriminating witness;
these traces do not justify blaming one of them or changing the guest clock.
The four slots are closed. Their rejected observations must not be replaced by
repeated attempts until an accepted sample appears.
