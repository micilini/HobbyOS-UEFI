# CPU-local caller, writer and switch inventory

This inventory applies to the source accompanying the CPU-local preemption
review. The review evidence contains the exhaustive function/site list, source
digests and emitted instruction inventory. Counts are recomputed from that
source; the historical count of 46 is not an acceptance threshold.

## Identity lifetime

| Consumer | Stabilizing context and lifetime |
| --- | --- |
| LAPIC initialization, calibration, prepare, enable and disable | Existing non-switching boot/release context with IF clear. The header states this contract. The unused local `is_active` accessor requires a pinned caller. Explicit remote-slot snapshots retain their own atomic protocol. |
| LAPIC IRQ records, IRQ statistics and interrupt journal | Non-switching handler/epilogue with IF clear. The authorized scheduling point follows the final journal/EOI work; no journal pointer crosses it. |
| Clock and clocksource | Existing IRQ-save scope. The HPET path that temporarily restores IF keeps sampled values, then rechecks the current slot and read revision before reusing the old row, or selects a new row. It does not treat the old CPU as current after migration. Provider, epoch and qualification are unchanged. |
| Assertion observer | `assertion_test_wait_for_observer` masks IRQs before capturing CPU/task identity. The captured numbers describe that observation. |
| Concurrency recorder | `stamp`, activate and close have IRQ exclusion. Lock-begin runs after the actual spinlock's preemption disable. All local lock hooks finish before the final enable; snapshots are copies. |
| Scheduler initialization and runtime publication | Non-switching IF-clear boot. The scheduler pointer is attached to the actual bound CPU before activation. |
| Scheduler current-task, accounting and legacy pin APIs | Existing IRQ-save and validation scopes. The public legacy pin still promises IF=0 and exact restoration. |
| Scheduler identity rejection during panic | The cold failed-lookup branch observes panic publication and joins the existing secondary halt before serial or LAPIC access. Normal identity refusal during panic is not reported as an unknown CPU. Genuine unknown identity and missing pin still fail independently. |
| Runqueue selection and physical handoff | Scheduler lock, IF=0 and exactly one internal preemption reference. Slot, APIC, sequence, CPU pointer, task ownership and physical stack are checked. |
| Scheduler IRQ entry | Certified LAPIC epilogue, IF=0. Pending ticks are recorded even when an external reference forbids a switch. The CPU pointer is not used after a successful scheduling call. |
| Deferred scheduler entry | Explicit safe-boundary check, IF=0, zero external references and no exception/IRQ/partial handoff. On trylock failure no switch occurred, so the local miss record is still owned by that CPU. |
| Timers poll | Existing IRQ exclusion and explicit BSP ownership check. Timers are not moved into the new area. |
| CPU control snapshot | IF-clear local readback with independent architectural identity and GS-base validation before using GS. A copied diagnostic record may outlive that scope. |
| MMIO trace | The operation token already owns IRQ exclusion. Runtime uses GS; early boot/panic uses the independent architectural resolver. No trace token survives restoration. |
| Deferred TLB admission and CPU-request admission/send | Existing IRQ-save scopes. Admission observes the caller's external count before internal protocol locks. Each send iteration re-resolves its actual CPU; the immutable target set is not a current-CPU pointer. |
| CPU-request handler | Non-switching IPI/local-execution scope. Existing APIC, generation, operands and completion/ACK validation remain independent. |
| Null, protection and guard probes | Existing `scheduler_cpu_pin` scope. Exception fixups use independent architectural identity. Sample values copied for reporting are not live local pointers. |
| Stack retirement test | Legacy pin stabilizes the initial actor. After unpin, the copied slot selects an explicit target; it is not used as the current CPU. |
| Cache late-handler test | Instant slot value selects an explicit delayed target. No local-area pointer is retained. The late handler, timeout and quarantine remain separately tested. |
| Mapping benchmark | Existing IRQ-save sample boundaries. Recorded slot values identify the endpoints; they do not stabilize an interval outside their scope. |
| Lock test | Existing IRQ-save contention scope. |
| CPU-local migration and contention tests | Disable precedes the local pointer. Samples are copied before enable. Independent CPUID/MSR is a diagnostic oracle, not the runtime accessor. Destructive counter/base writes exist only in dedicated SELFTEST commands. |

`smp_current_cpu_slot_slow` remains a named independent LAPIC/slot implementation
with a declaration and definition, and zero call sites. The normal post-release
path does not invoke LAPIC, RDMSR, CPUID or a slot search. Before all CPUs publish
binding, `cpu_local_access_ready` validates the individual CPU independently;
an AP does not inherit readiness from a bound BSP.

Independent architectural lookups remain intentional in early BSP/AP setup,
control-policy validation, cache capability preparation, panic/exception fixups,
architectural SELFTEST and the latency observer's identity oracle. Mapping an
explicit APIC ID to a topology slot is also used by topology roundtrip tests.
These are classified separately from normal current-CPU access. Actual LAPIC
device operations and handoff/request ownership checks retain their APIC reads.

## GS writers and direct local instructions

