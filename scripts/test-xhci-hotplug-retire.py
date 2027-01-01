#!/usr/bin/env python3
"""Hosted USB hotplug retirement, stale delivery and bounded ticket tests."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
USB = Path("kernel/src/drivers/usb/xhci")
HOST = Path("scripts/xhci-hotplug-retire-host.c")
MODES = {
    "normal": [],
    "ubsan": ["-fsanitize=undefined", "-fno-sanitize-recover=all"],
    "asan": ["-fsanitize=address", "-fno-omit-frame-pointer"],
}
SERIAL = ("timers", "port-25", "last-port", "work", "reset", "ready", "queue-failure",
          "exhaustion", "sequence", "close-timers", "close-work")
# Issued tickets and configure calls, including one fresh controller restart.
# A full reset consumes five tickets. The budget case additionally exercises
# five unsuccessful reset polls per attempt and three queue refusals per retry.
ADDRESS = {
    "address-generic": (14, 2),
    "address-once": (19, 3),
    "address-exhausted": (24, 4),
    "address-reconnect": (35, 6),
    "address-budget": (60, 4),
    "address-disconnect": (14, 2),
    "address-superseded": (14, 2),
    "address-stop": (14, 2),
}
OVERLAPS = ("enter", "root-timer", "poll-timer", "configure", "hub-work", "direct-begin",
            "direct-event", "direct-queue", "direct-detach", "locked-root", "locked-hub",
            "nested-detach", "address-stop")
CASES = SERIAL + OVERLAPS + tuple(case for case in ADDRESS if case not in OVERLAPS)


def verify(case, text):
    match = re.fullmatch(r"HOTPLUG case=(\S+) issued=(\d+) stale_checks=(\d+) "
                         r"overlaps=(\d+) polls=(\d+) configured=(\d+) PASS\n", text)
    if not match or match[1] != case:
        raise ValueError((case, text))
    issued, checks, held, polls, configured = map(int, match.groups()[1:])
    if held != int(case in OVERLAPS):
        raise ValueError(("overlap", case, held))
    if case in ("sequence", "exhaustion"):
        expected = 600 if case == "sequence" else 2
        if issued != expected or checks < expected or polls or configured:
            raise ValueError(("reuse", case, text))
    elif case in ADDRESS:
        if (issued, configured) != ADDRESS[case] or checks < 35 or polls != 1:
            raise ValueError(("address retry", case, text))
    else:
        expected = 2 if case in ("configure", "ready", "direct-detach") else 1
        if issued < 10 or checks < 35 or polls != 1+int(case == "hub-work") or configured != expected:
            raise ValueError(("delivery", case, text))
    return dict(issued=issued, unchanged=checks, overlap=held, polls=polls, configured=configured)


def run(output):
    output = output.resolve()
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL="C", ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
               UBSAN_OPTIONS="halt_on_error=1")
    sources = [HOST, USB/"usb_hotplug.c", USB/"usb_ownership.c", Path("scripts/test-xhci-hotplug-retire.py")]
    sources += sorted(p.relative_to(ROOT) for d in ("kernel", "shared") for p in (ROOT/d).rglob("*.h"))

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sources}

    def execute(label, args):
        args = list(map(str, args))
        result = subprocess.run(args, cwd=ROOT, env=env, capture_output=True, timeout=20)
        (output/(label+".out")).write_bytes(result.stdout)
        (output/(label+".err")).write_bytes(result.stderr)
        record = dict(argv=args, exit=result.returncode)
        (output/(label+".json")).write_text(json.dumps(record)+"\n")
        if result.returncode or result.stderr:
            raise ValueError((label, result.returncode, result.stderr[-1000:]))
        return result.stdout.decode("ascii")

    initial = hashes()
    (output/"sources.json").write_text(json.dumps(initial, indent=2)+"\n")
    flags = ["gcc", "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-pthread",
             "-fno-pie", "-no-pie", "-DHOBBYOS_MAX_CPUS=2048u", "-DHOBBYOS_IRQ_LATENCY=0",
             "-DHOBBYOS_SELFTEST=1"]
    results = {}
    for mode, opts in MODES.items():
        binary = output/mode
        execute(mode+"-build", [*flags, *opts, HOST, USB/"usb_ownership.c", "-o", binary])
        mode_results = results[mode] = {}
        for case in CASES:
            mode_results[case] = verify(case, execute(mode+"-"+case, [binary, case]))
        if mode_results != results["normal"]:
            raise ValueError(("different delivery counts", mode))
    if initial != hashes():
        raise ValueError("inputs changed during test")
    (output/"results.json").write_text(json.dumps(results, indent=2)+"\n")
    print(f"USB hotplug PASS {len(CASES)} cases x {len(MODES)} builds, "
          f"{len(OVERLAPS)} two-thread stops per build")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="new directory for binaries and logs")
    run(parser.parse_args().output)
