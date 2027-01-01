#!/usr/bin/env python3
"""Exercise platform RX admission and H2 output without a UART or guest."""
import argparse
from io import BytesIO
import re
from hashlib import sha256
import json
import os
from pathlib import Path
import subprocess
import zlib

ROOT = Path(__file__).resolve().parents[1]


def check_wire(data, profile):
    """Independently check wire integrity, sequence ownership and the terminal refusal."""
    records = []
    for line in data.splitlines():
        if not line.startswith(b"@H2 "):
            continue
        body, _, crc = line.rpartition(b" ")
        assert crc == b"%08x" % zlib.crc32(body), line
        records.append(body.decode("ascii").split())
    kinds = [r[1] for r in records]
    assert kinds[:4] == ["B", "P", "H", "P"] and kinds[-5:] == ["S", "A", "R", "D", "E"]
    assert records[1] == records[3] and records[1][-1] == profile
    count = 0
    current = None
    for r in records[4:]:
        kind = r[1]
        if kind == "A":
            count += 1
            assert current is None and r[5] == str(count)
            current = r[2:6]
            payload = bytearray()
            blocks = 0
        elif kind == "S":
            assert current is None and r[5] == "0" and r[7:] == ["0", "0", "0", str(count), "0"]
        elif kind == "K":
            assert r[2:4] == current[:2] and r[5:] == ["0", "ESC", str(count)]
        else:
            assert r[2:6] == current
            if kind == "D":
                chunk = bytes.fromhex(r[8])
                assert r[6:8] == [str(blocks), str(len(chunk))]
                payload.extend(chunk)
                blocks += 1
            elif kind == "E":
                assert r[6:] == [str(int(r == records[-1])), str(blocks), str(len(payload)),
                                 "%08x" % zlib.crc32(payload), "0", str(count)]
                current = None
            elif kind == "Q":
                assert r[6:] == ["H2_MIGRATION_CONTROL_V1", "43", "8", "9"]
            else:
                assert kind == "R" and r[6:] == ["RESTART"]
    assert current is None and kinds.count("R") == kinds.count("S") == 1
    assert kinds.count("K") == (profile == "laboratory")
    assert kinds.count("Q") == (profile == "migration")


