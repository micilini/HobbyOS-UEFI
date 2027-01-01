#!/usr/bin/env python3
"""Exercise the kernel input FIFO with real Set 1 and HID translation."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
QUEUE = Path("kernel/src/core/input_queue.c")
KEYBOARD = Path("kernel/src/drivers/keyboard.c")
MODES = {"normal": [], "ubsan": ["-fsanitize=undefined", "-fno-sanitize-recover=all"],
         "asan": ["-fsanitize=address", "-fno-omit-frame-pointer"]}
CASES = ("layout", "navigation", "sources", "repeat", "caps", "errors", "ps2",
         "stale", "full", "bounds", "concurrent")

# Each compiling fault must fail for its designated observation. A sanitizer
# diagnostic, an unrelated assertion, timeout or compiler error earns no credit.
MUTATIONS = {
    "wrong-page": ("navigation", "{KEY_SPECIAL_PAGE_UP, KEY_SPECIAL_PAGE_UP}",
                   "{KEY_SPECIAL_UP, KEY_SPECIAL_UP}", "event.value == value"),
    "escape-lost": ("layout", "[0x01] = 0x29,", "[0x01] = 0,", "INPUT_QUEUE_POP_OK"),
    "one-shift": ("ps2", "g_ps2.modifiers &= ~mask;", "g_ps2.modifiers = 0;",
                  "event.modifiers == modifiers"),
    "ps2-caps-repeat": ("caps", "if (!repeated) g_ps2.caps_lock", "g_ps2.caps_lock",
                        "event.value == value"),
    "usb-caps-repeat": ("caps", "if (caps && !kbd->caps_held)", "if (caps)",
                        "event.value == value"),
    "refresh-delay": ("repeat", "if (!key || contains(p->keys, key)) continue;",
                      "if (!key) continue;", "p.repeat_next_ms == 510"),
    "stale-modifiers": ("repeat", ".modifiers = p->modifiers, .repeated = 1",
                        ".modifiers = 0, .repeated = 1", "event.modifiers == modifiers"),
    "duplicate": ("repeat", "if (!contains(keys, key)) keys[i] = key;",
                  "keys[i] = key;", "INPUT_QUEUE_POP_EMPTY"),
    "slow-typematic": ("repeat", "REPEAT_RATE_MS = 30", "REPEAT_RATE_MS = 31",
                       "INPUT_QUEUE_POP_OK"),
    "abandoned-release": ("repeat", "p->repeat_active && !contains(keys, p->repeat_key)",
                          "p->repeat_active && !keys[0]", "!p.repeat_active"),
    "ignore-rollover": ("errors", "key <= 3 ||", "key == 3 ||", "!keyboard_usb_report"),
    "keep-invalid": ("errors", "*p = (keyboard_pressed_t){0};",
                     "p->repeat_key = 0;", "!p.modifiers"),
    "reuse-generation": ("sources", "generation = ++kbd->last_generation;",
                         "generation = 1;", "next > first"),
    "ignore-generation": ("sources", "ACQUIRE) == generation;", "ACQUIRE) != 0;",
                          "!keyboard_usb_detach(0, 1, first)"),
    "accept-detached": ("stale", "current(&g_usb_keys[event.controller][event.slot], event.generation)",
                        "event.generation != 0", "event.controller == hc"),
    "clear-siblings": ("sources", "~(UINT64_C(1) << slot)", "UINT64_C(0) << slot",
                       "event.controller == hc"),
    "fifo-loss": ("full", "if (!ok) { COUNT(usb_drops); return; }",
                  "if (!ok) return;", "d.usb_drops == 2"),
    "wrap-generation": ("bounds", "kbd->last_generation != UINT64_MAX",
                        "kbd->last_generation != UINT64_MAX - 2",
                        "!keyboard_usb_attach(2, 5)"),
}


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def campaign(output, host, unit, selector, cases, mutations, extra=()):
    out = output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL="C", TMPDIR=str(out),
               ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
               UBSAN_OPTIONS="halt_on_error=1")
    files = {unit, host, QUEUE, QUEUE.with_suffix(".h"), KEYBOARD, KEYBOARD.with_suffix(".h"),
             Path("kernel/src/core/input_event.h"), Path("kernel/src/core/interrupt_vectors.h"),
             Path("scripts/test-keyboard-hid.py"), *extra}

    def hashes():
        return {str(p): digest(ROOT / p) for p in sorted(files)}

    original = hashes()
    (out / "sources.json").write_text(json.dumps(original, indent=2) + "\n")
    text = (ROOT / unit).read_text()
    results = []

    def execute(name, command):
        proc = subprocess.run(list(map(str, command)), cwd=ROOT, capture_output=True,
                              text=True, timeout=60, env=env)
        (out / (name + ".out")).write_text(proc.stdout)
        (out / (name + ".err")).write_text(proc.stderr)
        row = {"name": name, "argv": proc.args, "exit": proc.returncode}
        (out / (name + ".json")).write_text(json.dumps(row, indent=2) + "\n")
        return proc

    def build(name, mode, source):
        binary = out / name
        command = ["gcc", "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
                   "-fno-pie", "-no-pie", "-ffunction-sections", "-fdata-sections",
                   "-Wl,--gc-sections", "-fno-builtin", "-fno-strict-aliasing", "-pthread",
                   "-DHOBBYOS_MAX_CPUS=2048u", "-DHOBBYOS_IRQ_LATENCY=0",
                   "-iquote", unit.parent, f'-D{selector}="{source}"', *MODES[mode],
                   host, QUEUE, "-o", binary]
        p = execute(name + "-build", command)
        if p.returncode or p.stderr:
            raise ValueError(f"{name} build failed {p.stderr[-1500:]}")
        return binary

    for mode in MODES:
        binary = build(mode, mode, ROOT / unit)
        for case in cases:
            p = execute(mode + "-" + case, [binary, case])
            if p.returncode or p.stdout != f"PASS {case}\n" or p.stderr:
                raise ValueError((mode, case, p.returncode, p.stdout, p.stderr[-1200:]))
            results.append({"mode": mode, "case": case, "result": "PASS"})

    for label, (case, before, after, witness) in mutations.items():
        if text.count(before) != 1:
            raise ValueError((label, "source drift", text.count(before)))
        source = out / (label + ".c")
        source.write_text(text.replace(before, after))
        binary = build(label, "normal", source)
        p = execute(label, [binary, case])
        if (p.returncode != -signal.SIGABRT or p.stdout or
                "Assertion" not in p.stderr or witness not in p.stderr):
            raise ValueError((label, "missing rejection", p.returncode, p.stdout, p.stderr[-1200:]))
        results.append({"mutant": label, "case": case, "result": "REJECTED",
                        "witness": witness, "sha256": digest(source)})
    if original != hashes():
        raise ValueError("source drift during execution")
    receipt = {"status": "PASS", "modes": list(MODES), "profiles": len(cases),
               "executions": len(cases) * len(MODES), "rejected": len(mutations), "runs": results}
    (out / "receipt.json").write_text(json.dumps(receipt, indent=2) + "\n")
    print(f"{host.stem} PASS {receipt['executions']} actual C runs, {len(mutations)} rejected mutants")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    campaign(parser.parse_args().output, Path("scripts/keyboard-hid-host.c"), KEYBOARD,
             "KEYBOARD_SOURCE", CASES, MUTATIONS)
