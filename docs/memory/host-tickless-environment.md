# Temporary host environment for observer measurements

The preparation below is historical. On 2026-10-15 the owner restarted into
the one-time entry, its masks were verified, and four explicit placement
diagnostics were completed. Three observer refusals remain, despite complete
host trace coverage in the instrumented runs. See
[the measurement record](host-tickless-measurements.md) for the current state,
new predicates, preserved failures and exact limits. No additional restart was
executed, and the one-time GRUB selection has been consumed.

The owner authorized a bounded, reversible host environment experiment after
the rejected return probe acquired a demonstrated local-timer VM exit. This
extends the earlier host-instrumentation-only permission for this experiment.
It does not authorize guest changes, another roadmap implementation, relaxed
observer allowances, a functional retry with fewer CPUs, or unbounded samples.

## Prepared configuration

The current host is Ubuntu 7.0.0-28-generic, source package
linux-hwe-7.0 7.0.0-28.28~24.04.1. Its configuration enables NO_HZ_FULL,
CPU_ISOLATION and RCU_NOCB_CPU, but the current boot has empty `nohz_full` and
`isolated` masks. The exact source parses `nohz_full=` through an `__init`
housekeeping path and initializes the full-tick mask during boot. A runtime
cpuset partition does not activate that path.

The optional GRUB entry retains the existing Ubuntu kernel, initrd, root UUID
and ordinary arguments, adding only:

```text
nohz_full=4-11 isolcpus=domain,managed_irq,4-11 irqaffinity=0-3
```

The twelve host CPUs stay online. CPUs 4–11 are eight distinct cores without
SMT siblings; CPUs 0–3 retain housekeeping. The guest remains Q35/KVM, eight
vCPUs, one socket/eight cores/one thread, host CPUID, and 2 GiB. The selected
source also routes unbound workqueues and RCU housekeeping away from these
CPUs. Managed IRQ isolation is best effort and needs actual delivery evidence.

`/boot/grub/custom.cfg` was absent and is now a task-owned optional entry.
The generated GRUB configuration already sources that file. No `update-grub`,
kernel installation, default-menu change or GRUB environment write was needed.
The new entry is **installed but unarmed**. No reboot has occurred.

The external work directory is
`backups/host-tickless-environment-work-20261015T204915Z/`. It contains original
boot-file hashes, kernel/initrd dependencies, exact source reconstruction,
the prepared entry, ownership receipt and `manage-boot.py`. The latter can
verify, arm once, cancel that owned pending selection, or remove only the
unchanged owned entry. It never invokes reboot. It refuses conflicting pending
entries and dependency changes. The installed GRUB header clears `next_entry`
before booting; the underlying environment is a plain ext filesystem without
LVM or diskfilter. Normal Ubuntu remains entry zero. Actual bootloader execution
and the new host masks still require live verification after restart.

## Authority and remaining work

`host_tickless_boot.py` renders and checks this narrow configuration without
writing the host. Its real current-boot check returns `REBOOT_REQUIRED` with
exit status 2. A matching future snapshot yields only
`BOOT_CONFIGURATION_MATCHES`; it never admits a VM or qualifies timing.
Its separate assignment predicate checks raw QMP replies, eight unique vCPU
TIDs, per-thread lifetime consistency, distinct selected CPUs, support-thread
placement, topology, cgroup ancestry and shared quota. Synthetic placements
derived from a preserved snapshot do not represent an executed VM. Point
observations do not prove uninterrupted residence.

The existing default-placement timing predicate is unchanged. A placed run
must be explicitly represented and integrated as an experimental profile,
with actual QMP placement and before/after capacity evidence, before consuming
a new guest population. It must not be relabeled as default placement or made
acceptable by rewriting captured affinities. No new VM slots have been opened
or consumed in this preparation. The later finite plan must freeze its actual
placement adapter, candidate, workload, collection limits and trace inputs
before launch. The previous four return-boundary slots remain closed.

The new hypothesis is that adaptive ticks plus separation of housekeeping
reduce timer interference in the unchanged observer. LOCAL_TIMER_VECTOR alone
does not distinguish the scheduler tick from every other local timer callback.
Guest virtual timers and other host interrupt sources may remain. Any causal
claim still requires the actual timer/KVM events and the established clock and
identity bridge. A decrease in interference is not automatically a qualified
comparison, and no residual is subtracted from an official measurement.

The preparation fixtures passed four positives and twenty-five negatives;
assignment fixtures passed one positive and fifteen negatives. They reject
wrong masks, missing housekeeping, CPU reduction, changed kernels/topology,
unsafe boot inputs, shared vCPU cores, wrong QMP identities, reused TIDs and
insufficient shared quota. The real GRUB syntax check passed. These are offline
preparation checks, with zero new boots and no claim of measured improvement.

Runtime remains ee56ce1be0413dacae5b76ddb71d92763c073c08 with unchanged C/build
inputs. The 39 ordinary boots, seventeen families, production, quarantine and
historical timing failures retain their identities. Product status is still
`BLOCKED_TIMING_AUTHORITY / INCOMPLETE_QUALIFIED_SERIES`; approved progress is
1/13 and physical capture remains with the maintainer. The immediate operational
boundary is scheduling the host restart, which interrupts the owner's desktop.

## Restart preservation

All 38,950 entries in thirteen task-owned RAM roots were extracted and verified
against their original contents and metadata before restart preparation ended.
The 2,207,357,237 logical bytes are retained in the work directory's local
`volatile-artifacts.tar.xz`; the original RAM trees remain in place.

The existing native `validation_retention` protocol also compacted 310 inactive
historical text inputs, representing 4,720,688,018 bytes, into 291 verified gzip
payloads totaling 147,468,884 bytes. Every reconstruction was consumed before
retiring the expanded representation. The index records original paths, hashes,
modes, timestamps, replacement identities, consumer results and native journals.
Use the external `materialize-history.py` before reusing an affected path. A real
186,009,487-byte unprivileged materialization passed and refused an overwrite.
No candidate, previous ZIP or original outcome was deleted or relabeled.
The 39 storage batches are zero new boots. About 4.9 GB was available afterward;
the collection admission must still check available space at launch time.

References: [Linux adaptive ticks](https://docs.kernel.org/timers/no_hz.html)
and [kernel parameters](https://docs.kernel.org/admin-guide/kernel-parameters.html).
The delivery contains the version-specific source used here; current web
documentation is not treated as proof that this host has already applied it.