def check_churn(data, case):
    stream = BytesIO(data)
    header = stream.readline().decode("ascii").strip()
    ports, ns, samples = (int(item.split("=")[1]) for item in header.split())
    assert ports == (1 if case == "single" else 3)
    assert ns < 120_000_000_000 and samples > 50
    if ports > 1:
        assert ns >= 86_806 * 200_000 and samples > 8000
    reply = b"\r\n@H2 TEST\r\n"
    marker = b"[MEM][SUMMARY] PASS concurrent=1\r\n"
    reference = None
    for port in range(ports):
        size = int(stream.readline())
        raw = stream.read(size)
        assert len(raw) == size and raw.count(marker) == 1
        assert raw.count(reply) == (port == int(ports == 3))
        if reply in raw:
            assert marker+reply in raw
        wire = raw.replace(reply, b"")
        if reference is None:
            reference = wire
        assert wire == reference
    assert not stream.read()
    prefix = b"[TASKMANTEST][CHURN_STACK_BEGIN] rounds=512\r\n"
    assert reference.startswith(prefix)
    payload, sep, end = reference[len(prefix):].partition(b"[TASKMANTEST][CHURN_STACK_END] ")
    payload = payload.replace(marker, b"")
    assert sep and end == (b"alloc=512 retire=512 bytes=%u crc=%08x errors=0\r\n" %
                           (len(payload), zlib.crc32(payload)))
    lines = re.findall(rb"\r\n(\[STACK_GUARD\]\[[A-Z]+\] [^\r\n]+)\r\n", payload)
    assert len(lines) == 1024 and sum(map(len,lines)) + 4*1024 == len(payload)
    for i, line in enumerate(lines):
        body, _, crc = line.rpartition(b" crc=")
        assert crc == b"%08x" % zlib.crc32(body)
        event = b"ALLOC" if i % 32 < 16 else b"RETIRE"
        assert body.startswith(b"[STACK_GUARD][%s] slot=%u " % (event,8200+i%16))
        assert b" request=%u " % (i+1) in body
    print(case, header, "wire_crc=%08x" % zlib.crc32(payload), flush=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", required=True, type=Path)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1",
               PYTHONDONTWRITEBYTECODE="1")
    inputs = ["makefile", "scripts/serial-platform-host.c", "scripts/test-serial-platform.py",
              "kernel/src/shell/serial_console.c", "kernel/src/shell/shell.c",
              "kernel/src/core/input_router.c", "kernel/src/shell/commands/cmd_tasktest.c",
              "kernel/src/shell/commands/cmd_taskmantest.c"]
    inputs += ["kernel/src/drivers/serial.c", "scripts/serial-churn-host.c", "kernel/src/memory/stack_test.c"]
    inputs += sorted(str(p.relative_to(ROOT)) for p in (ROOT/"kernel").rglob("*.h"))

    def snapshot():
        return {p: sha256((ROOT/p).read_bytes()).hexdigest() for p in inputs}

    before = snapshot()
    (out/"inputs.json").write_text(json.dumps(before, indent=2) + "\n")

    def run(label, args, allowed=True):
        p = subprocess.run(args, cwd=ROOT, capture_output=True, env=env, timeout=90)
        (out/(label+".out")).write_bytes(p.stdout)
        (out/(label+".err")).write_bytes(p.stderr)
        (out/(label+".json")).write_text(json.dumps(dict(argv=args, exit=p.returncode)) + "\n")
        assert (p.returncode == 0 and not p.stderr) if allowed else (
            p.returncode == 2 and b"***" in p.stderr), (label, p.stderr[-1000:])
        print(label, "PASS" if allowed else "REFUSED", flush=True)
        return p.stdout

    make = ["make", "-n", "artifacts/build/serial-profile"]
    config = {"SERIAL_PLATFORM_CONTROL": 1, "SELFTEST": 1, "SERIAL_CONSOLE": 1}
    variants = {"laboratory": {}, "migration": {"SCALING_PROBE": 1, "LOCK_VALIDATOR": 1}}
    for name, changes in variants.items():
        run("make-"+name, make+[f"{k}={v}" for k, v in (config | changes).items()])
    invalid = {"SELFTEST": 0, "SERIAL_CONSOLE": 0, "SERIAL_PLATFORM_CONTROL": 2,
               "SERIAL_PROOF_CONTROL": 1, "SERIAL_WORKLOAD_CONTROL": 1, "IRQ_LATENCY": 1,
               "MEASUREMENT_PLAN": 1, "SELFTEST_AUTORUN": 1, "INPUT_TIMING": 1,
               "BACKGROUND_PROBE": 1, "CONCURRENCY_MEASURE": 1, "TSC_CLOCK_TEST": 1,
               "FORMAT_TEST": 1, "ASSERT_TEST": 1, "ARCH_TEST": 1}
    for key, value in invalid.items():
        flags = config | {key: value}
        run("deny-"+key, make+[f"{k}={v}" for k, v in flags.items()], False)

    cc = ["gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-g", "-O2", "-no-pie",
          "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-DHOBBYOS_SELFTEST=1",
          "-DHOBBYOS_IRQ_LATENCY=0", "-DHOBBYOS_SERIAL_CONSOLE=1", "-DHOBBYOS_SERIAL_PLATFORM_CONTROL=1",
          "-DHOBBYOS_SERIAL_IO=0x2f8", "-DHOBBYOS_SERIAL_BUILD=0x12345678",
          "scripts/serial-platform-host.c", "kernel/src/shell/commands/cmd_tasktest.c"]
    for profile in variants:
        flags = [] if profile == "laboratory" else ["-DHOBBYOS_SCALING_PROBE=1", "-DHOBBYOS_LOCK_VALIDATOR=1"]
        reference = None
        for mode, opts in [("normal", []), ("ubsan", ["-fsanitize=undefined", "-fno-sanitize-recover=all"]),
                           ("asan", ["-fsanitize=address", "-fno-omit-frame-pointer"])]:
            label = f"{profile}-{mode}"
            binary = str(out/label)
            run(label+"-compile", cc+flags+opts+["-o", binary])
            wire = run(label, [binary])
            check_wire(wire, profile)
            assert reference is None or wire == reference
            reference = wire
    driver = (ROOT/"kernel/src/drivers/serial.c").read_text()
    for old, new in [
        ('__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));', 'host_outb(port,val);'),
        ('__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));', 'ret=host_inb(port);'),
    ]:
        assert driver.count(old) == 1
        driver = driver.replace(old, new)
    actual = out/"churn-driver.c"
    actual.write_text(driver)
    options = [x for x in cc if x not in ("scripts/serial-platform-host.c", "-DHOBBYOS_SERIAL_IO=0x2f8")]
    options += ["-DHOBBYOS_SERIAL_IO=0x40c0", "-pthread", "-Ikernel/src/drivers",
                f'-DSERIAL_ACTUAL_SOURCE="{actual}"', "scripts/serial-churn-host.c", "kernel/src/memory/stack_test.c"]
    captures = {}
    for mode, opts in [("normal", []), ("ubsan", ["-fsanitize=undefined", "-fno-sanitize-recover=all"]),
                       ("asan", ["-fsanitize=address", "-fno-omit-frame-pointer"])]:
        name = "churn-"+mode
        binary = str(out/name)
        run(name+"-compile", options+opts+["-o", binary])
        for case in ("single", "three", "slow", "fast"):
            data = run(name+"-"+case, [binary,case])
            check_churn(data,case)
            assert captures.setdefault(case,data) == data
    assert before == snapshot()
    print("PASS platform H2 hosted controls")


if __name__ == "__main__":
    main()
