# Ticket field inventory

Baseline `282b4487c8e9dff793be4c7dcf152211bfe56dc7`. Locations in the table refer to that tree.
All new word observations are full-width atomic loads. A nonzero value
remains busy across an owner gap. A holder observation is necessary but
insufficient for a guard. Construction and retirement require separate
exclusive access to the object. Test-only models remain models.

| File and line | Field | Purpose and synchronization | Successor and transient rule | Control |
|---|---|---|---|---|
| `core/assert_selftest.c:425` | locked | Fault-time observation without scheduling | spinlock_occupied includes ownerless queue | Assertion and panic |
| `core/lock_validator.c:124` | locked, tickets | Reset after IRQ-masked graph registration | Verify idle word before writes and reject live generation | Live reinit fault |
| `core/panic.c:1258` | locked | Fault-time observation without scheduling | spinlock_occupied includes ownerless queue | Assertion and panic |
| `core/panic.c:1264` | locked | Fault-time observation without scheduling | spinlock_occupied includes ownerless queue | Assertion and panic |
| `core/scheduler_registry_test.c:181` | tickets | Waiter under the held lock and contender handshake | spinlock_waiter_present requires owner and another admission | CPU-local contention and registry ticks |
| `core/scheduler_runqueue.c:48` | locked | Exclude active state during exclusive lifetime change | spinlock_quiescent and instance guards reject all transients | Runqueue and task lifecycle |
| `core/scheduler_runqueue.c:49` | tickets | Exclude active state during exclusive lifetime change | spinlock_quiescent and instance guards reject all transients | Runqueue and task lifecycle |
| `core/scheduler_runqueue.c:70` | locked | Holder under IF-clear pin and lease or selection scope | spinlock_owned plus holder identity, never pending alone | Selection and arrival |
| `core/spinlock.c:143` | locked | Exclusive initialization | Require zero before reset on reuse | Initialization and retirement |
| `core/spinlock.c:144` | tickets | Exclusive initialization | Require zero before reset on reuse | Initialization and retirement |
| `core/spinlock.c:161` | tickets | Try observation and acquire CAS | Reject any nonzero word, fold mirror into acquire | Busy and racing try |
| `core/spinlock.c:175` | tickets | Try observation and acquire CAS | Reject any nonzero word, fold mirror into acquire | Busy and racing try |
| `core/spinlock.c:188` | locked | Try observation and acquire CAS | Reject any nonzero word, fold mirror into acquire | Busy and racing try |
| `core/spinlock.c:211` | tickets | FIFO admission, acquire and owned publication | Zero CAS or ordered issue, local promotion and full-word claim | Pending, link gap, visibility and order |
| `core/spinlock.c:224` | tickets | FIFO admission, acquire and owned publication | Zero CAS or ordered issue, local promotion and full-word claim | Pending, link gap, visibility and order |
| `core/spinlock.c:229` | locked | FIFO admission, acquire and owned publication | Zero CAS or ordered issue, local promotion and full-word claim | Pending, link gap, visibility and order |
| `core/spinlock.c:246` | locked | Release publication before unpin | Bounded zero CAS or subtraction preserving arrivals | Release race and codegen |
| `core/spinlock.c:252` | tickets | Release publication before unpin | Bounded zero CAS or subtraction preserving arrivals | Release race and codegen |
| `core/task_state.c:53` | tickets | Exclude active state during exclusive lifetime change | spinlock_quiescent and instance guards reject all transients | Runqueue and task lifecycle |
| `core/task_state.c:55` | locked | Exclude active state during exclusive lifetime change | spinlock_quiescent and instance guards reject all transients | Runqueue and task lifecycle |
| `core/task_state.c:110` | locked | Holder under IF-clear pin and lease or selection scope | spinlock_owned plus holder identity, never pending alone | Selection and arrival |
| `core/task_state.c:124` | locked | Holder under IF-clear pin and lease or selection scope | spinlock_owned plus holder identity, never pending alone | Selection and arrival |
| `core/task_state.c:192` | locked | Holder under IF-clear pin and lease or selection scope | spinlock_owned plus holder identity, never pending alone | Selection and arrival |
| `shell/commands/cmd_cpulocal.c:597` | tickets | Waiter under the held lock and contender handshake | spinlock_waiter_present requires owner and another admission | CPU-local contention and registry ticks |
| `shell/commands/cmd_cpulocal.c:599` | tickets | Waiter under the held lock and contender handshake | spinlock_waiter_present requires owner and another admission | CPU-local contention and registry ticks |
| `shell/commands/cmd_lockdiag.c:32` | locked, locked | Fixture ownership at diagnostic cut | spinlock_owned excludes unowned reservations | Validator faults |
| `shell/commands/cmd_locktest.c:156` | locked | Exclusive BSS or joined workers | spinlock_quiescent rejects residual reservations | Lock progress |
| `shell/commands/cmd_locktest.c:157` | tickets | Exclusive BSS or joined workers | spinlock_quiescent rejects residual reservations | Lock progress |
| `shell/commands/cmd_locktest.c:169` | tickets | Compare failed try while held | spinlock_state compares all bits | Try no change |
| `shell/commands/cmd_locktest.c:172` | tickets | Compare failed try while held | spinlock_state compares all bits | Try no change |
| `shell/commands/cmd_locktest.c:271` | locked | Exclusive BSS or joined workers | spinlock_quiescent rejects residual reservations | Lock progress |
| `shell/commands/cmd_locktest.c:272` | tickets | Exclusive BSS or joined workers | spinlock_quiescent rejects residual reservations | Lock progress |
| `shell/commands/cmd_locktest.c:274` | tickets | Exclusive BSS or joined workers | spinlock_quiescent rejects residual reservations | Lock progress |
| `shell/commands/cmd_synctest.c:2439` | tickets | Timer backlog tokens under fixture lifetime | Keep active timer records unchanged | Backlog |
| `shell/commands/cmd_synctest.c:2479` | tickets | Timer backlog tokens under fixture lifetime | Keep active timer records unchanged | Backlog |
| `shell/commands/cmd_synctest.c:2507` | tickets | Timer backlog tokens under fixture lifetime | Keep active timer records unchanged | Backlog |
| `shell/commands/cmd_synctest.c:2536` | tickets | Timer backlog tokens under fixture lifetime | Keep active timer records unchanged | Backlog |
| `shell/commands/cmd_synctest.c:2611` | tickets | Timer backlog tokens under fixture lifetime | Keep active timer records unchanged | Backlog |

