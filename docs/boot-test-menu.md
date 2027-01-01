# GRUB and physical test roles

The maintainer requested a serial GNU GRUB menu on the existing SanDisk on
2026-12-27, followed by remote restart only after each result is preserved.
This workflow is under development. C12 remains open at 12/13.

Each role has its own kernel, EFI, font and logo below `HobbyOS/roles/`.
`BOOT_MENU=1` derives that directory from the loaded EFI's actual bounded file
device path, accepting the firmware's single file-path node or GRUB's separate
directory and basename nodes within the same fixed bound. An invalid path or missing directory fails instead of opening the
root kernel. The canonical single-image FAT path is also accepted. Ordinary
builds retain the original root lookup. GRUB and EFI only read these payloads;
selecting a role does not replace files or alter partitions or firmware state.

The standalone GRUB first selects the device in its firmware-origin `fw_path`
or `cmdpath` (depending on the build), then requires this menu's marker on that
same volume. It never substitutes a volume found by searching other disks.
The standalone `(memdisk)` prefix is not its payload filesystem. Every role
sets `root` to the bound device again before chainloading, since the EFI device
handle depends on that root as well as the file path.

The standalone GRUB enables serial input/output at 115200 8N1 and retains local
console input and a GOP graphics terminal. It does not use the firmware text
output terminal, which can mirror output onto the same UART and duplicate
protocol markers. The physical UART profile must identify the PCI function,
vendor/device, class/programming interface, I/O BAR and port range from the
machine inventory. After matching them, the initializer enables only I/O
decoding with a 16-bit `COMMAND=1:1` masked write and verifies the complete
result. It preserves the other bits and never assigns a BAR. The UART uses
`--rtscts=off`. Missing identity, changed mapping, readback or probe failure
refuses readiness instead of announcing a working serial menu.

QEMU uses the identical GRUB EFI and role payloads with the external
`HobbyOS/serial.cfg` profile changed to ISA port 0x3f8. Its virtual device is
128 MiB, larger than the legacy start-zero MBR partition and its 64 MiB FAT.
This models the partition-handle distinction that the original small virtual
file missed, without changing the partition table. Firmware-level BIOS
navigation and power-on are not supplied by this menu. The operator reports
that resets return to the selected SanDisk; verify that behavior in the new
physical route before claiming unattended cycling.

`SERIAL_WORKLOAD_REBOOT=1` requires the exclusive W1 laboratory profile. The
three fixed loads and their receiver ownership, populations and deadlines are
unchanged. After final statistics, the shell keeps local input available while
polling the separate terminal-only R1 request. It requires the current owner,
successful completion, a nonzero fresh nonce, the same session, the exact final
W1 request token and a CRC. A request is consumed before acknowledgement/reset.
Physical UART drain is observed with bounded polling outside locks before the
existing platform reset. Errors, panic, premature or stale requests never reset.
Production excludes this receiver.

The host must close and retain the complete W1 capture, reproduce its verifier
result, and then issue R1 in a separate correlated exchange. It must capture the
subsequent GRUB boot before choosing the next role, with no retries of an
uncertain reset. Failure stops the series. Never interpret restart as PASS.

Assemble already built roles with `make grub-test-image GRUB_MENU_ROLES=...`,
`GRUB_MENU_OUTPUT=...` and `GRUB_MENU_UART=...`. The UART argument is the JSON
PCI profile validated by `scripts/grub_menu_config.py`; its values and the
configuration generator are included in the menu identity. This invokes
`grub-mkstandalone`, not `grub-install`,
and writes only regular files in a new output directory. Physical installation
still requires identified media, verified backup, all-file readback and unmount.
The comparison plan must freeze this common route and preboot thermal sampling
before the new paired boots. The direct-boot result from attempt 030 remains a
separate workload and physical keyboard success, not evidence of this new route.

On the corrected physical attempt033, COM confirmed the installed menu and
observed PCI COMMAND 0 -> 1. Sixteen preboot package readings were 51–53 C;
the original 36–46 C window expired after 60 seconds, before any role boot.
That failure remains preserved. William then authorized 50–56 C for all new
rounds. The explicit host option `--grub-thermal-window grub-50-56` requires
physical thermal mode; plans name the same window and exact bounds. Every
role still needs three consecutive in-range observations, queries at least
one second apart, within the original 60-second deadline. A reading outside
the inclusive bounds resets the consecutive count. This records preboot
conditioning only; it makes no claim about temperatures during workloads.