| Writer | Ordering and restriction |
| --- | --- |
| `gdt_flush` selector load | Independent binding guard executes before LGDT or any selector mutation. Each CPU has its own bound state. A late call is terminally rejected. |
| AP trampoline selector loads | Unchanged 32-bit/64-bit transition before C entry and binding. Its WRMSRs target PAT, EFER and APIC_BASE, not either GS base. |
| `cpu_local_bind` | Single private active-GS WRMSR after final GDT/main root/identity/geometry validation, followed by independent base readback and local-load checks before bound publication. |
| Generic MSR writers | Both ordinary and fault-contained wrappers reject active and kernel GS-base MSRs before the write. The contained assembly label inherits this guard. |
| Architectural negative WRMSR | Existing unrelated-GP fixture and explicit invalid-MSR operand; not a GS writer. |
| `cmd_cpulocal` bad-base fixture | SELFTEST-only deliberate active-base corruption, followed by independent validation and software `INT 2` into the terminal vector-2 handler. This tests the handler with an untrusted base, not physical asynchronous NMI delivery. No production symbol or fixture command. |

Raw slot/self/APIC loads use offsets derived from `offsetof(cpu_local_t, ...)`.
The counter compare/exchange and restore hint use the same definition. The
sole `need_resched` authority is the CPU-area field; request, read and consume
use local GS operations. There is no duplicate legacy flag, SWAPGS, FSGSBASE,
user TLS, hotplug or task-owned GS base.

The emitted-code writer predicate also rejects alternate selector/base-writing
opcodes, including GS POP, LGS/LKGS and WRMSRNS. Dedicated static mutations are
kept separately from the original code-generation fixture receipts. GS-relative
memory stores are data accesses, not selector writes. These opcode controls have
no guest-execution or timing authority.

## Scheduling, blocking and transferred ownership

| Entry or boundary | Count and ownership |
| --- | --- |
| `schedule_impl_at` / `schedule` / `task_yield` | Reject an external count before selecting or mutating a task. The ordinary scheduler lock acquires one reference. No-switch releases it on the same CPU. |
| `scheduler_switch_locked` / `switch_context` | IF=0 and count exactly one. The lock/reference is transferred with the existing physical handoff, not with a suspended task's future CPU. |
| `scheduler_finish_switch` | Validate destination CPU/APIC/sequence/stack/owner, finish accounting/reaping state and release once. No zeroing, raw escape API or recursive scheduling at finish. First dispatch and idle use this protocol too. |
| `scheduler_wait_admit` | Capture caller eligibility and task ID/lifecycle before acquiring object/scheduler locks. External protection is rejected before blocking mutation. |
| `scheduler_prepare_block*` | Expected object-reference count is explicit. Acquires the scheduler reference under `object lock -> scheduler lock`; normal internal locks are not mistaken for external protection. |
| `scheduler_commit_block` | Caller has released the object lock; exactly the scheduler reference crosses the switch. On later return, the scheduler lock is reacquired on the actual current CPU. |
| `scheduler_abort_block` | Releases the held scheduler reference once; caller releases its object lock and restores its original IF. |
| Semaphore, timer and input waits | All use explicit admission before their internal locks; signal, timeout and cancellation preserve generation/tokens and cleanup. |
| xHCI command ownership | Existing semaphore serializes a command across its sleeping completion wait. Event/endpoint locks remain IRQ-save spinlocks. This fixes the concrete wait-under-spinlock reproducer found during integration. |
| Exit/cancellation/reaper | Existing task ownership and wait admission/switch boundaries apply. No future callback retains a `task_t *`; reaping still requires off-CPU, cleared queues and references. |
| Live timer laboratory progress | Ordinary preemptible shell-task context, outside locks. `schedule()` permits the unchanged BSP dispatcher and workers to progress. Only copied timer ID/generation values survive that call; no CPU-local pointer or timer-node pointer is retained. The strict quiet check is separate. |

`preempt_enable_no_resched` has only two non-test callers: public
`preempt_enable`, and `spin_unlock_irqrestore`. The latter finishes the real
release and local observation before decrement/restore. The IF-restore bridge
prevents migration until observer finalization and then invokes the ordinary
enable path. It neither adds a tick nor waits in a scheduler ticket queue.
An IF-clear final enable preserves the request until that safe restoration
boundary or a later certified IRQ boundary.

All exception handlers account for exception entry independently of GS.
Recoverable architectural/memory fixups pair the exit; terminal paths do not
schedule. NMI and panic identify the CPU without dereferencing an untrusted
base, and panic publication disables counter/normal-local consumers before
logging. IRQ-journal depth zero alone is never treated as proof of safe task
context.

## Uninstrumented IF restoration

`preempt_irq_restore_before` is called only by the uninstrumented `irq_restore`
and `enable_interrupts` branches, after caller-local work is complete. It ends
all local access before the scheduler can migrate the task and retains no CPU
pointer across that call. The instrumented branches keep the observer-specific
prepare/completion reference and do not call this helper. Hosted tests compile
the real branch bodies with only privileged IF delivery substituted.
