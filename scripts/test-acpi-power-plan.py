#!/usr/bin/env python3
"""Validate the passive power plan, including PM1 and hardware-reduced S5."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shlex
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
ACPI = "kernel/src/acpi/"
HOST = "scripts/acpi-power-plan-host.c"
UNITS = [HOST, ACPI+"sleep.c", ACPI+"aml_static.c"]
MODES = {"normal": [], "ubsan": ["-fsanitize=undefined", "-fno-sanitize-recover=all"],
         "asan": ["-fsanitize=address", "-fno-omit-frame-pointer"]}
S5 = b"\x08_S5_\x12\x06\x02\x0a\x05\x0a\x06"


def fixture(*, copies=1, size=276, length=None, rev=6, boot=2, flags=1024,
            reset=0xcf9, value=15, smi=0xb2, enable=0xa1, a=0x604, b=0x704,
            xa=None, xb=None, width=2, tables=(S5,), incomplete=False,
            reset_status="ok", control="ok", command=None, kbd="ok", sleep="ok",
            types=(5, 6), sc=(0,)*5, ss=(0,)*5, patches=()):
    # Independent wire layout from the FADT byte offsets, not a ctypes mirror.
    f = bytearray(276)
    struct.pack_into("<4sIB", f, 0, b"FACP", size if length is None else length, rev)
    struct.pack_into("<IB", f, 48, smi, enable)
    struct.pack_into("<II", f, 64, a, b)
    f[89] = width
    struct.pack_into("<H", f, 109, boot)
    struct.pack_into("<I", f, 112, flags)
    struct.pack_into("<BBBBQB", f, 116, 1, 8, 0, 1, reset, value)
    struct.pack_into("<BBBBQ", f, 172, 1, 16, 0, 2, a if xa is None else xa)
    struct.pack_into("<BBBBQ", f, 184, 1, 16, 0, 2, b if xb is None else xb)
    struct.pack_into("<BBBBQ", f, 244, *sc)
    struct.pack_into("<BBBBQ", f, 256, *ss)
    for fmt, offset, *values in patches:
        struct.pack_into("<"+fmt, f, offset, *values)
    f[9] = -sum(f[:size]) & 255
    data = struct.pack("<IIII", copies, size, len(tables), incomplete)+f[:size]
    data += b"".join(struct.pack("<I", len(t))+t for t in tables)

    reduced = bool(flags & (1 << 20) and copies == 1 and
                   116 <= (size if length is None else length) <= size)
    if command is None:
        command = "unsupported" if reduced else control
    if reset_status != "ok":
        reset = value = 0
    if control != "ok" or reduced:
        a = b = 0
    else:
        a, b = a or xa or 0, b or xb or 0
    if command != "ok":
        smi = enable = 0
    if sleep != "ok":
        types = (0, 0)
    usable = int(sleep == control == "ok")
    pair = reduced and control == "ok"
    ports = tuple(g[4] if pair and g[0] == 1 else 0 for g in (sc, ss))
    memory = tuple(g[4] if pair and g[0] == 0 else 0 for g in (sc, ss))
    line = (f"reset={reset_status}:{reset:04x}:{value:02x} control={control}:{a:04x}:{b:04x} "
            f"smi={command}:{smi:04x}:{enable:02x} i8042={kbd} "
            f"reduced={int(reduced)}:{ports[0]:04x}:{ports[1]:04x} "
            f"memory={memory[0]:016x}:{memory[1]:016x} "
            f"s5={sleep}:{types[0]}:{types[1]} usable={usable}\n")
    return data, line


def reduced_cases():
    def byte(port):
        return (1, 8, 0, 1, port)

    def pair(**options):
        defaults = dict(flags=1024 | (1 << 20), sc=byte(0x815), ss=byte(0x816))
        return fixture(**(defaults | options))

    yield "classic-ignore-reduced", fixture(sc=byte(0xcf9), ss=byte(0x60))
    yield "reduced-pair", pair()
    sc = (0, 8, 0, 0, 0x100000815)
    ss = (0, 8, 0, 1, 0x200000815)
    for m, io in (("sc", "ss"), ("ss", "sc")):
        for name, gas, reason in (
                ("valid", sc, "ok"),
                ("same-number", (0,8,0,1,0x815), "ok"),
                ("zero", (0,8,0,1,0), "bad_address"),
                ("wide", (0,8,0,1,1 << 52), "bad_address"),
                ("offset", (0,8,1,1,0x100000815), "bad_width"),
                ("width", (0,16,0,1,0x100000815), "bad_width"),
                ("word", (0,8,0,2,0x100000815), "bad_access")):
            yield f"mixed-{m}-{name}", pair(**{m:gas, io:byte(0x815)}, control=reason)
        yield f"mixed-{m}-incomplete", pair(**{m:sc}, incomplete=True, sleep="incomplete")
        yield f"mixed-{m}-conflict", pair(**{m:sc, io:byte(0xb2)}, control="conflict")
        yield f"mixed-{m}-bad-port", pair(**{m:sc, io:byte(0x10000)}, control="bad_port")
        yield f"mixed-{m}-mmio-conflict", pair(**{m:sc}, control="conflict",
            patches=[("BBBBQ", 208, 0, 32, 0, 3, sc[4]-3)])
    yield "reduced-memory-pair", pair(sc=sc, ss=ss)
    yield "reduced-memory-incomplete", pair(sc=sc, ss=ss, incomplete=True, sleep="incomplete")
    yield "reduced-memory-collision", pair(sc=sc, ss=sc, control="conflict")
    yield "reduced-memory-shift", pair(sc=sc, ss=(0, 8, 1, 0, 0x400), control="bad_width")
    yield "reduced-memory-wide", pair(sc=sc, ss=(0, 8, 0, 1, 1 << 52), control="bad_address")
    yield "reduced-memory-access", pair(sc=sc, ss=(0, 8, 0, 2, 0x400), control="bad_access")
    yield "reduced-only", pair(a=0, b=0, width=0, smi=0, enable=0, rev=5, size=268)
    yield "reduced-old", pair(rev=4, control="unsupported")
    yield "reduced-no-aml", pair(tables=(), sleep="absent")
    yield "reduced-incomplete-aml", pair(incomplete=True, sleep="incomplete")
    yield "reduced-last", pair(ss=byte(0xffff))
    yield "reduced-alias", pair(ss=byte(0x815), control="conflict")
    yield "reduced-mixed-alias", pair(sc=(0,)*5, ss=byte(0xb2), control="conflict")
    yield "reduced-mixed-width", pair(sc=(0,)*5, ss=(1, 32, 0, 1, 0x900), control="bad_width")
    yield "reduced-bad-extent", pair(size=267, length=268, reset_status="truncated",
                                      control="truncated", kbd="truncated")
    yield "reduced-partial-reset", pair(size=256, sc=byte(0xcf9), reset_status="conflict",
                                         control="truncated")
    for n in (244, 245, 255, 256, 257, 267, 268, 269, 275):
        yield f"reduced-end-{n}", pair(size=n, control="truncated" if n < 268 else "ok")
    for field in ("sc", "ss"):
        for label, gas, reason in [
                ("absent", (0,)*5, "unsupported"), ("zero", byte(0), "bad_port"),
                ("high", byte(0x100000815), "bad_port"), ("width", (1, 16, 0, 1, 0x900), "bad_width"),
                ("offset", (1, 8, 1, 1, 0x900), "bad_width"), ("word", (1, 8, 0, 2, 0x900), "bad_access"),
                ("mmio", (0, 8, 0, 1, 0x900), "ok"), ("pci", (2, 8, 0, 1, 0x900), "unsupported"),
                ("smi", byte(0xb2), "conflict"), ("implicit", (1, 8, 0, 0, 0x900), "ok")]:
            yield f"reduced-{field}-{label}", pair(**{field:gas}, control=reason)
        for port in (0x60, 0x64, 0xcf9):
            yield f"reduced-{field}-{port:x}", pair(**{field:byte(port)}, control="conflict",
                reset_status="conflict" if port == 0xcf9 else "ok", kbd="ok" if port == 0xcf9 else "conflict")
    # Put the final byte of every fixed block on a sleep port. Test both
    # declarations independently, including disagreeing PM1 addresses.
    lengths = (4, 4, 2, 2, 1, 4, 16, 8)
    for i, length in enumerate(lengths):
        width = ("B", (88, 88, 89, 89, 90, 91, 92, 93)[i], length)
        legacy = ("I", 56 + i*4, 0x816 - length)
        extended = ("BBBBQ", 148 + i*12, 1, length*8, 0, 0, 0x817 - length)
        yield f"reduced-legacy-{i}", pair(patches=[width, legacy], control="conflict")
        yield f"reduced-extended-{i}", pair(patches=[width, extended], control="conflict")
    yield "reduced-adjacent", pair(patches=[("I", 76, 0x811), ("B", 91, 4)])
    yield "reduced-mmio-disjoint", pair(patches=[("BBBBQ", 148, 0, 32, 0, 0, 0x815)])


def fixed_alias_cases():
    """A conflict disables only users of the affected I/O range."""
    # FADT indices of event, PM2, timer and GPE blocks. Put the last byte
    # of the block on each consumer, and the first byte on PM1's high byte.
    for index, width_at, size in ((0,88,4), (1,88,4), (4,90,1), (5,91,4), (6,92,16), (7,93,8)):
        for port, result in [
                (0x604, dict(control="conflict")), (0x605, dict(control="conflict")),
                (0x704, dict(control="conflict")), (0x705, dict(control="conflict")),
                (0xcf9, dict(reset_status="conflict")), (0xb2, dict(command="conflict")),
                (0x60, dict(kbd="conflict")), (0x64, dict(kbd="conflict")),
                (0x603, {}), (0x606, {})]:
            base = port if port in (0x605,0x705,0x606) else port + 1 - size
            width = ("B", width_at, size)
            legacy = ("I", 56 + index*4, base)
            extended = ("BBBBQ", 148 + index*12, 1, size*8, 0, 0, base)
            for kind, declaration in (("legacy",legacy), ("extended",extended)):
                yield f"alias-{kind}-{index}-{port:x}", fixture(patches=[width,declaration], **result)
        # Exact-sized views stop just before or just after the last GAS byte.
        # A complete legacy declaration still counts with a partial GAS.
        start = 148 + index*12
        ext = ("BBBBQ", start, 1, size*8, 0, 0, 0xcf9)
        yield f"alias-short-{index}", fixture(size=start+11, patches=[ext])
        yield f"alias-full-{index}", fixture(size=start+12, patches=[ext], reset_status="conflict")
        yield f"alias-disagree-{index}", fixture(
            patches=[("I",56+index*4,0x605),ext], control="conflict", reset_status="conflict")

    yield "alias-mmio", fixture(patches=[("BBBBQ",208,0,32,0,3,0x604)])
    yield "alias-high-address", fixture(patches=[("BBBBQ",208,1,32,0,3,0x100000604)])
    yield "alias-last-port", fixture(reset=0xffff, patches=[("I",76,0xfffc)], reset_status="conflict")
    yield "alias-no-wrap", fixture(a=1, patches=[("I",76,0xffff)])
    yield "alias-min-width", fixture(patches=[("I",76,0x601)], control="conflict")
    yield "alias-bad-pm1-length", fixture(width=4, reset=0x606, control="bad_width", reset_status="conflict")
    yield "alias-bad-pm1-gas", fixture(reset=0x606, patches=[("BBBBQ",172,1,32,0,3,0x604)],
                                       control="bad_width", reset_status="conflict")
    yield "alias-split-word", fixture(reset=0x607, patches=[("BBBBQ",172,1,16,8,2,0x604)],
                                      control="bad_width", reset_status="conflict")
    yield "alias-reset-into-control", fixture(reset=0x603, patches=[("B",117,16)],
                                              reset_status="bad_width", control="conflict")
    yield "alias-reset-into-smi", fixture(reset=0xb1, patches=[("B",119,2)],
                                          reset_status="bad_access", command="conflict")
    yield "alias-reset-into-keyboard", fixture(reset=0x63, patches=[("B",118,8)],
                                               reset_status="bad_width", kbd="conflict")
    yield "alias-wide-keyboard", fixture(reset=0x64, patches=[("B",117,16)],
                                         reset_status="bad_width", kbd="conflict")
    yield "alias-8042-blocked", fixture(reset=0x64, value=0xfe, patches=[("I",76,0x60)],
                                        reset_status="conflict", kbd="conflict")
    yield "alias-reduced-other", fixture(flags=1024 | (1 << 20), sc=(1,8,0,1,0x815),
                                         ss=(1,8,0,1,0x816), patches=[("I",76,0xcf8),("I",72,0x64)],
                                         kbd="conflict", reset_status="conflict")


def cases():
    yield from reduced_cases()
    yield from fixed_alias_cases()
    yield "valid", fixture()
    yield "smi-absent", fixture(smi=0, enable=0, command="absent")
    yield "enable-absent", fixture(enable=0, command="not_advertised")
    yield "smi-last", fixture(smi=0xffff, enable=255)
    yield "reset-last", fixture(reset=0xffff)
    yield "control-last", fixture(b=0xfffe)
    yield "control-past", fixture(a=0xffff, control="bad_port")
    yield "gas-past", fixture(a=0, xa=0x100000604, control="bad_port")
    yield "gas-only", fixture(a=0, xa=0x604, b=0, xb=0x704)
    yield "legacy-only", fixture(xa=0, xb=0)
    yield "no-pm1a", fixture(a=0, control="absent")
    yield "no-pm1b", fixture(b=0)
    yield "reduced", fixture(flags=1024 | (1 << 20), control="bad_address")
    yield "pm1-length", fixture(width=4, control="bad_width")
    yield "reset-absent", fixture(flags=0, reset_status="not_advertised")
    yield "reset-high", fixture(reset=0x100000064, reset_status="bad_port")
    yield "reset-data-port", fixture(reset=0x60, reset_status="conflict", kbd="conflict")
    yield "reset-8042", fixture(reset=0x64, value=0xfe)
    yield "reset-8042-missing", fixture(boot=1, reset=0x64, value=0xfe,
                                       kbd="not_advertised", reset_status="not_advertised")
    yield "reset-smi", fixture(reset=0xb2, command="conflict", reset_status="conflict")
    yield "reset-gas-disagreement", fixture(xa=0xcf8, control="conflict", reset_status="conflict")
    yield "pm1b-conflict", fixture(b=0x605, control="conflict")
    yield "pm1a-adjacent", fixture(smi=0x606)
    yield "pm1b-adjacent", fixture(smi=0x703)
    yield "pm1-no-truncation", fixture(a=0x10064, xa=0, control="bad_port")
    for n in (0, 0x10000, 0x10064, 0x100b2, 0xffffffff):
        yield f"smi-{n:x}", fixture(smi=n, command="bad_port")
    for n in (0x604, 0x605, 0x704, 0x705):
        yield f"smi-alias-{n:x}", fixture(smi=n, control="conflict")
        yield f"reset-alias-{n:x}", fixture(reset=n, control="conflict", reset_status="conflict")
    for n in (0x60, 0x64):
        yield f"smi-kbd-{n:x}", fixture(smi=n, command="conflict", kbd="conflict")
        for first in (n-1, n):
            for block in ("a", "b"):
                yield f"control-{block}-{first:x}", fixture(**{block:first},
                                                           control="conflict", kbd="conflict")
    for rev in (1, 2, 3, 6):
        for bits in (0, 1, 2, 3, 0xfffd, 0xffff):
            kbd = "unsupported" if rev < 3 else ("ok" if bits & 2 else "not_advertised")
            yield f"rev-{rev}-arch-{bits:x}", fixture(rev=rev, boot=bits, kbd=kbd,
                                                       reset_status="unsupported" if rev < 2 else "ok")
    for count, reason in [(0, "absent"), (2, "conflict")]:
        yield "tables-"+reason, fixture(copies=count, reset_status=reason, control=reason, kbd=reason)
    for n in (0, 7, 47, 48, 49, 51, 52, 53, 108, 109, 110, 111, 112, 113, 115):
        yield f"short-{n}", fixture(size=n, reset_status="truncated", control="truncated",
                                    kbd="truncated")
    for n in (116, 117, 127, 128, 129, 172, 173, 183, 184, 185, 195, 196):
        partial = 172 < n < 184 or 184 < n < 196
        yield f"end-{n}", fixture(size=n, reset_status="truncated" if n < 129 else "ok",
                                  control="truncated" if partial else "ok")
    for mapped, advertised in ((116, 117), (128, 129), (196, 115), (276, 0xffffffff)):
        yield f"length-{mapped}", fixture(size=mapped, length=advertised, reset_status="truncated",
                                          control="truncated", kbd="truncated")
    yield "ssdt", fixture(tables=(b"", S5))
    yield "s5-zero", fixture(tables=(b"\x08_S5_\x12\x06\x04\0\0\0\0",), types=(0, 0))
    yield "s5-missing", fixture(tables=(), sleep="absent")
    yield "s5-conflict", fixture(tables=(S5, S5[:-1]+b"\x07"), sleep="conflict")
    yield "s5-incomplete", fixture(incomplete=True, sleep="incomplete")
    yield "s5-invalid", fixture(tables=(S5[:-1]+b"\x08",), sleep="invalid")
    yield "s5-method", fixture(tables=(b"\x14\x08_S5_\0\xa4\0",), sleep="unsupported")


def snapshots(directory):
    """Replay boot tables and then, separately, host-loaded AML blocks.

    Physical addresses are synthetic and file numbering is the replay order.
    A snapshot cannot establish completeness of the firmware namespace.
    """
    def load(path, tag):
        with path.open("rb") as reader:
            raw = reader.read((1 << 20) + 1)
        if (len(raw) < 36 or len(raw) > 1 << 20 or raw[:4] != tag or
                int.from_bytes(raw[4:8], "little") != len(raw) or sum(raw) % 256):
            raise ValueError(f"invalid table {path.name}")
        digests[str(path.relative_to(directory))] = hashlib.sha256(raw).hexdigest()
        return raw

    def aml_files(folder):
        numbered = {}
        for path in folder.glob("SSDT*"):
            suffix = path.name[4:]
            if suffix and not re.fullmatch("[1-9][0-9]{0,3}", suffix):
                raise ValueError(f"invalid SSDT name {path.name}")
            index = int(suffix or "1")
            if index in numbered:
                raise ValueError("ambiguous SSDT index")
            numbered[index] = path
        return [numbered[i] for i in sorted(numbered)]

    digests = {}
    if {p.name for p in directory.glob("FACP*")} != {"FACP"} or \
       {p.name for p in directory.glob("DSDT*")} != {"DSDT"}:
        raise ValueError("a single FACP and DSDT are required")
    fadt = load(directory/"FACP", b"FACP")
    if not 116 <= len(fadt) <= 4096:
        raise ValueError("unsupported snapshot FADT length")
    blocks = [load(directory/"DSDT", b"DSDT")[36:]]
    for role, folder in [("boot", directory), ("with-dynamic", directory/"dynamic")]:
        paths = aml_files(folder)
        if role == "with-dynamic" and not paths:
            break
        if len(paths) + len(blocks) > 257:
            raise ValueError("snapshot exceeds the AML block budget")
        for path in paths:
            blocks.append(load(path, b"SSDT")[36:])
            if sum(map(len, blocks)) > 4 << 20:
                raise ValueError("snapshot exceeds the AML byte budget")
        data = struct.pack("<IIII", 1, len(fadt), len(blocks), 0) + fadt
        data += b"".join(struct.pack("<I", len(block)) + block for block in blocks)
        yield role, (data, dict(digests))


def run(out, tables=None):
    out = out.resolve()
    out.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL="C", TMPDIR=str(out), ASAN_OPTIONS="detect_leaks=1:halt_on_error=1",
               UBSAN_OPTIONS="halt_on_error=1")
    commands = []

    def save(name, data):
        (out/name).write_text(json.dumps(data, indent=2)+"\n")

    def execute(label, args, data=b""):
        argv = list(map(str, args))
        r = subprocess.run(argv, cwd=ROOT, env=env, input=data, capture_output=True, timeout=20)
        (out/(label+".out")).write_bytes(r.stdout)
        (out/(label+".err")).write_bytes(r.stderr)
        commands.append(dict(label=label, argv=argv, exit=r.returncode))
        if r.returncode or r.stderr:
            save("commands.json", commands)
            raise ValueError((label, r.returncode, r.stderr[-800:]))
        return r.stdout.decode("ascii")

    flags = ["gcc", "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wundef", "-fno-pie",
             "-fno-builtin", "-DHOBBYOS_MAX_CPUS=2048u", "-DHOBBYOS_DEBUG_ASSERT=0"]
    deps = execute("deps", [*flags, "-MM", *UNITS, ACPI+"acpi.c"])
    files = {str(Path(__file__).resolve().relative_to(ROOT))}
    for line in deps.replace("\\\n", " ").splitlines():
        files.update(str((ROOT/p).resolve().relative_to(ROOT)) for p in shlex.split(line.split(":", 1)[1]))

    def hashes():
        return {p:hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sorted(files)}

    initial = hashes()
    save("inputs.json", initial)
    for name, symbol in [("acpi", "init_acpi"), ("sleep", "acpi_power_discover")]:
        obj = out/(name+".o")
        execute(name+"-build", [*flags, "-ffreestanding", "-mno-red-zone", "-mgeneral-regs-only",
                                 "-mcmodel=kernel", "-fno-pic", "-c", ACPI+name+".c", "-o", obj])
        symbols = execute(name+"-symbols", ["nm", obj])
        code = execute(name+"-assembly", ["objdump", "-d", "--no-show-raw-insn", obj])
        if "acpi_enable_mode" in symbols or " T "+symbol+"\n" not in symbols or re.search(
                r"^\s*[0-9a-f]+:\s+(?:in|out)[bwl]?\b", code, re.M):
            raise ValueError(("unexpected power I/O or missing implementation", name))
    # Captured tables stay private. Record only their ordered SHA-256
    # identities, the reader verdicts and the three-build comparison.
    saved = dict(snapshots(tables)) if tables else {}
    reports = {}
    tests = list(cases())
    if len({label for label, _ in tests}) != len(tests):
        raise ValueError("duplicate input")
    for case, (data, expected) in tests:
        (out/(case+".bin")).write_bytes(data)
        (out/(case+".expected")).write_text(expected)
    for mode, opts in MODES.items():
        binary = out/mode
        execute(mode+"-build", [*flags, "-no-pie", "-g", *opts, *UNITS, "-o", binary])
        for case, (data, expected) in tests:
            raw = execute(mode+"-"+case, [binary], data)
            if raw != expected:
                save("commands.json", commands)
                raise ValueError((mode, case, raw, expected))
        for role, (payload, digests) in saved.items():
            raw = execute(mode+"-snapshot-"+role, [binary, "--snapshot"], payload)
            if role in reports and reports[role]["result"] != raw:
                raise ValueError("snapshot verdict changed between builds")
            reports[role] = dict(tables=digests, result=raw)
    if hashes() != initial or (tables and saved != dict(snapshots(tables))):
        raise ValueError("inputs changed")
    if reports:
        save("snapshots.json", reports)
        for role, report in reports.items():
            print("OBSERVED", role, report["result"].splitlines()[-1])
    save("commands.json", commands)
    save("receipt.json", dict(status="PASS_ACPI_POWER_PLAN", modes=MODES, cases=len(tests),
                              executions=len(tests)*len(MODES), inputs=initial, hardware=False))
    print("PASS_ACPI_POWER_PLAN", len(tests), "cases x", len(MODES), "builds")


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--output", type=Path, required=True, help="new directory for logs and inputs")
    parser.add_argument("--saved-acpi", type=Path,
                        help="optional saved ACPI table directory (FACP, DSDT, SSDT*, dynamic/)")
    args = parser.parse_args()
    run(args.output, args.saved_acpi)
