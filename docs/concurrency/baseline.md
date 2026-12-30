# Concurrency measurement baseline

The measurement role is explicitly opt-in: `SELFTEST=1 CONCURRENCY_MEASURE=1`.
Ordinary SELFTEST retains the same workload driver with internal recording
unavailable. Production and ordinary DEBUG contain neither the command nor
the recorder. This facility observes the existing scheduler; it does not
change its queues, classes, quanta, clock providers, interrupt period or locks.

## Measurement design and schema

Observation schema version 3 uses one numbered session and copied task handles. No future
observation retains a task pointer. Worker registration precedes release
of the start barrier. The initial semaphore wait generation is excluded from
workload wake measurements. All other observed wait generations are retained.

| Metric | Actual boundary and population | Unit |
|---|---|---|
| Scheduler lock | Admission before the actual scheduler ticket/try operation through completion; blocking attempts/completions, nonzero ticket distance and try successes/failures are separate | operations |
| Wake to handoff | Successful wait transition through `scheduler_finish_switch`, executing on the destination stack after ownership validation | ns |
| Wake to resume | The same successful wake through the worker observation immediately after the sleep API returns; includes the API return and observation entry tail | ns |
| Migration | Consecutive completed handoffs for the same registered task lifecycle, with valid, different execution slots | transitions |
| IRQ accounting | The actual `scheduler_account_cpu_locked` call in the nonblocking IRQ scheduling path, after lock acquisition and before scheduling decisions | ns |
| Empty bracket | Consecutive reads immediately after the accounting bracket, on the same pinned CPU | ns |

The accounting population is system-wide and has separate per-CPU eligible
epilogues, gate skips, try misses, invocations and invalid intervals. A small
worker cohort is not required to occupy every CPU. No skipped tick has a zero
cost sample. Lock wait, EOI, timer dispatch and context switching are outside
the accounting bracket. The accounting input timestamp is unchanged.

The existing qualified KVM provider supplies a shared origin and stable-time
contract. HPET fallback uses its existing split counter sample and conversion.
Each endpoint records validity against the session's provider and epoch.
An invalid flag does not distinguish every individual clock-read rejection;
such a population fails closed. Neither API publishes a new
global monotonic floor for measurement. Backward or changed-domain endpoints
are invalid, never clamped. The existing global clock-health counters and boot
qualification records accompany each run. HPET resolution is reported from
its period. Empty brackets are diagnostics and are never subtracted.

The recorder uses bounded static storage: 128 worker identities, 32,768 task
events, 8,192 accounting intervals per supported CPU and 512 periodic clock
reference attempts per session. Overflow invalidates
the corresponding completeness claim. All CPU-local operations run within
the existing IRQ exclusion contract and restore the incoming IF exactly.
Hooks allocate nothing, print nothing and acquire no additional lock.

A combined atomic generation/open/reference word admits writers. Closing
clears admission before the controller waits with interrupts enabled for
accepted writers, including pending blocking acquisitions. A frozen snapshot
is exposed only after references drain. Storage cannot be reset while a
session is owned. A generation mismatch fails closed. The old fixture-only
spinlock observer remains independent.

Accounting export groups up to sixteen samples per record. Each group preserves
the original endpoints and validity bits through unsigned hexadecimal deltas,
decoded modulo 2^64. Compression happens after the session freezes. It changes
neither observation overhead nor the sample population. The parser rejects
mixed formats, missing indices, malformed deltas and incomplete groups. The
original schema remains available for historical replay.

Periodic KVM reference records retain both complete raw points, CPU slot,
attempt ordinal and outcome. An uncertain overlap is a rejected acquisition;
only a fresh pair satisfying the unchanged 10,000-ppm full-containment
predicate completes that group. At most four acquisitions share the same
last accepted predecessor. Invalid domains, backward endpoints, disjoint
rate intervals and exhaustion remain failures. The observer performs bounded
copies and atomic admission/publication without reading another clock.
This extra work is present only in the explicit measurement role. Its cost
is included in raw observed intervals when the reference path intersects a
measurement endpoint; it is never subtracted.

Each admitted reference group drains before export, including a group that
finishes after admission closes. Bootstrap qualification, initial notified
resume references and internal snapshot retries are separate populations.
The new replay checks the exact periodic groups and their unmodified raw
endpoints. Earlier schemas report those diagnostics as unavailable; they do
not gain reference coverage retroactively.

Raw task events carry task ID, lifecycle, wait generation, wake sequence,
execution/source slot and timestamp. Offline reduction distinguishes first
observed placement, same-slot resumption, migration, successful and obsolete wakes,
deferred ready and outstanding wakes. Cancelled wakes remain explicit in raw
reason fields and invalidate these normally completing workloads. Local and remote distributions
are separate at each endpoint. First execution is the completed handoff;
the worker-resume observation may include a later preemption or migration.
Wake coverage requires actual remote completed handoffs, and replay checks
that each non-deferred resume follows its causal handoff. The handoff and
resume populations remain separate even when their observed CPU slots match.
Quantiles use nearest rank, `ceil(p * n)`, with no interpolation.
An empty applicable population is inconclusive; an inapplicable population
has count zero and null quantiles. No timing threshold is an acceptance target.

