# Reproducible concurrency workloads

The executable contract is `scripts/concurrency-workload-spec.json`. Its version,
implementation hashes and build-input identity are frozen before formal runs.
All commands require SELFTEST. Set `CONCURRENCY_MEASURE=1` for the recorder, or
leave it absent/zero for the matched control. Both workload roles also require
`CONCURRENCY_WAKE_BATCHES=32`. Production rejects the command.

Both the standalone command and the internal measurement plan reserve
65,536 account entries per online CPU before admitting a writer. The kernel
obtains one contiguous region per participant. A failed allocation or RAM
translation unwinds every region prepared so far. Aborting a prepared
session or releasing a frozen snapshot after the last writer leaves returns
the frames. The compiled CPU limit only sizes the descriptors. This keeps
the recording window unchanged when a kernel supports 2048 CPU slots.

Run these commands in this order on each fresh boot:

```text
concurrency wake-churn
concurrency cpu-batch
concurrency mixed-priority
```

| Workload | Workers | Work and waits | Required coverage |
|---|---|---|---|
| `wake-churn` | Four NORMAL workers per discovered CPU | 2,048 batches and 64 sleeps per worker; sleep is `1 + index % 4` ms | Successful wakes, remote resumption, actual migration and scheduler-lock contention |
| `cpu-batch` | `min(cpus, 4)` NORMAL workers | A 3,000-ms window, no deliberate waits | Sustained deterministic CPU work and IRQ accounting; migration is observed without a minimum |
| `mixed-priority` | `min(cpus, 4)` NORMAL and `cpus` INTERACTIVE workers | A 3,000-ms window; INTERACTIVE workers sleep `5 + index % 4` ms after each batch | Progress in both cohorts, real wakes and the existing queue-selection invariant |

Each batch contains 8,192 unsigned xorshift64 transformations, with shifts
left 13, right 7 and left 17. The initial value is
`0x6a09e667f3bcc909 + worker_index`. One warmup batch precedes the start barrier.
The verifier independently computes each final checksum, including warmup,
using exact binary exponentiation of the linear transform. Counter agreement
alone cannot satisfy this check.

Workers block on the existing semaphore. The controller observes every
published handle blocked and off-CPU before registering the measured cohort
and releasing the barrier. There is no affinity, forced dispatch or added IPI.
CPU-participation checks occur between batches. CPU and mixed workers also
check time and cancellation there; wake workers check cancellation before
each group of 32 batches. The fixed-work population has exactly 16,777,216
measured operations per worker.
Fixed-window totals are observed results and have no throughput threshold.

The capacity is 128 workers for the existing maximum of 32 CPU slots. Barrier,
completion and retirement each have a separate 30,000-ms bound. The framed
transport retains its 180,000-ms command limit, including serial export.
Timeouts are not extended after failures. Cleanup must execute once; three
stable exact-handle absence samples with `free_inflight == 0` establish
retirement. Failed drain leaves contexts unavailable for reuse.

The QEMU runner uses three fresh measurement boots on KVM SMP8 and three on
KVM SMP24. Each boot executes the full ordered command set. One additional
recorder-disabled boot per environment uses the same geometry. Samples from
different specification versions are never pooled. Whole-workload elapsed
times and operation totals disclose observation effects; empty clock brackets
are retained separately and are never subtracted from measured intervals.

Schema 3 also retains admitted periodic KVM reference groups, including every
uncertain acquisition rejected before a fresh valid pair. This observation
does not change worker geometry, work units, windows, lifecycle budgets or
transport timeouts. Sustained KVM sessions require periodic reference coverage
for every discovered CPU. HPET sessions report that KVM-specific population
as not applicable. Reference notification events exclude timing authority for
that run while preserving its functional evidence.

## Later physical capture

The new physical baseline remains `PENDING_PHYSICAL_CAPTURE`. The review
package retains the concrete initial measurement image/ELF, the matching
ordinary production candidate, all five extracted payloads, source identity,
toolchain receipts and the workload contract. Use those retained bytes at the
maintainer's final hardware closure. Rebuilding a future scheduler with a
feature disabled does not reconstruct this initial baseline.

Capture the complete serial stream from before boot through final command
completion. The existing UART setup is 115200 baud, 8 data bits, no parity and
one stop bit. Record the physical configuration, firmware, discovered CPUs,
candidate ID, image and five payload hashes, serial adapter/settings, capture
start/end and any interruptions. Keep the original logfile unchanged. The
SELFTEST shell uses keyboard input; serial output capture is not a serial
command-input channel.

After runtime readiness, enter the checked frames below through the normal
shell input path. Wait for each matching `END ... status=0` before the next.
Use three fresh boots with the same physical configuration and ordered work.

```text
tasktest exec 1 08769e6e concurrency wake-churn
tasktest exec 2 05726ff5 concurrency cpu-batch
tasktest exec 3 414340d7 concurrency mixed-priority
```

Replay an actual saved logfile with the discovered CPU count:

```sh
python3 -B scripts/verify-concurrency-baseline.py physical-serial.log --capture --cpus 24 --wake-batches 32
```

The example CPU count is an argument to replace with the captured topology.
The replay checks frame order/checksums/status, worker and event identities,
deterministic work, complete populations and the boot-selected clock domain.
It returns `SERIAL_CONSISTENCY_VERIFIED`, not hardware authentication. A valid
physical result also requires the maintainer's candidate/configuration
receipt, qualified clock endpoints, no missing records and the defining
workload coverage. Keep nanosecond results null with a reason when those
conditions do not hold. Historical physical smoke logs do not fill this row.

The frozen overlap geometry uses `CONCURRENCY_WAKE_BATCHES=32` in both
measurement and recorder-disabled workload builds. It performs 32 arithmetic
batches before each of the 64 sleeps, or 16,777,216 operations per worker.
Ordinary functional SELFTEST retains the default value of 1; it is a separate
build role and does not supply the matched workload control. Both values are
checked by the build, and 32 requires SELFTEST. The longer finite work retains
runnable overlap without affinity, extra interrupts or scheduler changes.
The earlier short-work specification had a complete boot with no remote wakes;
that attempt remains inconclusive and is not pooled with this specification.
