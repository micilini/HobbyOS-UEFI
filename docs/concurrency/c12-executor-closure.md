# C12 — executor closure, 2026-12-28

Status: **PASS_TOTAL_EXECUTOR_C12**. All executor gates and the final delivery
passed. Formal progress remains **12/13 pending maintainer acceptance**.
This receipt does not start SRAT/NUMA or supply the maintainer's decision.

## Collected scope

- Thirteen physical roles on the i9-12900K, with all 24 logical CPUs: three
  C3/Current pairs, three Prebalance/Postbalance pairs and final Production.
- Twelve correlated physical R1 returns to the identified SanDisk GRUB.
- Local keyboard input in Current and final Production. Production's `mem`
  integrity checks and complete 24-row `cpu` response passed the full reader.
- Five retained SMP24/KVM roles and four R1 returns collected in the i9 Linux
  campaign, replayed again from the final package.
- Prior H2, full SELFTEST, production and qualified IRQ evidence replayed with
  their own source identities. These are not new executions of the final image.
- Numeric tables: 36 workloads, 1458 lock-class rows, 864 CPU rows and 18
  before/after comparisons. Offline reproduction produced identical tables.

Captures and service closed with no failure or cleanup errors. The i9 remains
in Production. The SanDisk retains five identified entries and an indefinite
menu wait; select Production for a future normal boot.

## Delivery

All delivery files are under the ignored directory:

`backups/c12-i9-12900k/040-lock-reconciliation-20261228/delivery-20261228T211401Z`

Archive: `HobbyOS-C12-evidencias-completas.zip`, **423616005 bytes**.

SHA-256:
`ca7df2c8b2916c0f747ed3d2332ebc12cdb71da5502d64c4ef4756bc35990e45`.

CRC passed. A new extraction passed `PASS_COMPLETE_EXTRACTED_C12_REPLAY` with
the original project unreadable under Landlock, including child processes.
This is filesystem confinement, not network or namespace isolation. The two
refused namespace preflights remain separately recorded. The replay opens no
serial endpoint, SSH connection or VM and supplies no new hardware execution.

The report, checksum, final verification receipt, comparison CSVs and replay
instructions accompany the archive. `delivery-isolated01/replay/result.json`
records the full extraction result; its SHA-256 is
`9ea8f4cc77f76be6c0e872eccb3ba389d6c15672b2d0e57360aa80dfdeff36c6`.

After extracting the ZIP, run:

```sh
python3 -B replay.py --output /a/new/path/outside/the/extracted/package
```

## Source identities and retained history

| Role | Runtime source ID |
|---|---|
| C3 adapted | `cbb68a62f6a4877e` |
| Current / Production | `2f8250f144642c1a` |
| Prebalance adapted | `eb230ce3b76bfce2` |
| Postbalance adapted | `cb70096e2ef0a5a0` |

The actual frozen continuation collector is commit
`2ee390176401ca99153266b46019c2664d46797e`. The separately frozen production
output guard is `3814a2e082b991158e122109bc42f6451476a231`.
The package's host-source documentation checkpoint is
`3581e5ef4be29a95c963257fefcfe026b11a0033`; this later closure document receives
no new kernel execution credit. The final guard paused only the host supervisor
while picocom captured all CPU rows. No firmware, kernel, workload or installed
image changed during that correction.

The archive retains the owner-requested pause, power interruption and original
reader refusals. Interrupted captures receive no credit. The third whole-system
pair includes recovery after power loss and is not an uninterrupted observation.
The source-qualified task-state policy keeps the extra 85-ns publication outside
the inner lock window. Legacy readers retain their default refusal.

## Interpretation and acceptance limits

Functional and evidence completion does not establish improvement in every
performance metric. Current's wake-churn elapsed time was about 780–800 ms,
versus 6237–6240 ms in adapted C3. However, its remote-wake-to-execution p99
was about 13.7–18.7 ms, versus 0.083–2.028 ms in those C3 observations. The
report preserves each pair separately; no universal latency gain is claimed.
The balance-only pairs also have mixed outcomes across workloads.

The qualified IRQ proof covers 264 cells. Of those, 254 exceeded 50 microseconds;
the maximum was 3242366 ns. The maintainer waived that performance threshold,
not qualification or coverage. Those exceedances remain in the report.

The historical references are explicitly authorized adaptations, not the exact
old binaries. HPET lock-duration sampling uses divisor 64 and TSC uses divisor
1; their totals and maxima are not equivalent populations. Missing lock samples
are not zero cost. Lock-duration percentiles are unavailable. Batch endpoints
are completed-work observations rather than continuous CPU residency. The
50–56-degree gate describes preboot conditioning only. No Linux performance
parity or statistically guaranteed speedup follows from three observed pairs.