The session closes after worker completion, before reaper drain. Exact handle
absence for three stable observations and `free_inflight == 0` independently
establish retirement before contexts can be reused. That proof is outside the
measurement denominator. A finished flag alone never establishes retirement.
The admission-close timestamp ends that denominator. Already admitted lock
operations and accounting writers may finish in the bounded drain tail; their
outcomes remain included for exact reconciliation. Task events cover the
completed worker cohort. No claim is made about unregistered system-task
migrations before or after the session. Warmup execution before activation is
unobserved history. Every registered lifecycle must have a completed handoff
inside the session, but its first recorded placement is not represented as
its first lifetime placement. Retirement counts come from the separate exact
handle-lifetime proof.

## Current workload results

The frozen specification is version 6. Six fresh instrumented boots and two
recorder-disabled control boots completed all three workloads. Each topology
has three consecutive valid instrumented boots. These executions belong to
the corrected clock candidate; superseded versions remain separate history.
The minimum effective host capacities observed across these runs were 12 CPUs.
SMP8 timing qualified. SMP24 supplies functional and scalability evidence;
its oversubscribed execution does not establish authoritative timing or fairness.
The table preserves each boot and provider as a separate population.

| CPUs / boot | Provider | Workload | Remote resumes | Resume median (ns) | Accounting samples | Accounting median (ns) | Empty median (ns) |
|---|---|---|---:|---:|---:|---:|---:|
| 8 / 1 | KVM_PVCLOCK | wake-churn | 63 | 3712 | 16717 | 201 | 122 |
| 8 / 1 | KVM_PVCLOCK | cpu-batch | 0 | N/A | 23695 | 184 | 144 |
| 8 / 1 | KVM_PVCLOCK | mixed-priority | 6 | 4061 | 23969 | 189 | 142 |
| 8 / 2 | KVM_PVCLOCK | wake-churn | 4 | 3538 | 15872 | 191 | 122 |
| 8 / 2 | KVM_PVCLOCK | cpu-batch | 0 | N/A | 23038 | 186 | 144 |
| 8 / 2 | KVM_PVCLOCK | mixed-priority | 19 | 7248 | 23027 | 178 | 138 |
| 8 / 3 | KVM_PVCLOCK | wake-churn | 28 | 11669 | 15843 | 190 | 122 |
| 8 / 3 | KVM_PVCLOCK | cpu-batch | 0 | N/A | 21004 | 188 | 143 |
| 8 / 3 | KVM_PVCLOCK | mixed-priority | 84 | 3643 | 23186 | 191 | 153 |
| 24 / 1 | HPET | wake-churn | 5836 | 108390 | 31961 | 51050 | 50860 |
| 24 / 1 | HPET | cpu-batch | 0 | N/A | 6429 | 53970 | 54530 |
| 24 / 1 | HPET | mixed-priority | 1234 | 180410 | 3230 | 51370 | 50840 |
| 24 / 2 | HPET | wake-churn | 5848 | 111800 | 29150 | 51060 | 50720 |
| 24 / 2 | HPET | cpu-batch | 0 | N/A | 8780 | 58340 | 58000 |
| 24 / 2 | HPET | mixed-priority | 1241 | 202380 | 2916 | 64810 | 64050 |
| 24 / 3 | HPET | wake-churn | 5571 | 106800 | 31810 | 50950 | 50710 |
| 24 / 3 | HPET | cpu-batch | 0 | N/A | 6577 | 54400 | 54590 |
| 24 / 3 | HPET | mixed-priority | 1256 | 149120 | 3569 | 54180 | 53940 |

CPU-only wake populations are inapplicable: their sample count is zero and
their latency quantiles are null. Nearest-rank quantiles retain their sample
counts; a small remote population gives little information about its tail.
Local and remote distributions, handoff and resume endpoints, minimum, p95,
p99, maximum, per-CPU coverage and raw identities remain in each workload proof.

| CPUs / boot | Workload | Periodic attempts | Rejected uncertain attempts | Accepted bracket median (ns) | Accepted bracket maximum (ns) |
|---|---|---:|---:|---:|---:|
| 8 / 1 | wake-churn | 16 | 0 | 56287 | 108888 |
| 8 / 1 | cpu-batch | 24 | 0 | 64699 | 82756 |
| 8 / 1 | mixed-priority | 24 | 0 | 67197 | 87308 |
| 8 / 2 | wake-churn | 17 | 0 | 60602 | 100016 |
| 8 / 2 | cpu-batch | 24 | 0 | 67232 | 76692 |
| 8 / 2 | mixed-priority | 24 | 0 | 60298 | 113797 |
| 8 / 3 | wake-churn | 16 | 0 | 55474 | 75474 |
| 8 / 3 | cpu-batch | 24 | 0 | 55383 | 81426 |
| 8 / 3 | mixed-priority | 24 | 0 | 59338 | 81730 |