## Hosted and source dependencies

These locations include source strings and model fields. The reference
retains ticket-specific checks. Active integration tests use real queued
locks or explicit model states, with acquisition events for observations
that must survive a complete lock and unlock cycle.

| Source | Old lines | Obligation |
|---|---|---|
| `scripts/bootstrap-pmm-host.c` | 25 | Explicit exclusion or IRQ model |
| `scripts/device-dma-host.c` | 30, 34 | Explicit exclusion or IRQ model |
| `scripts/device-origin-host.c` | 45, 46 | Explicit exclusion or IRQ model |
| `scripts/direct-map-transition-host.c` | 10, 12, 38 | Explicit exclusion or IRQ model |
| `scripts/lock-progress-host.c` | 69, 73, 74, 75, 80, 87, 88, 95, 97 | Ticket publication, wrap and release reference |
| `scripts/lock-validator-codegen.py` | 33 | Boundary and code generation mutations |
| `scripts/lock_progress_dependency.py` | 207, 209, 210 | Ticket publication, wrap and release reference |
| `scripts/per-cpu-host.py` | 55 | Boundary and code generation mutations |
| `scripts/per-cpu-runqueue-accounting-host.c` | 70, 73, 79, 82, 94, 99, 181, 186 | Task, transfer or queue ownership and isolation |
| `scripts/per-cpu-runqueue-host.c` | 113 | Task, transfer or queue ownership and isolation |
| `scripts/per-cpu-runqueue-scheduler-host.c` | 249, 594, 667, 669, 748, 756, 852 | Task, transfer or queue ownership and isolation |
| `scripts/per-cpu-runqueue-stack-host.c` | 99, 101, 103, 108, 109, 110, 114, 117, 124, 128, 130, 140, 141, 143, 147, 148, 152, 159, 165, 171, 177, 182, 195, 203, 219, 253, 254, 261, 270, 275, 278, 309, 310, 311, 315, 316, 320, 325, 383, 418, 442 | Task, transfer or queue ownership and isolation |
| `scripts/physical-pmm-host.c` | 16, 18, 22, 23, 48 | Explicit exclusion or IRQ model |
| `scripts/pmem-integrity-host.c` | 14, 17, 22, 23, 31 | Explicit exclusion or IRQ model |
| `scripts/pmm-observation-host.c` | 15, 17, 22, 23, 51 | Explicit exclusion or IRQ model |
| `scripts/pmm-observation-thread-host.c` | 18, 19, 23, 25 | Explicit exclusion or IRQ model |
| `scripts/remote-wake-host.c` | 229, 235 | Task, transfer or queue ownership and isolation |
| `scripts/request-clock-host.c` | 13 | Explicit exclusion or IRQ model |
| `scripts/request-pvclock-host.c` | 18 | Explicit exclusion or IRQ model |
| `scripts/scheduler-accounting-integration-host.c` | 53, 56, 62, 65, 77, 82, 148, 153 | Task, transfer or queue ownership and isolation |
| `scripts/spinlock-release-host.c` | 42, 44, 49, 54, 56, 58, 62, 63, 115, 129 | Ticket publication, wrap and release reference |
| `scripts/stack-runtime-host.c` | 36, 38 | Explicit exclusion or IRQ model |
| `scripts/stack-scheduler-host.c` | 59, 61, 63, 68, 69, 70, 74, 77, 84, 88, 90, 100, 101, 103, 107, 108, 112, 119, 125, 131, 137, 142, 155, 163, 179, 213, 214, 221, 230, 235, 238, 285, 320, 344 | Task, transfer or queue ownership and isolation |
| `scripts/task-lifecycle-host.c` | 90 | Task, transfer or queue ownership and isolation |
| `scripts/task-observation-cut-scheduler-host.c` | 19 | Task, transfer or queue ownership and isolation |
| `scripts/task-state-lock-host.c` | 165, 168, 170 | Task, transfer or queue ownership and isolation |
| `scripts/task-state-locks-host.py` | 142 | Boundary and code generation mutations |
| `scripts/task-state-scheduler-host.c` | 97, 303, 424 | Task, transfer or queue ownership and isolation |
| `scripts/tests/per_cpu_preemption_test.c` | 46, 92, 116, 183, 189, 291, 292 | Boundary and code generation mutations |
| `scripts/usb-control-host.c` | 22, 24 | Explicit exclusion or IRQ model |
| `scripts/usb-enumeration-host.c` | 36, 37, 47 | Explicit exclusion or IRQ model |
| `scripts/usb-hotplug-host.c` | 11, 12, 13, 16, 18, 20, 22, 23 | Explicit exclusion or IRQ model |
| `scripts/usb-hub-ownership-host.c` | 9, 10 | Explicit exclusion or IRQ model |
