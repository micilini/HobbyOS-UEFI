#!/usr/bin/env python3
"""Exercise hub slot programming and command lifetime with simulated xHCI DMA and events."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import runpy
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = Path("kernel/src/drivers/usb/xhci/xhci.c")
HOST = Path("scripts/xhci-hub-context-host.c")
LIFE = Path("kernel/src/drivers/driver_lifecycle.c")
PARSER = Path("scripts/test-usb-enumeration.py")
MODES = {"normal": [], "ubsan": ["-fsanitize=undefined", "-fno-sanitize-recover=all"],
         "asan": ["-fsanitize=address", "-fno-omit-frame-pointer"]}
CASES = {"layout": 168, "invalid": 108, "interruptions": 44}
MUTATIONS = {
    "hub": ("layout", " | (1u << 26)", "", "input[offset] =="),
    "multi": ("layout", "0xf8ffffffu", "0xfaffffffu", "input[offset] =="),
    "stride": ("layout", "(caps & 4u) ? 16 : 8", "(caps & 4u) ? 8 : 16", "input[offset] =="),
    "tt": ("layout", "0xffc0ffffu", "0xffc00000u", "input[offset+2] =="),
    "latency": ("layout", "(uint32_t)tt_think_time << 16", "0u", "input[offset+2] =="),
    "ports": ("layout", "(uint32_t)ports << 24", "0u", "input[offset+1] =="),
    "version": ("layout", "version > 0x0095u", "version >= 0x0095u", "ring[0].Control =="),
    "state": ("layout", "input[1] = 1u;", "input[1] = 1u; input[11] = 2;", "input[w] == 0"),
    "disconnect": ("invalid", " && !pages->disconnected", "", "!xhci_configure_hub"),
    "before": ("interruptions", "if (xhci_hub_connection(hc, slot_id, activation) != connection)",
               "if (!activation)", "calls == (n >= COMMAND_ERROR)"),
    "after": ("interruptions", "xhci_hub_connection(hc, slot_id, activation) == connection;",
              "connection != 0;", "!xhci_configure_hub"),
    "result": ("interruptions", "== slot_id &&", "!= slot_id &&", "!xhci_configure_hub"),
}


def extract():
    source = (ROOT / SOURCE).read_text()
    function = runpy.run_path(str(ROOT / PARSER))["function"]
    end = source.index("} xhci_command_t;") + len("} xhci_command_t;")
    start = source.rindex("typedef struct {", 0, end)
    prefix = source[start:end] + "\nstatic xhci_command_t command_binding[XHCI_CONTROLLER_LIMIT];\n"
    names = ("xhci_enumeration_allowed", "xhci_publish_command_completion", "xhci_bind_command",
             "xhci_complete_command", "xhci_send_command_result", "xhci_send_command_wait", "xhci_hub_connection",
             "xhci_configure_hub")
    return prefix + "\n".join(function(source, name) for name in names)


def run(output):
    output = output.resolve()
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL="C", TMPDIR=str(output), ASAN_OPTIONS="detect_leaks=1:abort_on_error=1",
               UBSAN_OPTIONS="halt_on_error=1")
    files = [SOURCE, HOST, LIFE, PARSER, Path(__file__).resolve().relative_to(ROOT)]
    files.extend(sorted(p.relative_to(ROOT) for base in ("kernel", "shared") for p in (ROOT/base).rglob("*.h")))

    def inputs():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in files}

    def invoke(label, args, expected="", rejection=None):
        args = list(map(str, args))
        result = subprocess.run(args, cwd=ROOT, env=env, timeout=30, capture_output=True)
        (output / (label+".out")).write_bytes(result.stdout)
        (output / (label+".err")).write_bytes(result.stderr)
        (output / (label+".json")).write_text(json.dumps(dict(argv=args, exit=result.returncode))+"\n")
        if rejection is None:
            ok = result.returncode == 0 and not result.stderr and result.stdout == expected.encode()
        else:
            ok = (result.returncode == -signal.SIGABRT and not result.stdout and
                  b"Assertion" in result.stderr and rejection.encode() in result.stderr)
        if not ok:
            raise ValueError((label, result.returncode, result.stdout[:300], result.stderr[-1200:]))

    def build(label, mode, unit):
        flags = ["gcc", "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror", "-fno-pie", "-no-pie",
                 "-DHOBBYOS_MAX_CPUS=2048u", "-DHOBBYOS_IRQ_LATENCY=0", f'-DHUB_CONTEXT_UNIT="{unit}"']
        invoke(label+"-build", [*flags, *MODES[mode], HOST, LIFE, "-o", output/label])

    initial = inputs()
    (output/"sources.json").write_text(json.dumps(initial, indent=2)+"\n")
    unit = output/"context.actual.c"
    source = extract()
    unit.write_text(source)
    for mode in MODES:
        build(mode, mode, unit)
        for case, count in CASES.items():
            invoke(mode+"-"+case, [output/mode, case],
                   f"XHCI_HUB_CONTEXT case={case} controllers=4 cases={count} PASS\n")
    for name, (case, old, new, witness) in MUTATIONS.items():
        if source.count(old) != 1:
            raise ValueError(("mutation anchor", name))
        changed = output/(name+".c")
        changed.write_text(source.replace(old, new))
        label = "fault-"+name
        build(label, "normal", changed)
        invoke(label, [output/label, case], rejection=witness)
    if inputs() != initial:
        raise ValueError("inputs changed")
    result = dict(status="PASS", modes=list(MODES), cases=CASES, refused=list(MUTATIONS), hardware=False)
    (output/"results.json").write_text(json.dumps(result, indent=2)+"\n")
    print(f"xHCI hub context PASS {sum(CASES.values())} cases x {len(MODES)} builds, "
          f"{len(MUTATIONS)} refused mutations")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path, help="new directory for binaries and logs")
    run(parser.parse_args().output)