These periodic reference brackets describe clock qualification acquisition
cost, separately from accounting and wake latency. Every attempt retains
its two raw points. An uncertain attempt never becomes an accepted rate
measurement; only a fresh pair satisfying the unchanged predicate can pass.
HPET-only sessions have no periodic KVM reference population. Bootstrap
and notified-resume acquisition are separate observations. No bracket
cost is subtracted from workload timings.

| CPUs / boot | Workload | Blocking completions | Nonzero ticket distance | Try successes / failures | Migrations | Migrations / second |
|---|---|---:|---:|---:|---:|---:|
| 8 / 1 | wake-churn | 8893 | 195 | 16717 / 230 | 150 | 70.812 |
| 8 / 1 | cpu-batch | 12116 | 94 | 23695 / 312 | 529 | 176.294 |
| 8 / 1 | mixed-priority | 12171 | 57 | 23969 / 123 | 596 | 197.929 |
| 8 / 2 | wake-churn | 9740 | 46 | 15872 / 1076 | 37 | 17.465 |
| 8 / 2 | cpu-batch | 12145 | 24 | 23038 / 968 | 450 | 149.954 |
| 8 / 2 | mixed-priority | 12241 | 112 | 23027 / 1060 | 548 | 182.007 |
| 8 / 3 | wake-churn | 9770 | 163 | 15843 / 1108 | 79 | 37.287 |
| 8 / 3 | cpu-batch | 12032 | 25 | 21004 / 3002 | 331 | 110.314 |
| 8 / 3 | mixed-priority | 12192 | 192 | 23186 / 901 | 699 | 232.158 |
| 24 / 1 | wake-churn | 140797 | 114065 | 31961 / 117436 | 4680 | 748.075 |
| 24 / 1 | cpu-batch | 36616 | 31564 | 6429 / 50149 | 57 | 18.983 |
| 24 / 1 | mixed-priority | 29787 | 27544 | 3230 / 46702 | 1175 | 387.350 |
| 24 / 2 | wake-churn | 141296 | 118195 | 29150 / 121383 | 5328 | 817.309 |
| 24 / 2 | cpu-batch | 42131 | 35962 | 8780 / 52667 | 85 | 28.320 |
| 24 / 2 | mixed-priority | 29719 | 27504 | 2916 / 47249 | 1196 | 392.844 |
| 24 / 3 | wake-churn | 141165 | 114279 | 31810 / 117742 | 4503 | 716.624 |
| 24 / 3 | cpu-batch | 36816 | 31885 | 6577 / 50399 | 76 | 25.320 |
| 24 / 3 | mixed-priority | 30068 | 27602 | 3569 / 46357 | 1189 | 391.772 |

Migration rates divide the exact registered-task transition count by the
recorded session interval. First observed placements, same-CPU resumptions
and retirement remain distinct. Lock attempts and completions include the
coherently drained writers; IRQ trylock failures are not blocking acquisitions.

| CPUs | Control provider | Workload | Workers retired | Observed operations | Observed operations / second |
|---|---|---|---:|---:|---:|
| 8 | KVM_PVCLOCK | wake-churn | 32 | 536870912 | 253403247.935 |
| 8 | KVM_PVCLOCK | cpu-batch | 4 | 6525542400 | 2174539751.480 |
| 8 | KVM_PVCLOCK | mixed-priority | 12 | 6421553152 | 2133793113.147 |
| 24 | HPET | wake-churn | 96 | 1610612736 | 258305258.870 |
| 24 | HPET | cpu-batch | 4 | 1521188864 | 506903199.054 |
| 24 | HPET | mixed-priority | 28 | 1574100992 | 520280425.321 |

The empty-bracket observations disclose the clock-reading component of
instrumented accounting intervals. They are never subtracted. In particular,
HPET reads can dominate this bracket. Recorder-disabled controls preserve
the workload geometry and exact worker lifecycle while internal metrics are
unavailable. One control per topology cannot separate recorder cost from
provider differences and run variation; throughput comparisons are descriptive.

The measurement ELF has SHA-256 `2fd580c4e3d38715c7d1b4893b5297a16a7049551f42f3429dd5222ccd5d4eaf`.

The control ELF has SHA-256 `23d2869bde3881f91d159544394d608403bcb86e3d63f5a8d5c4891ef7f9a516`.

The accepted build-input manifest has SHA-256
`9ee3cd351a2e78a96cc6f88460abcf14a34830b8eace41e12125cd0ef1e33d59`.

The same candidate set completed 39/39 ordinary functional boots, all
17 inherited native families and the required additional and fault roles.
The external review package contains their independently replayed results.
Executor status is `READY_FOR_QEMU_REVIEW`; maintainer approval is separate.
The new physical baseline remains `PENDING_PHYSICAL_CAPTURE`.
