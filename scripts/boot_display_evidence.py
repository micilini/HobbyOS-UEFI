#!/usr/bin/env python3
"""Read-only replay of the sparse GOP handoff, clear, splash and shell."""

import hashlib
from pathlib import Path
import re
import runpy
import subprocess
import sys

import numa_integration_current as current
from numa_verify import require

legacy = runpy.run_path(str(Path(__file__).with_name("verify-early-framebuffer.py")))
# RGB bytes only. The hosted boot_spinner_frame(tile, 0) control checks every
# channel against shared/boot_spinner.h at the retained QEMU GOP geometry.
SPINNER = "8c57883f9b44e97e5a0c4e64375ca3ce7144a75e5544390c3fb9eab2bf83de51"
HOLD = "9ea92c4e0212f5438d3732970789fd445b4586b2498da1b786cb793b09c3c273"
SIZE = (2048, 2048)


def boundaries(binary, gdb):
    listing = subprocess.check_output(["nm", "-an", str(binary)], text=True)
    hits = re.findall(r"^Thread 1 hit Temporary breakpoint (\d+), (0x[\da-f]+) in (\w+) \(\)$",
                      gdb, re.M)
    stops = re.findall(r"^Hardware assisted breakpoint (\d+) at (0x[\da-f]+)$", gdb, re.M)
    require(len(stops) == len(hits) == gdb.count("hit Temporary breakpoint") == 2,
            "DISPLAY_STOP_COUNT")
    for i, symbol in enumerate(("_start", "boot_activity_begin")):
        addresses = re.findall(r"^([\da-f]+) T " + symbol + "$", listing, re.M)
        number, pc, name = hits[i]
        require(len(addresses) == 1 and name == symbol and number == stops[i][0] == str(i + 1)
                and int(pc, 16) == int(stops[i][1], 16) == int(addresses[0], 16),
                "DISPLAY_STOP_ADDRESS")


def marker_windows(serial, samples):
    markers = (b"[UEFI] Jumping to kernel...",
               b"[GRAPHICS][EARLY_BIND] PASS clear=1 width=2048 height=2048",
               b"[GRAPHICS][EARLY_CLEAR] PASS", b"[GRAPHICS][LOADING] BEGIN",
               b"[GRAPHICS][SPLASH] HOLD stage=HOLD",
               b"[GRAPHICS][SPLASH] FADE_OUT progress=100 stage=FADE_OUT",
               b"[GRAPHICS][SPLASH] COMPLETE result=COMPLETE",
               b"[BOOT][SHELL_READY] PASS", b"[KERNEL] Entering Main Loop.")
    require(all(serial.count(m) == 1 for m in markers), "DISPLAY_MARKER_COUNT")
    positions = [serial.index(m) for m in markers]
    require(positions == sorted(positions), "DISPLAY_MARKER_ORDER")
    require(all(serial.startswith(s) for s in samples), "DISPLAY_SERIAL_PREFIX")
    entry, clear, start, end = map(len, samples)
    require(positions[0] + len(markers[0]) <= entry <= positions[1]
            and positions[2] + len(markers[2]) <= clear <= positions[3]
            and positions[4] + len(markers[4]) <= start <= end <= positions[5],
            "DISPLAY_CAPTURE_WINDOW")


def pixels(screen):
    before, clear, hold, final = [screen / (name + ".ppm") for name in
                                  ("uefi-before-kernel", "early-core-cleared",
                                   "splash-hold", "final-shell")]
    frames = [legacy["load_ppm"](p) for p in (before, clear, hold, final)]
    require(all(frame[:2] == SIZE for frame in frames), "DISPLAY_GEOMETRY")
    spinner, black, logo, shell = (frame[2] for frame in frames)
    require(hashlib.sha256(spinner).hexdigest() == SPINNER, "DISPLAY_SPINNER")
    require(black == bytes(len(black)), "DISPLAY_RESIDUE")
    changed = legacy["changed_pixels"](spinner, black)
    require(changed == 324, "DISPLAY_CLEAR_COUNT")
    require(hashlib.sha256(logo).hexdigest() == HOLD, "DISPLAY_HOLD")
    # The old minimum visible delta exceeds the entire spinner. Use it for
    # the first visible logo and shell. The actual early cut above is exact.
    legacy["validate"](before, hold, final)
    require(legacy["changed_pixels"](black, shell) >= max(32, SIZE[0] * SIZE[1] // 1000),
            "DISPLAY_SHELL_DELTA")
    return changed


def verify(artifact, kernel_hash=None):
    require(current.enabled(), "DISPLAY_PROFILE")
    current.contract()
    guest = artifact / "qemu/smp4-kvm"
    screen = artifact / "screens"
    binary = guest / "kernel.payload.elf"
    digest = current.sha(binary)
    launch = (guest / "launch.env").read_text().splitlines()
    require((kernel_hash is None or digest == kernel_hash)
            and all(launch.count(field) == 1 for field in
                    ("START_PAUSED=1", "MACHINE=q35", "ACCEL=kvm", "SMP=4",
                     "KERNEL_SHA256=" + digest)), "DISPLAY_LAUNCH")
    boundaries(binary, (guest / "pre-kernel-capture.gdb.log").read_text())
    marker_windows((guest / "serial.log").read_bytes(),
                   [(screen / (name + ".serial")).read_bytes() for name in
                    ("entry", "clear", "hold-start", "hold-end")])
    changed = pixels(screen)
    return (f"[GRAPHICS][EARLY_CLEAR] PASS profile=sparse-gop-v1 "
            f"changed={changed} black={SIZE[0] * SIZE[1]}\n"
            "[GRAPHICS][VISIBLE_ADVANCE] PASS frames=entry,hold,shell\n")


if __name__ == "__main__":
    print(verify(Path(sys.argv[1])), end="")
