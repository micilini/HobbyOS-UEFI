# HobbyOS 0.4 — x86-64 Monolithic Kernel

> 🚧 **Active development**

HobbyOS is an original operating system written from scratch in C and x86-64
assembly. A custom UEFI bootloader starts a preemptive SMP kernel with an
interactive command line. The kernel, drivers and shell currently share
Ring 0 and one address space.

The [SMP and NUMA validation](docs/concurrency/c16-executor-closure.md)
is complete. On an Intel Core i9-12900K, HobbyOS brought up 24 logical CPUs
across 16 cores. The firmware exposed no SRAT or SLIT, so the kernel used
one compatibility node. QEMU covered configurations with up to four NUMA
nodes. Physical multi-node performance remains unmeasured.

If you are looking for the old/stable version (Bootloader/UEFI only), please visit the **[UEFI-Version Branch](https://github.com/micilini/HobbyOS-UEFI/tree/UEFI-Version)**.

---

## 🗺️ Development Status

### ✅ Implemented

#### Bootloader
* Custom UEFI Loader with BootInfo protocol, memory map, framebuffer, font, logo, and serial port discovery.

#### Core Architecture
* **GDT** — Global Descriptor Table (flat 64-bit segments, per-CPU TSS).
* **IDT** — Interrupt gates are installed for exception vectors 0–31; NMI,
  double fault, and machine check use IST stacks. These entries provide
  terminal diagnostics, not universal recovery from arbitrary corruption.
* **Kernel Panic** — An SMP owner/reentry protocol emits bounded emergency
  diagnostics directly to serial, including the available interrupt frame,
  `#PF` bits, CR3, and a best-effort MMIO trace. Countdown and
  halt/restart/shutdown attempts have finite budgets and documented fallbacks;
  an unavailable UART cannot delay the terminal action. The framebuffer may
  retain its previous contents. Physical validation of these terminal paths is
  deferred to final closure.
* **ACPI** — RSDP/XSDT/RSDT table parsing, ACPI mode enable via SMI_CMD, FADT, and S5 sleep type extraction for clean shutdown.
* **Watchdog Disable** — Intel TCO, ACPI WDAT, WDDT, and WDRT watchdog timers are detected and disabled at boot to prevent unwanted reboots.
* **Freestanding C contract** — Kernel C builds explicitly disable strict
  aliasing assumptions, compiler stack-protector runtime dependencies, and
  deletion of null-pointer checks. The common profile also enables
  `-Wextra`, `-Wundef`, `-Wmissing-prototypes`, `-Wvla`, the 2048-byte frame
  warning and `-Werror`; `graphics.c` alone retains the documented
  protected-file exception for two legacy prototypes. Debug, selftest and
  production kernel objects use the common `-O2` profile; the libc memory
  implementation alone disables loop-pattern recognition so GCC cannot turn
  its own byte loops into recursive libc calls.

#### Interrupt Controller & Timers
* **Safe controller acquisition** — Legacy PIC quarantine, bounded MADT parsing
  with PCAT/ISO metadata, all-IOAPIC GSI registries, masked route preparation,
  neutral LAPIC LVT state, and deliberate enter/return probes before release.
* **Local APIC** — Per-CPU 1000 us timer calibration with bounded,
  HPET-bracketed counter samples, masked preparation, coordinated activation,
  EOI, IPI support, and broadcast halt for panic.
* **I/O APIC** — Multi-controller routing by GSI range with firmware entries
  masked before known routes are installed; the HPET Timer0 route stays absent
  or masked.
* **Clock sources and timers** — The tested i9 used a [qualified native TSC](docs/concurrency/native-tsc-timekeeping.md).
  Supported guests can use KVM pvclock. HPET provides a reference and fallback.
  Each ready CPU services its [own software timers](docs/concurrency/per-cpu-timers.md)
  on a 1 ms LAPIC tick. The bootstrap CPU maintains global time and deferred services.

#### Memory Management
* **PMM** — Physical Memory Manager with separate allocation/reservation
  bitmaps, word-at-a-time first-fit searches, contiguous frame allocation and
  explicit rejection of invalid frees and coherent full-bitmap observations.
* **VMM** — 4-Level Paging (PML4 → PDPT → PD → PT), a verified direct RAM map,
  checked physical address domains and owned device mappings. The main root's
  lower half is empty. Linked code is read-only/executable; its direct alias
  is read-only/non-executable; immutable data is read-only and mutable data is
  writable/non-executable. CPUs without NX retain read-only mappings and
  guards, with execution protection explicitly unavailable.
* **Stack protection** — Task/BSP/AP stacks have 16-KiB payloads; IST stacks
  have 32-KiB payloads. Unmapped 4-KiB guards, task canaries, ownership checks
  and safe retirement protect their lifetime.
* **Memory coherence** — Cross-CPU invalidation completes before mapping or
  backing reuse. Failed or uncertain completion quarantines storage; the
  elapsed-time request deadline remains one second.
* **Heap** — Dynamic kernel allocator (`kmalloc`/`kfree`/`kmalloc_aligned`)
  with a 32MB initial pool, PMM-backed expansion, checked size arithmetic and
  locked provenance validation for frees. Expansion prepares private storage
  before a locked first-fit recheck and publication.
* **[Per-CPU allocators](docs/concurrency/per-cpu-allocators.md)** — Local frame and
  object caches track ownership and return memory under pressure.
  [NUMA allocation](docs/concurrency/numa-allocation.md) prefers eligible local
  pages and uses firmware distances for fallback. Contiguous and constrained
  requests retain their global allocation rules.

#### SMP (Symmetric Multiprocessing)
* **[CPU and RAM capacity](docs/concurrency/cpu-memory-capacity.md)** — The default
  kernel admits one to 2048 logical CPUs using firmware discovery. The PMM
  tracks EFI RAM separately from the address span and holes. The initial
  4 GiB mapping window also works with smaller memory configurations.
* **AP Bootstrap** — Real-mode trampoline (`trampoline.S`) boots Application
  Processors via INIT-SIPI-SIPI; the final handoff clears DF and provides a
  SysV-aligned stack before entering C.
* **Topology Discovery** — MADT-based CPU enumeration, per-CPU structures, BSP APIC ID detection (works when BSP ≠ APIC ID 0).
* **Per-CPU State** — Each CPU has its own GDT, TSS, IDT, stack, idle task, and `need_resched` flag indexed by dense logical slot. The APIC ID identifies the physical destination.

#### Scheduler & Multitasking
* **[Topology-aware scheduling](docs/concurrency/numa-scheduler.md)** — Placement
  respects affinity, CPU readiness and cache topology. Private-stack memory
  proximity breaks ties between otherwise equivalent CPUs.
* **[Per-CPU run queues](docs/concurrency/per-cpu-runqueue.md)** — Each CPU owns
  its queue. [Remote wakeups](docs/concurrency/remote-wake.md), reschedule
  interrupts and [load balancing](docs/concurrency/load-balancing.md)
  coordinate work across CPUs.
* **Preemptive Scheduler** — Timer IRQ-driven preemption with quantum accounting (no voluntary yield required).
* **Priority Classes** — Two-queue design: `INTERACTIVE` (5ms quantum, always scheduled first) and `NORMAL` (20ms quantum). Interactive tasks take priority at safe scheduling points.
* **Context Switching** — Full register save/restore in assembly (`switch.S`), per-task kernel stacks, cooperative (`schedule_voluntary`) and preemptive paths.
* **Thread Lifecycle** — `thread_create`, `thread_create_with_class`, `thread_block`, `thread_wake`, `thread_exit` (ZOMBIE state), and `thread_wrapper` in assembly for clean return.
* **Synchronization** — [Queued spinlocks](docs/concurrency/queued-spinlock.md),
  semaphores and intrusive wait queues protect shared state. The task registry
  uses [non-preemptible RCU](docs/concurrency/rcu.md) for read-side access.
* **DPC (Deferred Procedure Call)** — Lock-free MPSC queue with dedicated interactive worker thread for bottom-half processing (used by xHCI).
* **TASKMAN V1** — Paginated `ps`, cooperative `kill`, modal
  `taskman`, development-only `taskdiag`, hardened task identity/lifecycle/reaper,
  windowed CPU accounting, and generation-bound snapshots.
* **Lifecycle & Test Hardening** — Exactly-once cleanup/notification,
  timer-reference-safe reap, modal/input ownership, and bounded selftest/fault
  injection infrastructure for SMP certification.

#### Graphics & UI
* **Framebuffer** — GOP-based pixel rendering with configurable resolution.
* **Double Buffering** — Full back-buffer with `swap_buffers()` (RAM → VRAM memcpy) for flicker-free rendering.
* **Console** — Circular ring-buffer console (2000 lines × 512 cols), per-cell foreground/background colors, batch rendering mode, `render_suspended` flag for splash protection, scroll with `render_suspended` awareness.
* **Splash Screen** — Animated logo fade-in/fade-out using alpha overlay, runs after all init is complete, auto-frees logo memory after playback.

#### Input
* **PS/2 Keyboard** — IRQ-driven driver with scancode-to-ASCII translation, modifier tracking (Shift, Caps Lock), and hardware auto-repeat filtering.
* **USB Keyboard (xHCI)** — Full xHCI host controller driver with:
    * BIOS handoff (Legacy → OS ownership).
    * Command Ring, Event Ring, and Transfer Ring management.
    * Device enumeration with Enable Slot → Address Device → Get Descriptor → Set Configuration → Set Protocol (Boot) pipeline.
    * Multi-slot support (up to 64 devices), multi-keyboard support.
    * HID Boot Protocol parsing with modifier tracking and software key repeat.
    * Keyboard LED control (Caps Lock, Num Lock, Scroll Lock).
    * Endpoint halt recovery and transfer ring reset.
    * Polling-based event processing via DPC (timer IRQ → `xhci_poll_events` → DPC worker).
* **USB Hub Support** — Hub enumeration, port power-on, port reset, device configuration behind hubs (route string, TT for USB2 behind USB3 hubs), hub tree display.
* **USB Hotplug** — State machine for root port connect/disconnect detection with debounce, port reset, and device configuration. *(Hub-level hotplug remains limited.)*
* **Unified Input Thread** — Single interactive-priority thread processes both PS/2 IRQs and USB HID reports into a shared key queue consumed by the shell.

#### Shell
* Interactive command-line shell with real-time keystroke processing, cursor display (blinking via `shell_on_tick` with trylock for IRQ safety), command history buffer, and atomic command execution.
* **Production commands:** `help`, `echo`, `clear`, `version`, `mem`, `cpu`,
  `pci`, `acpi`, `shutdown`, `restart`, `ps`, `kill`, and `taskman`.
  `mem` and `cpu` also emit bounded, atomic `[MEM][SUMMARY]` and
  `[CPU][SUMMARY]` serial receipts for offline validation; an inconsistent
  census returns a nonzero command status.
* **Development commands:** IRQ inspection, deliberate panic, stress and
  regression commands are compiled and registered only with `SELFTEST=1`.
  `irqlatency` additionally requires `IRQ_LATENCY=1`. These commands and the
  bulk proof recorder are absent from the normal production image; runtime
  safety checks and emergency panic diagnostics remain enabled.

#### PCI
* MCFG-based PCIe configuration space scanning, vendor/device/class name lookup, MSI (Message Signaled Interrupts) configuration, Bus Master enable.

#### Power Management
* **Shutdown** — ACPI S5 sleep via PM1a/PM1b control registers.
* **Restart** — ACPI reset register → keyboard controller 8042 reset → triple fault fallback chain.

#### Serial
* Dynamic serial port discovery from BootInfo (bootloader-detected ports).
* Production is transmit-only. [Laboratory command reception](docs/serial-console.md) requires an explicit build profile.
* Multi-port broadcast output (`serial_write_all`).
* All kernel debug output (`console_write_debug` and friends) is routed exclusively to serial — zero framebuffer pollution.

#### LibC
* Basic `string.h` (`strlen`, `strcmp`, `strncmp`, `strcpy`, `strcat`,
  `itoa`, `k_int_to_hex`, `ksnprintf`, `kvsnprintf`) and `memory.h` (`memset`,
  `memcpy`, `memmove`, `memcmp`) implementations. The copy/set/move paths use
  64-bit general-purpose registers for their aligned body and byte handling at
  unaligned boundaries; `memmove` preserves overlap in both directions.
  Bounded formatting reports
  the required length, always terminates a valid positive-capacity destination,
  and supports the documented integer, string, character, and pointer subset;
  unsupported syntax returns `-1`.

---

## Bare-metal production image

Use `make production-image` as the canonical command for physical media.
It excludes the laboratory commands and optional timing/proof instrumentation.
Use a separate `SELFTEST=1` image for the development commands documented below.

The foundation architecture and validation boundaries are documented in
[the architecture notes](docs/foundation/architecture.md) and
[the validation policy](docs/foundation/validation-policy.md).

### Local validation and Core i9-12900K results

The [local matrix](docs/concurrency/c16-a-software.md) covered 19 guest
boots and 253 successful command returns on the development notebook.
Six profiles then passed in QEMU/KVM on the i9. The [physical campaign](docs/concurrency/c16-b-i9.md)
included 10 boots, three interleaved comparisons against the previous SMP
baseline and six verified returns to GRUB. The final production boot passed
`mem` and returned all 24 CPU rows through local keyboard input.

| Workload | Median change across three pairs |
| --- | ---: |
| Repeated wakeups, time to finish | −27.4% |
| Repeated wakeups, 99th percentile of remote resume time | −71.6% |
| Mixed priorities, operations per second | +58.0% |
| CPU-only, operations per second | −1.8% |

The CPU-only result changed direction across runs. These measurements cover
the complete kernel changes on one machine. They do not isolate NUMA effects.
The dedicated IRQ test qualified all 264 CPU and path combinations. Of those,
241 reached or exceeded the 50 µs reference. The peak was 2.483164 ms.
See the [measurement limits](docs/concurrency/c16-executor-closure.md)
and the [earlier memory validation](docs/memory/maintenance-closure.md).

In a `SELFTEST=1` image, interrupt bring-up diagnostics are available through `irq check`,
`irq controllers`, `irq routes`, and `irq boot`. The complete host/QEMU gate is
`scripts/test-timer-clockevent.sh all`; architecture and operator guidance are
in [the timer clockevent document](docs/timer-clocksource-clockevent.md). The
controller acquisition protocol remains documented in
[the interrupt bring-up document](docs/interrupt-controller-bringup.md).

---

## TASKMAN V1 documentation

* [Public contract](docs/taskman-v1-contract.md)
* [Architecture](docs/taskman-v1-architecture.md)
* [Task lifecycle](docs/task-lifecycle.md)
* [Input/modal ownership](docs/input-modal-architecture.md)
* [User guide](docs/taskman-v1-user-guide.md)
* [Command reference](docs/taskman-v1-command-reference.md)
* [Known limitations](docs/taskman-v1-known-limitations.md)
* [Test plan](docs/taskman-v1-test-plan.md)
* [Homologation](docs/taskman-v1-homologation.md)
* [File inventory](docs/taskman-v1-file-inventory.md)
* [Maintainer handoff](docs/taskman-v1-handoff-checklist.md)
* [V2 entry criteria](docs/taskman-v2-entry-criteria.md)
* [Release notes](docs/releases/TASKMAN_V1_RELEASE_NOTES.md)
* [Release manifest](docs/releases/TASKMAN_V1_RELEASE_MANIFEST.md)

---

### 🛠️ To-Do (Planned — in rough priority order)

The next milestone is a machine that can boot, run programs, recover from
faults and be maintained entirely from the command line.

#### Boot, devices and responsiveness

1. **Verify the UEFI handoff and ACPI tables.** Check the boot information
   version, memory reservations and serial port origin. The i9 lists two
   MCFG tables. Compare their PCI ranges and make boot and `pci` use the
   same device inventory.
2. **Make drivers recoverable.** Track device ownership, interrupts and
   DMA buffers from discovery through removal. Test a failed USB controller
   while a second keyboard and emergency diagnostics remain available.
3. **Build TASKMAN V2 around observable data.** Show the running CPU,
   allowed CPUs, wait reason, last progress and memory ownership. Measure
   the cost of refreshing the monitor under load.
4. **Reduce worst-case latency.** Trace a keystroke from interrupt to display.
   Investigate long interrupt-masked intervals, TLB shootdowns and cache
   maintenance. Check background progress and reclamation during bursts.
5. **Measure scaling on real hardware.** Compare local and remote memory
   on a multi-node machine. Measure hybrid core behavior and migration costs
   before changing scheduling weights.

#### Command line, files and isolation

6. **Separate the terminal, shell and commands.** Define standard streams,
   cancellation, exit status and ownership of open resources.
7. **Start the filesystem in RAM.** Implement a VFS with paths, directories,
   file handles and a RAM-backed root. Load an initial read-only set of tools
   through UEFI.
8. **Run isolated x86-64 programs.** Give processes private address spaces,
   a checked system call interface and a Ring 3 ELF64 loader. Verify that a
   faulty program exits while the shell stays usable.
9. **Move utilities into user space.** Add pipes, redirection, sessions,
   permissions and process controls in TASKMAN V2.

#### Storage, networking and daily use

10. **Add persistent storage.** Test block I/O on a RAM disk and VirtIO,
    then on physical controllers. Start with GPT and read-only FAT32.
    Require recovery after interrupted writes before enabling writable
    filesystems, updates and clean shutdown. Extend FAT and exFAT coverage.
11. **Bring up networking.** Start with loopback, Ethernet, IP, DHCP, DNS
    and sockets. Add Wi-Fi once wired applications handle link loss and
    reconnection reliably.
12. **Complete input and audio support.** Handle keyboard layouts, mouse
    events and device hotplug. Check for missed input and audio underruns
    while CPU, storage and network workloads run together.
13. **Prove the command-line system under sustained use.** Run a full work
    session with memory pressure, device removal and failing programs.
    Keep diagnostics, file recovery and shutdown available from the shell.
14. **Expand graphics support.** Keep the UEFI framebuffer console usable
    across vendors. Add native display modes and acceleration incrementally,
    starting with Intel UHD 770 and extending to AMD and NVIDIA hardware.
15. **Build the graphical desktop last.** Run the compositor, window manager
    and file browser as isolated processes. Keep the text console available
    if the graphical session fails.

---

*(c) Portal Micilini — All Rights Reserved.*
