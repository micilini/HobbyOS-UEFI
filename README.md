# HobbyOS 0.5 — x86-64 Monolithic Kernel

> 🚧 **Active development**

HobbyOS is an original operating system written from scratch in C and x86-64
assembly. A custom UEFI bootloader starts a preemptive SMP kernel with an
interactive command line. The kernel, drivers and shell currently share
Ring 0 and one address space.

**Version 0.5** validates the handoff from firmware, tracks device ownership,
isolates USB controllers from one another and reports live heap
usage in TASKMAN V2. Both `restart` and `shutdown` passed in two virtual
machines and on a physical Core i9-12900K. See the [validation record](docs/platform/VALIDACAO.md)
and the [next priorities](#next-priorities).

The [UEFI-Version branch](https://github.com/micilini/HobbyOS-UEFI/tree/UEFI-Version)
contains the earlier bootloader-only project.

## Build and run

Use an x86-64 build host with Bash, Make, GCC, binutils, GNU-EFI, Python 3,
coreutils and mtools. The virtual machine also needs QEMU and OVMF.
From the repository root, run each command in order.

```sh
make deps-check
make production-image
make run SMP=4 MEM=1G
```

`production-image` performs a clean build, creates the 64 MiB FAT image
`hobbyos.img` and checks that laboratory commands are absent. The launcher
uses KVM when available and falls back to TCG. If the firmware comes in
two files, set `OVMF_CODE` and `OVMF_VARS` to the matching paths before
running the commands. For a single firmware file, set `OVMF_FD`.

### First commands at the `hobby>` prompt

| Command | What to look for |
| --- | --- |
| `version` | Check that the kernel reports `HobbyOS 0.5`. |
| `diag` | Check the display, input paths and USB controller status. |
| `cpu` and `mem` | Inspect CPU topology and memory usage. |
| `pci` | See which devices were found and which drivers claimed them. |
| `taskman 250` | Request a 250 ms refresh interval. Select a task with the arrow keys and press Esc to return to the shell. |
| `acpi power` | Inspect the available reset and power-off methods without executing them. |

Use the VM keyboard for input. The production serial port carries output
only. The launcher records it in `.qemu/qemu-serial.log`.

---

## 🗺️ Development Status

### ✅ Implemented

#### Bootloader
* The loader checks the ELF64 entry point and loadable segments before
  reserving memory. The kernel verifies the handoff version and reservations
  before handing free pages to the physical allocator.
* The custom UEFI loader passes the memory map, framebuffer, font, logo and
  serial ports to the kernel. `BootInfo` v2 adds selected SMBIOS model fields
  and physical addresses for EFI runtime services and memory attributes.
  **Update the loader and kernel together.** The handoff version is independent
  of the HobbyOS release number.

#### Core Architecture
* **GDT** — Global Descriptor Table (flat 64-bit segments, per-CPU TSS).
* **IDT** — Interrupt gates cover exception vectors 0–31. NMI, double fault
  and machine check use IST stacks for terminal diagnostics.
* **Kernel Panic** — An SMP owner/reentry protocol emits bounded emergency
  diagnostics directly to serial, including the available interrupt frame,
  `#PF` bits, CR3, and a best-effort MMIO trace. Countdown and
  halt/restart/shutdown attempts have finite budgets and documented fallbacks.
  An unavailable UART cannot delay the terminal action. The framebuffer may
  retain its previous contents. Panic recovery paths still need separate
  physical validation.
* **ACPI** — The kernel validates the root tables and builds one inventory
  for boot and the shell. The `acpi` command reports table origins, resources
  and device dependencies without repeating discovery. A bounded
  static AML reader checks the root `_S5` package and the state 5 paths
  through `_TTS` and `_PTS`. It accepts only preparation it can prove has
  no side effects.
* **Watchdogs** — The kernel attempts to stop supported Intel TCO, ACPI
  WDAT and WDRT watchdogs. It reports WDDT tables without writing to hardware.
* **Freestanding C contract** — Kernel C builds explicitly disable strict
  aliasing assumptions, compiler stack-protector runtime dependencies, and
  deletion of null-pointer checks. The common profile also enables
  `-Wextra`, `-Wundef`, `-Wmissing-prototypes`, `-Wvla`, the 2048-byte frame
  warning and `-Werror`. `graphics.c` alone retains the documented
  protected-file exception for two legacy prototypes. Debug, selftest and
  production kernel objects use the common `-O2` profile. The libc memory
  implementation disables loop-pattern recognition so GCC cannot turn
  its own byte loops into recursive libc calls.

#### Interrupt Controller & Timers
* **Safe controller acquisition** — Legacy PIC quarantine, bounded MADT parsing
  with PCAT/ISO metadata, all-IOAPIC GSI registries, masked route preparation,
  neutral LAPIC LVT state, and deliberate enter/return probes before release.
* **Local APIC** — Per-CPU 1 ms timer calibration with bounded,
  HPET-bracketed counter samples, masked preparation, coordinated activation,
  EOI, IPI support, and broadcast halt for panic.
* **I/O APIC** — Multi-controller routing by GSI range with firmware entries
  masked before known routes are installed. The HPET Timer0 route stays absent
  or masked.
* **Clock sources and timers** — The tested i9 used a [qualified native TSC](docs/concurrency/native-tsc-timekeeping.md).
  Supported guests can use KVM pvclock. HPET provides a reference and fallback.
  Each ready CPU services its [own software timers](docs/concurrency/per-cpu-timers.md)
  on a 1 ms LAPIC tick. The bootstrap CPU maintains global time and deferred services.

#### Memory Management
* **UEFI region inventory** — `mem regions` shows the first eight physical
  descriptors in address order. Use `mem regions 2` for the next page.
  Reserved, protected and unknown types stay visible. The command reads
  the saved map without accessing the contents of those regions. RP, RO,
  XP and RT describe firmware attributes at boot. The kernel reports the
  separate runtime mapping and its page sizes over serial.
* **PMM** — Physical Memory Manager with separate allocation/reservation
  bitmaps, word-at-a-time first-fit searches, contiguous frame allocation and
  explicit rejection of invalid frees and coherent full-bitmap observations.
* **VMM** — 4-Level Paging (PML4 → PDPT → PD → PT), a verified direct RAM map,
  checked physical address domains and owned device mappings. The main root's
  lower half is empty. Linked code is read-only/executable. Its direct alias
  is read-only/non-executable. Immutable data is read-only and mutable data is
  writable/non-executable. CPUs without NX retain read-only mappings and
  guards, with execution protection explicitly unavailable.
* **Stack protection** — Task/BSP/AP stacks have 16-KiB payloads. IST stacks
  have 32-KiB payloads. Unmapped 4-KiB guards, task canaries, ownership checks
  and safe retirement protect their lifetime.
* **Memory coherence** — Cross-CPU invalidation completes before mapping or
  backing reuse. Failed or uncertain completion quarantines storage. The
  elapsed-time request deadline remains one second.
* **Heap** — Dynamic kernel allocator (`kmalloc`/`kfree`/`kmalloc_aligned`)
  with a 32 MiB initial pool, PMM-backed expansion, checked size arithmetic and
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
  Processors via INIT-SIPI-SIPI. The final handoff clears DF and provides a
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
* **Priority Classes** — `INTERACTIVE` tasks use a 5 ms quantum and `NORMAL` tasks use 20 ms. Interactive tasks take priority at safe scheduling points.
* **Context Switching** — Full register save/restore in assembly (`switch.S`), per-task kernel stacks, cooperative (`schedule_voluntary`) and preemptive paths.
* **Thread Lifecycle** — `thread_create`, `thread_create_with_class`, `thread_block`, `thread_wake`, `thread_exit` (ZOMBIE state), and `thread_wrapper` in assembly for clean return.
* **Synchronization** — [Queued spinlocks](docs/concurrency/queued-spinlock.md),
  semaphores and intrusive wait queues protect shared state. The task registry
  uses [non-preemptible RCU](docs/concurrency/rcu.md) for read-side access.
* **DPC (Deferred Procedure Call)** — Lock-free MPSC queue with dedicated interactive worker thread for bottom-half processing (used by xHCI).
* **[TASKMAN V2](docs/platform/TASKMAN.md)** — Follow a task across CPUs, inspect
  its allowed CPUs and wait reason, and see how recently it ran. The monitor
  and paginated `ps` track CPU use by task ID and generation. `LIVE` shows
  the bytes still allocated on the task's behalf. Select a task to see the change since its
  previous sample, peak use and fixed storage estimate. The memory summary
  tracks physical RAM, heap capacity and pending reclamation. Navigation
  wakes the monitor between samples and redraws the affected rows. See the
  [keyboard latency measurements](docs/platform/RESPOSTA.md). In `ps`,
  `MEM~` estimates fixed storage. Cooperative `kill` and development-only
  `taskdiag` remain available.
* **Lifecycle & Test Hardening** — Exactly-once cleanup/notification,
  timer-reference-safe reap, modal/input ownership, and bounded selftest/fault
  injection infrastructure for SMP certification.

#### Framebuffer and text console
* **Framebuffer** — Pixel rendering using the GOP mode selected at boot.
* **Double Buffering** — Full back-buffer with `swap_buffers()` (RAM → VRAM memcpy) for flicker-free rendering.
* **Console** — Circular ring-buffer console (2000 lines × 512 cols), per-cell foreground/background colors, batch rendering mode, `render_suspended` flag for splash protection, scroll with `render_suspended` awareness.
* **Splash Screen** — Animated logo fade-in/fade-out using alpha overlay, runs after all init is complete, auto-frees logo memory after playback.

#### Input
* **PS/2 Keyboard** — IRQ-driven driver with scancode-to-ASCII translation, modifier tracking (Shift, Caps Lock), and hardware auto-repeat filtering.
* **USB Keyboard (xHCI)** — Each controller manages its own interrupts,
  command and event rings, transfer rings, DMA buffers and connections.
  The driver takes ownership from firmware, enumerates devices, handles
  halted endpoints and processes events through interrupts and periodic
  polling. HID Boot Protocol support includes multiple keyboards, modifier
  tracking, software key repeat and keyboard LEDs.
* **USB hubs and hotplug** — The driver monitors root and hub ports, tracks
  the path to each device and retires disconnected devices. On the i9,
  removing and reconnecting a hub with two devices changed the inventory
  from 11 to 8 and back to 11. The keyboard on another hub stayed usable.
  A device can appear in the inventory before a class driver exists for it.
* **Keyboard ownership** — PS/2 and USB events reach a common input queue.
  Connection identities prevent a removed keyboard's modifiers and repeats
  from carrying over to a replacement.

#### Shell
* Interactive command-line shell with real-time keystroke processing, cursor display (blinking via `shell_on_tick` with trylock for IRQ safety), command history buffer, and atomic command execution.
* **Production commands** include `help`, `echo`, `clear`, `version`, `mem`, `cpu`,
  `pci`, `diag`, `acpi`, `shutdown`, `restart`, `ps`, `kill`, and `taskman`.
  `mem` and `cpu` also emit bounded, atomic `[MEM][SUMMARY]` and
  `[CPU][SUMMARY]` serial receipts for offline validation. An inconsistent
  census returns a nonzero command status.
* **Emergency diagnostics** — Run `diag` for the current input and display
  state, memory, CPU and PCI totals, and each xHCI controller’s availability.
  The report separates the latest observed driver failure from the previous
  boot record supplied by firmware. Production serial output stays TX-only.
* **Development commands** for IRQ inspection, deliberate panic, stress and
  regression tests are compiled and registered only with `SELFTEST=1`.
  `irqlatency` additionally requires `IRQ_LATENCY=1`. These commands and the
  bulk proof recorder are absent from the normal production image. Runtime
  safety checks and emergency panic diagnostics remain enabled.

#### PCI and driver recovery
* **Device inventory** — Boot and `pci` use the same list of functions.
  The kernel checks PCIe configuration ranges, merges exact duplicates and
  rejects conflicting overlaps. On the i9, two MCFG descriptions resolved
  to one usable window and 27 functions.
* **Resource ownership** — `pci` shows the owner, driver state, generation,
  DMA allocation and last failure separately from the boot inventory.
  When stopping xHCI, the kernel blocks new work, masks interrupts and
  checks that the controller stopped and bus mastering is off before
  releasing DMA memory. In a two-controller VM, a keyboard on the second
  controller kept the shell usable when the first controller failed.

#### Power Management
* **`acpi power`** reports the firmware service, model policy, ACPI sleep
  plan and reset register discovered at boot. Live checks run on request.
* **`shutdown`** uses the board's S5 values for classic PM1. Each control
  or event block can reside in I/O space or device memory. The kernel
  checks both banks before acknowledging wake status. A slow chipset gets
  one more enable write after at least ten seconds if the clock and
  controls still check out. Hardware-reduced ACPI prefers UEFI and can
  also use mixed I/O and memory registers. UEFI can power off a system
  whose S5 preparation requires unsupported firmware operations.
* **`restart`** supports ACPI reset through an I/O port, memory or PCI
  configuration space. Other routes include an advertised 8042, cold or
  warm UEFI reset, a qualified CF9 sequence, a verified legacy BIOS on the
  boot CPU and a final x86 triple fault. The [38 SMBIOS rules](docs/platform/REINICIO-X86.md)
  set preferences. Each route still needs independent checks.
* **Failure handling.** The kernel stops USB and DMA, drains work and parks
  other CPUs. It checks the register plan again before writing. If firmware
  returns unexpectedly, a distinct validated route may still be available.
  Shutdown never triggers restart. The console shows `Shutting down...`
  or `Restarting...` once and explains refusals. The serial log records
  route changes and late failures.
* **[Version 0.5 results](docs/platform/VALIDACAO.md#9-aceite-de-restart-e-shutdown).**
  Both commands passed in two QEMU/KVM guests (4 and 24 vCPUs) and on a
  [physical i9-12900K with a PRIME Z690-A](docs/platform/HARDWARE.md#33-aceite-da-versão-05).
  All three returned to the shell after an ACPI reset. Both guests powered
  off through ACPI S5. The i9 brought all 24 logical CPUs back online and
  powered off through UEFI. Direct S5 on this board still requires
  [firmware operations beyond the static AML reader](docs/platform/COBERTURA-ENERGIA.md).

#### Serial
* The bootloader combines ACPI SPCR, PCI, legacy and configured serial
  candidates, records their origins and hands the selected ports to the kernel.
* Production is transmit-only. [Laboratory command reception](docs/serial-console.md) requires an explicit build profile.
* Multi-port broadcast output (`serial_write_all`).
* All kernel debug output (`console_write_debug` and friends) is routed exclusively to serial — zero framebuffer pollution.

#### Freestanding C library for the kernel
* Basic `string.h` (`strlen`, `strcmp`, `strncmp`, `strcpy`, `strcat`,
  `itoa`, `k_int_to_hex`, `ksnprintf`, `kvsnprintf`) and `memory.h` (`memset`,
  `memcpy`, `memmove`, `memcmp`) implementations. The copy/set/move paths use
  64-bit general-purpose registers for their aligned body and byte handling at
  unaligned boundaries. `memmove` preserves overlap in both directions.
  Bounded formatting reports the required length and terminates a valid
  positive-capacity destination. It supports a subset of integer, string,
  character and pointer formats.
  Unsupported syntax returns `-1`.

---

## Bare-metal production image

Use `make production-image` as the canonical command for physical media.
It excludes the laboratory commands and optional timing/proof instrumentation.
Use a separate `SELFTEST=1` image for the development commands documented below.

The foundation architecture and validation boundaries are documented in
[the architecture notes](docs/foundation/architecture.md) and
[the validation policy](docs/foundation/validation-policy.md).

### Platform validation and Core i9-12900K results

The [platform checks](docs/platform/VALIDACAO.md) covered the boot sequence,
driver recovery, TASKMAN V2, input latency and CPU scaling. The physical
device run used a reduced workload. The [power checks](docs/platform/HARDWARE.md#33-aceite-da-versão-05)
covered both `restart` and `shutdown` in all three configurations.

In two four-vCPU tests under allocation load, TASKMAN V2 handled 99 of
100 arrow presses within 0.428 ms and 0.493 ms, respectively. The previous
monitor measured 50.740 ms at the same percentile. These [latency
measurements](docs/platform/RESPOSTA.md) start at input routing and end
after the selection redraw. Physical key travel and display response
fall outside that interval.

### Earlier SMP and NUMA measurements

The Core i9-12900K brought up 24 logical CPUs across 16 cores. Its firmware
exposed no SRAT or SLIT, so the kernel used one compatibility node. QEMU
covered up to four NUMA nodes. Physical multi-node performance remains
unmeasured.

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
The maintainer waived that threshold for acceptance. The measured result
remains `EXCEEDED`.
See the [measurement limits](docs/concurrency/c16-executor-closure.md)
and the [earlier memory validation](docs/memory/maintenance-closure.md).

In a `SELFTEST=1` image, interrupt bring-up diagnostics are available through `irq check`,
`irq controllers`, `irq routes`, and `irq boot`. For guidance, see
[the timer clockevent document](docs/timer-clocksource-clockevent.md). The
controller acquisition protocol remains documented in
[the interrupt bring-up document](docs/interrupt-controller-bringup.md).

---

## TASKMAN documentation

* [TASKMAN V2 field guide (PT-BR)](docs/platform/TASKMAN.md)

### TASKMAN V1 archive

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

<a id="next-priorities"></a>

## 🛠️ To-Do (Planned — in rough priority order)

The goal is a system that can run programs, recover from faults and handle
a full workday from the command line. The [platform plan](docs/platform/ROADMAP.md)
and [validation record](docs/platform/VALIDACAO.md) distinguish completed
work from hardware checks that still need equipment.

### Firmware, latency and scaling

1. **Complete direct ACPI S5 on the PRIME Z690-A.** The current i9 powers
   off through UEFI. Resolve the firmware methods across the DSDT and SSDTs.
   Bound execution and allow AML to touch only validated device registers
   with known owners. Rehearse the sequence with simulated devices, then
   confirm on the physical i9 that the S5 request itself powers off the
   machine. Preserve the verified UEFI fallback for unsupported firmware.
2. **Reduce worst-case input delays under load.** Repeat the TASKMAN
   measurements on hardware. Use the existing traces to locate long
   interrupt-masked sections, cross-CPU invalidations and cache maintenance.
   Check that background work advances and memory returns after bursts.
3. **Measure real CPU and memory placement costs.** Compare performance
   and efficiency cores, sibling contention and migration overhead before
   changing scheduler weights. Measure local and remote memory on a machine
   with at least two physical NUMA nodes.
4. **Prepare for memory pressure and clock changes.** Report the largest
   available contiguous allocation. Keep diagnostics usable when memory
   runs low. Add a civil clock for the calendar and timestamps while
   keeping timeouts and CPU accounting on the monotonic clock.

### Command line, files and process isolation

5. **Separate the terminal, shell and commands.** Define standard input,
   output and error streams, exit status and cancellation. Interrupt a long
   command and verify that it releases its resources exactly once.
6. **Start the filesystem in RAM.** Add a virtual filesystem with paths,
   directories, file handles and a RAM-backed root. Load the first read-only
   tools through UEFI. Keep enough memory available to remove files when
   the volume fills up.
7. **Run isolated x86-64 programs in Ring 3.** Build private address spaces,
   a checked system call interface and an ELF64 process loader. Preserve
   processor state across task switches. A faulty process should terminate
   while the shell stays usable.
8. **Develop an original application libc alongside the first program.**
   Start with process startup, allocation, strings, streams and errors.
   Use a command that reads a file and counts lines to test the full path.
   Expand C and POSIX interface coverage with conformance tests. Keep the
   kernel's freestanding routines separate.
9. **Move utilities into user space.** Add pipes, redirection, sessions,
   permissions and process controls in TASKMAN. Test cancellation while
   another process still owns a pipe or file.

### Storage, hardware and daily use

10. **Add persistent storage.** Exercise block I/O on a RAM disk, VirtIO and
    physical controllers. Start with GPT and read-only FAT32. Extend support
    to FAT12, FAT16, exFAT and NTFS. Enable writes per format after testing
    flushes, interrupted writes and recovery.
11. **Broaden device recognition and driver testing.** Build a terminal
    tool called `drivertest` that distinguishes identification, driver
    attachment and working I/O. Label simulated results separately from
    physical tests. Exercise hotplug, removal and recovery for each driver.
12. **Bring up networking.** Start with loopback, Ethernet, IP, sockets,
    DHCP and DNS. Add Wi-Fi and USB network adapters. Verify link loss
    and reconnection during transfers.
13. **Support everyday input and audio.** Add keyboard layouts, mice,
    game controllers, cameras and microphones. Provide terminal controls
    for audio devices, volume and balance. Check input loss and audio
    underruns while the machine is busy.
14. **Extend power and sensor support.** Verify additional reset and sleep
    routes on other boards. Add battery and temperature readings, power
    profiles, screen blanking, lid events and timed suspend. Check device
    recovery, timekeeping and keyboard input after resume.
15. **Prove the command-line system under sustained use.** Run a full
    session under memory pressure, device removal and program failures.
    Keep diagnostics, file recovery and orderly shutdown available.

### Display and desktop

16. **Configure displays from the terminal.** Keep the UEFI framebuffer
    usable across vendors. Add monitor discovery, orientation, resolution,
    refresh rate and text scaling with automatic rollback. Start native
    graphics support with Intel UHD 770, then extend it to AMD and NVIDIA.
17. **Build the graphical desktop last.** Run the compositor, window
    manager and file browser as isolated processes. Verify that a failed
    graphical session leaves a working text console.

---

*(c) Portal Micilini — All Rights Reserved.*