The legacy default `baseline-36-46` and its receipts remain unchanged. A new
plan can set `resume_existing_grub=true` after a stopped preboot attempt;
the first capture then clears the existing CLI and confirms a fresh nonce
against the exact menu identity before temperature sampling or selection.
Changing the host window requires neither a new kernel nor a USB rewrite.

The first conditioned C3 and its physical R1 return passed in attempt034.
The next current image completed wake-churn and CPU batch. Its mixed workload
announced 32780 events, with zero recorder losses, but the host's original
450-second delivery budget was insufficient. After 161 seconds, none of the
events had arrived: even 122 bytes per event with every numeric field reduced
to one digit needed another 347 seconds at 115200 8N1, exceeding the remaining
289 seconds. This excludes the remaining accounting output, real numeric
widths and the footer. The owner stop retained an incomplete capture; it does
not prove completion or failure of that third handler.

`--workload-transport-profile uart-115200-v2` is an explicit physical-only
delivery profile with fixed 720/600/1800-second ceilings for the three streams.
These allow receipt of the larger records: the previous software mixed stream
alone was 6098444 bytes, requiring at least 529 seconds at line rate. Actual
physical output can be slower than line rate. Progress never renews a ceiling.
Kernel work, windows, deadlines, return codes, CRCs and final replay remain
unchanged; the legacy physical and QEMU budgets remain their defaults.
Production and IRQ proof cannot opt into this W1 delivery profile.

A plan can retain only the first closed C3 via `retained_c3`. Its frozen files,
fresh byte-identical full replay, original control/exit receipts, same source,
menu and thermal window, and observed R1 return are required before use. The
next boot starts at current and confirms GRUB afresh. The rejected intervening
attempt and operator recovery remain explicit; the retained C3 keeps its own
collector and transport profile rather than receiving a new identity.

Attempt 031 passed canonical builds, stack checks, actual-C receiver and EFI
path controls, and five SMP24 virtual roles with four evidence-gated resets.
Each virtual role also answered local USB keyboard input with PS/2 disabled.
The [physical closure record](concurrency/c12-executor-closure.md) covers
the subsequent menu and reset observations.

The first physical menu boot displayed the five roles, but the operator reported
only `console` active and the explicit `serial --port=0x40c0` command refusing
the port. The capture retained zero RX and TX bytes; no workload started. The
PCI I/O visibility or probe cause was not established. Its failed capture and
owner-requested close remain preserved.

The operator then requested manual selection in GRUB and automatic workloads
and restart after each successful replay. An explicit `menu_control=operator`
plan uses the already installed payloads. The collector is ready before every
selection and binds the resulting boot to the expected W1 source and 24 CPUs.
The terminal reset profile observes the correlated ACK and two further seconds
for failure output. It records `menu_return_observed=false`; an ACK is not proof
of return to GRUB. The next role needs local selection and a fresh verified
kernel boot. Production capture still expects local `mem` and `cpu`.

This mode cannot collect GRUB preboot temperature samples through the inactive
serial terminal. Its result is functional evidence with an explicit thermal
observation gap, not qualified comparative performance or C12 acceptance.

The manual C3 attempt then failed in EFI `open_root_volume`, before loading the
kernel or sending W1. William requested both fixes from the host system. An EFI-only
larger-disk control reproduced `FileSystemProtocol: Unsupported`: the old search
selected the whole disk rather than the firmware's partition. Selecting that
partition loaded the unchanged C3 kernel. Five complete-generator controls
covered larger and legacy devices, upstream variable compatibility and two
refusals without falling back to another origin. Six actual-GRUB PCI controls
proved serial TX/RX after enabling a disabled emulated port, preservation of
other command bits, three identity refusals and a missing-enable mutation.
The first PCI diagnostic collector expected CR-LF instead of GRUB's LF-CR;
its timeout remains separate from the corrected collector's success. These
controls do not identify the physical serial fault's initiating cause or prove
operation on the i9. Fresh hardware identification and physical validation
remain required. No workload or kernel payload changed in this correction.
