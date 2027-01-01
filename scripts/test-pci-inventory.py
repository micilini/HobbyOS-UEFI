#!/usr/bin/env python3
"""Exercise the production PCI scanner on sparse synthetic ECAM and MCFG inputs."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
BASE = 0xe0000000
DRIVERS = Path("kernel/src/drivers")
C_FILES = [Path("scripts/pci-inventory-host.c"), DRIVERS/"pci.c", DRIVERS/"pci_ecam.c",
           DRIVERS/"pci_descriptors.c", DRIVERS/"pci_dma.c", DRIVERS/"device_registry.c"]
FORMATTER = Path("kernel/src/libc/string.c")


def table(entries, checksum=True):
    raw = bytearray(44)
    raw.extend(b"".join(struct.pack("<QHBBI", base, segment, start, end, 0)
                         for base, segment, start, end in entries))
    struct.pack_into("<4sIB", raw, 0, b"MCFG", len(raw), 1)
    raw[9] = (int(not checksum) - sum(raw)) & 255
    return bytes(raw)


def address(bus, slot, fn):
    return BASE + (bus << 20) + (slot << 15) + (fn << 12)


def fixture(case):
    links, devices, rows, expected, resources = [], [], [], [], {}
    fault, apic, omitted, reads = "ok", 7, 0, None

    def add(entries, decisions, pa=None, checksum=True):
        raw = table(entries, checksum)
        pa = pa or 0x10000 + 0x4000*len(links)
        for j, result in enumerate(decisions):
            decision, _, scan = result.partition("/")
            full = decision not in ("acpi_rejected", "no_space")
            rows.append(dict(table_index=len(links), table=pa, length=len(raw),
                             entry_index=j if full else 0xffffffff,
                             entry=pa+44+16*j if full else 0,
                             acpi="ok" if checksum else "checksum", decision=decision,
                             scan=scan or ("complete" if decision == "ready" else "skipped")))
            if full:
                base, segment, start, end = entries[j]
                rows[-1].update(base=base, segment=segment, start=start, end=end)
                if decision == "ready":
                    rows[-1].update(first=base+(start << 20), bytes=(end-start+1) << 20)
        links.append((pa, raw))

    def dev(bus, slot=0, fn=0, vendor=0x8086, device=0x1234, multi=False,
            visible=True, xhci="none", msi="none", msi64=True, cap=0x58,
            mmio=None, span=1 << 20):
        cfg = bytearray(256)
        struct.pack_into("<HH", cfg, 0, vendor, device)
        cfg[14] = 0x80 if multi else 0
        cfg[11] = 2
        action, aperture, bars = 0, 0, "none"
        if xhci != "none":
            cfg[9:12] = bytes((0x30, 3, 12))
            struct.pack_into("<HH", cfg, 4, 0x401, 0xf010)
            bar = 1
            if xhci == "invalid_bar":
                bars = "0:io@0x0"
            else:
                aperture = mmio if mmio is not None else (0x1a0000000 if msi64 else 0xa0000000)
                bar = aperture | (4 if msi64 else 0)
                bars = f"0:mmio{64 if msi64 else 32}@0x{aperture:x}"
                if xhci == "controller_limit":
                    aperture = 0
            struct.pack_into("<Q", cfg, 16, bar)
            cfg[0x34] = 0x40
            cfg[0x40:0x43] = bytes((0x10, cap, 1))
            struct.pack_into("<H", cfg, 0x48, 0x801)
            if cap:
                cfg[cap] = 5
                cfg[cap+2] = 0x81 if msi64 else 1
            if "pvm" in case:
                cfg[cap+3] = 1
                mask = cap + (16 if msi64 else 12)
                if mask <= 252:
                    struct.pack_into("<I", cfg, mask, 0xfffffffe | int(case.endswith("-masked")))
                if mask <= 248:
                    struct.pack_into("<I", cfg, mask+4, 0x01020304)
            if case in ("life-legacy", "life-conventional"):
                cfg[0x34] = cap
                cfg[0x40:0x50] = bytes(16)
                cfg[0x48] = 1
                if not cap:
                    cfg[6] &= ~0x10
            if case in ("life-msix", "life-verify", "irq-msix-active", "irq-poll-msix"):
                cfg[0x59] = 0x70
                cfg[0x70] = 0x11
                if case == "irq-msix-active":
                    cfg[0x73] = 0x80
            if case in ("irq-poll-pin", "irq-msi-pin", "irq-intx-refused"):
                cfg[0x3d], cfg[5] = 1, 0
            if xhci in ("started", "start_failed"):
                action = (3 if msi64 else 2) if msi == "prepared" else 1
        if case == "resources":
            cfg[0x3c:0x3e] = bytes((11, 4))
            cfg[14] = slot
            struct.pack_into("<6I", cfg, 0x10, 0x4001, 0xabcd0008, 4, 1, 0x80000000, 4)
            bars = ("0:io@0x4000,1:mmio32@0xabcd0000,2:mmio64@0x100000000,"
                    "4:mmio32@0x80000000,5:invalid@0x4", "0:io@0x4000,1:mmio32@0xabcd0000",
                    "0:io@0x4000", "none")[slot]
        if xhci != "none" and case == "bar-ecam":
            struct.pack_into("<Q", cfg, 0x10, BASE)
            bars, aperture = "0:mmio32@0xe0000000", BASE
        if xhci != "none" and case == "bar-ram":
            struct.pack_into("<Q", cfg, 0x10, 0x200000)
            bars = "0:mmio32@0x200000"
        if case == "cycle":
            cfg[6], cfg[0x34], cfg[0x40], cfg[0x41] = 16, 0x40, 1, 0x40
        pa = address(bus, slot, fn)
        devices.append(struct.pack("<QI", pa, action) + cfg)
        if visible:
            expected.append(dict(bdf=f"0000:{bus:02x}:{slot:02x}.{fn}", vendor=vendor,
                                 device=device, physical=pa, subclass=cfg[10], progif=cfg[9],
                                 xhci=xhci, msi=msi, **{"class": cfg[11]}))
            resources[pa] = dict(bars=bars, line=cfg[0x3c], pin=cfg[0x3d], mmio=aperture,
                                 vector=0, bytes=span if aperture else 0,
                                 irq=0x40000 if aperture else 0)

    zero, four = (BASE, 0, 0, 0), (BASE, 0, 4, 4)
    if case == "absent":
        reads = 0
    elif case == "single0":
        add([zero], ["ready"])
        dev(0, device=0)
        dev(0, fn=7, visible=False, xhci="unreachable")
        dev(0, slot=1, vendor=0xffff, device=0x5678, multi=True, visible=False)
        dev(0, slot=2, vendor=0, device=8, visible=False)
        reads = 32
    elif case == "single4":
        add([four], ["ready"])
        dev(4, device=0xffff)
        reads = 32
    elif case in ("range", "end255", "only255"):
        first, last = {"range": (4, 7), "only255": (255, 255), "end255": (0, 255)}[case]
        add([(BASE, 0, first, last)], ["ready"])
        dev(first, 2)
        dev(last, 31, multi=True)
        dev(last, 31, 1, vendor=0xffff, visible=False)
        dev(last, 31, 2, vendor=0x1af4)
        dev(last, 31, 7, vendor=0x1022)
        reads = (last-first+1)*32+7
    elif case == "windows":
        add([(BASE, 0, bus, bus) for bus in reversed(range(256))], ["ready"]*256)
        for bus in range(256):
            dev(bus, device=bus)
        reads = 256*32
    elif case in ("duplicates", "reverse", "alias"):
        low, high = 0x10000, 0x14000
        if case == "alias":
            high = low
        if case == "reverse":
            add([four], ["duplicate"], high)
            add([four], ["ready"], low)
        else:
            add([four], ["ready"], low)
            add([four], ["duplicate"], high)
        for r in rows:
            r.update(canonical=low+44, copies=2, table_copies=2)
        dev(4)
        reads = 32
    elif case.startswith("prefix-"):
        # Vary firmware order independently of the physical table addresses.
        # Keep the controller in the shared prefix and a device in the tail.
        wide, short = (BASE, 0, 0, 1), zero
        wide_pa, short_pa = 0x10000, 0x14000
        if case.endswith("-high"):
            wide_pa, short_pa = short_pa, wide_pa
        pair = [(wide, "ready", wide_pa)]
        if case != "prefix-reference":
            pair.append((short, "contained", short_pa))
        if case.startswith("prefix-short-"):
            pair.reverse()
        for entry, decision, pa in pair:
            add([entry], [decision], pa)
            rows[-1].update(canonical=wide_pa+44, copies=1, table_copies=1,
                            first=BASE, bytes=(entry[3]+1) << 20)
        dev(0, 2, xhci="started", msi="prepared")
        dev(1, 31, device=0x5678)
    elif case in ("tail-conflict", "tail-conflict-reverse"):
        # Bus 1 alone is disputed. No part of the wider window may be used,
        # even via a second table describing only the uncontested bus 0.
        entries = [zero, (BASE, 0, 0, 1), (0x90000000, 0, 1, 1)]
        if case.endswith("-reverse"):
            entries.reverse()
        for entry in entries:
            add([entry], ["logical_conflict"])
            rows[-1].update(canonical=rows[-1]["entry"], copies=1, table_copies=1)
        add([four], ["ready"])
        dev(0, 2, visible=False, xhci="unreachable")
        dev(1, 31, device=0x5678, visible=False)
        dev(4)
        reads = 32
    elif case in ("origin", "mapping", "view", "drift", "access", "ecam-owner"):
        fault = case
        scan = dict(origin="origin_failed", drift="origin_failed", mapping="mapping_failed",
                    view="invalid_view", access="access_failed",
                    **{"ecam-owner": "reservation_failed"})[case]
        add([four], ["ready"])
        add([zero], ["ready/"+scan])
        dev(0, visible=False, xhci="unreachable")
        dev(4)
        reads = 32 + int(case == "access")
    elif case in ("bad-range", "checksum", "segment", "ram"):
        entry, decision = {
            "bad-range": ((BASE, 0, 1, 0), "bus_range"),
            "checksum": (zero, "acpi_rejected"),
            "segment": ((BASE, 1, 0, 0), "unsupported_segment"),
            "ram": ((0x200000, 0, 0, 0), "protected")
        }[case]
        add([entry], [decision], checksum=case != "checksum")
        add([four], ["ready"])
        dev(0, visible=False, xhci="unreachable")
        dev(4)
        reads = 32
    elif case in ("logical", "physical", "both", "both-reverse"):
        peer, decision = {
            "logical": ((0x90000000, 0, 0, 1), "logical_conflict"),
            "physical": ((BASE-(2 << 20), 0, 2, 2), "physical_conflict"),
            "both": ((BASE, 0, 0, 1), "both_conflicts")
        }[case.split("-")[0]]
        entries = [zero, peer]
        if case.endswith("-reverse"):
            entries.reverse()
        add(entries, [decision]*2)
        add([four], ["ready"])
        dev(0, visible=False, xhci="unreachable")
        dev(4)
        reads = 32
    elif case == "catalog-full":
        add([zero]*513, ["no_space"])
        reads = 0
    elif case in ("limit", "overflow"):
        extra = case == "overflow"
        add([(BASE, 0, 0, 4 if extra else 3)], ["ready"])
        for bus in range(4):
            for slot in range(32):
                for fn in range(8):
                    dev(bus, slot, fn, multi=True)
        reads = 1024
        if extra:
            dev(4, multi=True, visible=False, xhci="unreachable")
            dev(4, fn=7, visible=False)
            omitted, reads = 2, 1024+32+7
    elif case in ("pair", "pair-reverse"):
        for entry in ([zero, four] if case == "pair" else [four, zero]):
            add([entry], ["ready"])
        dev(4, xhci="started", msi="prepared", msi64=False)
        dev(0, 2, xhci="started", msi="prepared")
    elif case.startswith("multi-"):
        fault = case
        add([zero], ["ready"])
        if case == "multi-limit":
            for slot in range(5):
                dev(0, slot, vendor=0x1b36, device=0x000d, mmio=0x7010000000+slot*0x4000,
                    span=16384, xhci="started" if slot<4 else "controller_limit",
                    msi="prepared" if slot<4 else "none")
        elif case == "multi-mixed":
            dev(0, 0, xhci="started", msi="prepared", mmio=0xa0004000, span=16384, msi64=False)
            dev(0, 1, xhci="started", msi="unavailable", mmio=0xa0000000, span=16384, cap=0)
            dev(0, 2, xhci="started", msi="prepared")
        elif case in ("multi-failed", "multi-stuck", "multi-overlap"):
            dev(0, 0, xhci="start_failed" if case=="multi-failed" else "started", msi="prepared")
            if case=="multi-overlap":
                dev(0, 1, xhci="reservation_failed")
            dev(0, 2, xhci="started", msi="prepared", msi64=False)
        else:
            raise ValueError(case)
    elif case == "cycle":
        fault = case
        add([zero], ["ready"])
        dev(0)
        reads = 32  # No owned device, so even the capability read is refused.
    elif case == "bar":
        add([zero], ["ready"])
        dev(0, xhci="invalid_bar")
        dev(0, 1, xhci="started", msi="prepared")
    elif case == "command-refused":
        fault = case
        add([zero], ["ready"])
        dev(0, xhci="command_failed")
    elif case == "resources":
        fault = case
        add([zero], ["ready"])
        for slot in range(4):
            dev(0, slot)
        reads = 32
    elif case in ("bar-ram", "bar-ecam", "bar-owner", "vector-owner", "no-irq",
                  "pending-irq", "failed-irq", "inaccessible", "bar-switch", "alternative"):
        fault = case
        add([zero], ["ready"])
        if case in ("bar-switch", "inaccessible"):
            dev(0, xhci="configuration_changed")
            reads = 33
        else:
            result = "waiting" if case.endswith("-irq") else "reservation_failed"
            dev(0, xhci="invalid_bar" if case == "bar-ram" else result)
            reads = 32
        if case == "alternative":
            dev(0, 1, xhci="started", msi="prepared", msi64=False)
            reads = None
        dev(0, 2)
    elif case.startswith("life-"):
        fault = case
        add([four], ["ready"])
        failed = case in ("life-failed", "life-poll-failed", "life-unproven")
        msi = case not in ("life-conventional", "life-no-msi", "life-poll-failed")
        dev(4, xhci="start_failed" if failed else "started", msi="prepared" if msi else "unavailable",
            msi64=case not in ("life-legacy", "life-pvm32"), cap=0x58 if msi else 0)
        if failed:
            dev(4, 1, xhci="reservation_failed")
    elif case in ("irq-msix-active", "irq-mask-refused", "irq-intx-refused", "irq-rearmed",
                  "irq-poll-msix", "irq-poll-pin", "irq-msi-pin"):
        fault = case
        add([four], ["ready"])
        if case in ("irq-poll-msix", "irq-rearmed"):
            apic = 256
        if case in ("irq-poll-msix", "irq-poll-pin", "irq-msi-pin"):
            dev(4, xhci="started", msi="prepared" if case == "irq-msi-pin" else "unavailable",
                cap=0 if case == "irq-poll-pin" else 0x58)
        else:
            dev(4, xhci="irq_unverified", msi="unsafe")
    elif case.startswith(("pvm32-", "pvm64-")):
        fault = case
        wide = case.startswith("pvm64-")
        mode = case.split("-")[1]
        mask = {"open": 0x68 if wide else 0x64, "masked": 0x68 if wide else 0x64,
                "race": 0x68 if wide else 0x64, "edge": 248, "short": 252, "past": 256}[mode]
        add([four], ["ready"])
        dev(4, xhci="started", msi="prepared" if mode in ("open", "edge", "race") else "unavailable",
            msi64=wide, cap=mask-(16 if wide else 12))
    elif case in ("msi32", "msi64", "no-msi", "apic", "short-msi", "msi-refused"):
        if case == "apic":
            apic = 256
        add([four], ["ready"])
        dev(4, xhci="started", msi="prepared" if case in ("msi32", "msi64") else "unavailable",
            msi64=case != "msi32", cap={"no-msi": 0, "short-msi": 0xf8}.get(case, 0x58))
    else:
        raise ValueError(case)
    raw = struct.pack("<III", apic, len(links), len(devices))
    raw += b"".join(struct.pack("<QI", pa, len(t))+t for pa, t in links)
    raw += b"".join(devices)
    expected.sort(key=lambda v: v["bdf"])
    vector = 64
    for f in expected:
        r = resources[f['physical']]
        if r["mmio"]:
            r["vector"] = vector
            vector += 1
    return raw, fault, rows, expected, omitted, reads, resources

def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def fields(text):
    pairs = [entry.split("=", 1) for entry in text.split()]
    require(len(pairs) == len(dict(pairs)), "duplicate field")
    return dict(pairs)


def check_registry(boot, first, fault, rows, expected, resources):
    pattern = r"^\[PCI_(ECAM|INSTANCE)\] (.+)$"
    reference = re.findall(pattern, boot, re.MULTILINE)
    replay = re.findall(pattern, first, re.MULTILINE)
    require(replay == [(k, v.replace("source=boot ", "source=command ")) for k,v in reference],
            "registry changed between boot and command")
    windows = [(i, r) for i,r in enumerate(rows) if r["decision"] == "ready"]
    require([k for k,_ in reference] == ["ECAM"]*len(windows)+["INSTANCE"]*len(expected),
            "registry record count or order")
    generations = set()

    def verify(position, **values):
        actual = fields(reference[position][1])
        generation = int(actual.pop("generation"))
        require(generation > 0 and generation not in generations, "invalid generation")
        generations.add(generation)
        require(actual.pop("source") == "boot" and actual.keys() == values.keys(),
                ("registry fields", position, actual, values))
        for name, value in values.items():
            result = int(actual[name], 0) if isinstance(value, int) else actual[name]
            require(value == result, (position, name, value, result))

    for i, (index, r) in enumerate(windows):
        instance = 0x30000+r["start"]
        state, reason, owner, claimed = "ready", "none", instance, 1
        if r["scan"] == "reservation_failed":
            state, reason, owner, claimed = "refused", "resource_busy", 0x10000, 0
        elif r["scan"] == "origin_failed":
            state, reason, owner, claimed = "refused", "invalid_resource", 0, 0
        elif r["scan"] in ("mapping_failed", "invalid_view"):
            state, reason = "failed", "start_failed"
        verify(i, index=index, id=instance, state=state, reason=reason, owner=owner,
               claimed=claimed, supplier=0, first=r["first"], bytes=r["bytes"])

    for i, f in enumerate(expected):
        bus = int(f["bdf"].split(":")[1], 16)
        window, = [r for _,r in windows if r["start"] <= bus <= r["end"]]
        ecam, instance = 0x30000+window["start"], 0x20000+i
        owner = claimed = supplier = 0
        state, reason = "refused", "no_driver"
        if f["xhci"] == "started":
            state, reason, owner, claimed = "ready", "none", instance, 1
        elif f["xhci"] == "waiting":
            state, supplier = "waiting", 0x40000
            reason = {"no-irq": "missing_supplier", "pending-irq": "supplier_pending",
                      "failed-irq": "supplier_failed"}[fault]
        elif f["xhci"] == "reservation_failed":
            reason = "resource_busy"
            owner = ecam if fault == "bar-ecam" else 0x10000
            if fault == "multi-overlap" or fault.startswith("life-"):
                owner = 0x20000
        elif f["xhci"] == "controller_limit":
            reason = "capacity"
        elif f["xhci"] == "invalid_bar":
            reason = "invalid_resource"
        elif f["xhci"] in ("command_failed", "configuration_changed", "start_failed",
                           "irq_unverified"):
            state, reason, owner, claimed = "failed", "start_failed", instance, 1
        verify(len(windows)+i, bdf=f["bdf"], id=instance, state=state, reason=reason,
               owner=owner, supplier=supplier, claimed=claimed, ecam=ecam,
               driver="none" if f["xhci"] == "none" else "xhci", **resources[f["physical"]])
    require(first.count("SCREEN   driver=") == len(expected) and
            first.count("SCREEN   ECAM ") == len(windows), "screen omitted ownership")


def check(wire, fault, rows, expected, omitted, reads, resources):
    started = sum(e["xhci"] == "started" for e in expected)
    failed = sum(e["xhci"] == "start_failed" for e in expected)
    errors = sum(r["decision"] not in ("ready", "duplicate", "contained") or
                 r["scan"] not in ("complete", "skipped") for r in rows)
    errors += sum(e["xhci"] not in ("none", "started") for e in expected)
    origins = sum(r["decision"] == "ready" for r in rows)
    mappings = origins - int(fault in ("origin", "mapping", "drift", "ecam-owner"))
    releases = int(fault == "view")
    missing = int(not rows)
    status = "MCFG_MISSING" if missing else ("PARTIAL" if omitted or errors else "COMPLETE")
    summary = dict(status=status, records=len(rows), windows=mappings-releases,
                   functions=len(expected), omitted=omitted, errors=errors,
                   xhci_deferred=sum(e["xhci"] == "controller_limit" for e in expected))

    before, rest = wire.rsplit("\nHOST ", 1)
    host = {key: int(value) for key, value in fields(rest).items()}
    counters = dict(origins=origins, mappings=mappings, releases=releases,
                    starts=started+failed, missing=missing)
    if reads is not None:
        counters["accesses"] = reads
    for key, value in counters.items():
        require(host[key] == value, ("host", key, value, host))
    boot, first, repeat = before.split("===query===\n")
    if fault.startswith("life-"):
        boot, runtime = boot.split("===runtime===\n")
        require(runtime.endswith("LIFECYCLE PASS\n"), "missing lifecycle proof")
        require("[PCI_INSTANCE]" not in runtime and "[PCI][FUNCTION]" not in runtime,
                "re-enumeration during recovery")
    require(first == repeat+"\n", "repeated shell output changed")
    check_registry(boot, first, fault, rows, expected, resources)
    pattern = r"^\[PCI\]\[(BEGIN|MCFG|FUNCTION|END)\] (.+)$"
    records = re.findall(pattern, boot, re.MULTILINE)
    require([r[0] for r in records] == ["BEGIN"]+["MCFG"]*len(rows)+
            ["FUNCTION"]*len(expected)+["END"], "missing or extra record")
    command = re.findall(pattern, first, re.MULTILINE)
    require(command == [(k, v.replace("source=boot ", "source=command ")) for k,v in records],
            "command differs from discovery")
    require(first.count("SCREEN MCFG[") == len(rows), "screen missed MCFG")
    require(first.count("SCREEN 0000:") == len(expected), "screen missed functions")
    require(first.count("SCREEN [PCI][END] source=command status="+status+" ") == 1,
            "screen completion")
    require(boot.count("stage=PCI_BEGIN ") == boot.count("stage=PCI_SCAN_COMPLETE ") == 1 and
            boot.rstrip().endswith("status="+status), "boot progress completion")
    require(("stage=PCI_SCAN_PROGRESS " in boot) == bool(rows), "missing scan progress")
    dma = ("capability=0 before=0 after=0" if fault in ("life-legacy", "life-conventional")
           else "capability=64 before=2049 after=1")
    for marker, count in (("component=xhci action=begin", started+failed),
                          ("component=xhci action=complete", started),
                          ("component=xhci action=failed", failed),
                          ("[PCI][DMA] policy=coherent-snooped "+dma+" status=PASS", started+failed)):
        require(boot.count(marker) == count and marker not in first, marker)

    def compare(index, required):
        row = fields(records[index][1])
        require(row["source"] == "boot", "boot source")
        for key, value in required.items():
            actual = int(row[key], 0) if isinstance(value, int) else row[key]
            require(actual == value, (index, key, actual, value))

    compare(0, dict(records=len(rows), functions=len(expected)))
    for i, r in enumerate(rows):
        compare(1+i, dict(index=i, **r))
        require("decision="+r["decision"]+" scan="+r["scan"] in first, "screen decision")
    for i, e in enumerate(expected):
        compare(1+len(rows)+i, dict(index=i, **e))
        require("SCREEN "+e["bdf"]+f"  {e['vendor']:04x}:{e['device']:04x}" in first, "screen IDs")
    compare(-1, summary)
    return dict(summary=summary, counters=host)


def run(out):
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    out = out.resolve()
    out.mkdir(parents=True)
    env = dict(os.environ, LC_ALL="C", TMPDIR=str(out),
               ASAN_OPTIONS="detect_leaks=1:halt_on_error=1", UBSAN_OPTIONS="halt_on_error=1")
    sources = C_FILES + [FORMATTER, Path("scripts/test-pci-inventory.py")]
    sources += sorted(p.relative_to(ROOT) for d in ("kernel", "shared") for p in (ROOT/d).rglob("*.h"))

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sources}

    def execute(label, args, raw=b""):
        argv = list(map(str, args))
        r = subprocess.run(argv, input=raw, capture_output=True, timeout=25, env=env, cwd=ROOT)
        (out/(label+".out")).write_bytes(r.stdout)
        (out/(label+".err")).write_bytes(r.stderr)
        (out/(label+".json")).write_text(json.dumps(dict(argv=argv, exit=r.returncode))+"\n")
        require(not r.returncode and not r.stderr, (label, r.returncode, r.stderr[-1500:]))
        return r.stdout.decode("ascii")

    initial = hashes()
    (out/"sources.json").write_text(json.dumps(initial, indent=2)+"\n")
    flags = ["gcc", "-std=gnu11", "-O2", "-g", "-Wall", "-Wextra", "-Werror",
             "-fno-builtin", "-fno-strict-aliasing", "-fno-pie", "-no-pie", "-ffunction-sections",
             "-fdata-sections", "-DHOBBYOS_IRQ_LATENCY=0", "-DHOBBYOS_MAX_CPUS=2048u"]
    flags += ["-Wl,--wrap=device_registry_"+name
              for name in ("add", "depend", "request", "refuse", "begin", "finish", "refresh", "freeze")]
    cases = ("absent", "single0", "single4", "range", "end255", "only255", "windows",
             "duplicates", "reverse", "alias", "origin", "mapping", "view", "drift", "access",
             "prefix-reference", "prefix-wide-low", "prefix-wide-high", "prefix-short-low",
             "prefix-short-high", "tail-conflict", "tail-conflict-reverse",
             "bad-range", "checksum", "segment", "ram", "logical", "physical", "both", "both-reverse",
             "catalog-full", "limit", "overflow", "pair", "pair-reverse", "bar", "cycle",
             "multi-limit", "multi-mixed", "multi-failed", "multi-stuck", "multi-overlap",
             "msi32", "msi64", "no-msi", "apic", "short-msi", "resources", "bar-ram",
             "bar-ecam", "bar-owner", "vector-owner", "no-irq", "pending-irq", "failed-irq",
             "inaccessible", "bar-switch", "alternative", "ecam-owner",
             "life-pending", "life-timeout", "life-frozen-clock", "life-master-returns",
             "life-drift", "life-identity", "life-recheck", "life-failed", "life-unproven",
             "life-no-msi", "life-legacy", "life-conventional", "life-route", "life-msix",
             "life-deadline", "life-verify", "life-poll-failed", "irq-msix-active",
             "irq-rearmed", "irq-poll-msix", "irq-poll-pin", "irq-msi-pin",
             "life-pvm32", "life-pvm64", "pvm32-open", "pvm32-masked", "pvm32-edge",
             "pvm32-short", "pvm32-past", "pvm64-open", "pvm64-masked", "pvm64-edge",
             "pvm64-short", "pvm64-past")
    results = {}

    def exercise(label, binary, case):
        raw, fault, *expected = fixture(case)
        (out/(case+".bin")).write_bytes(raw)
        wire = execute(label, [binary, fault], raw)
        result = check(wire, fault, *expected)
        result["sha256"] = hashlib.sha256(wire.encode()).hexdigest()
        results[label] = result
        return result

    modes = [("normal", []), ("ubsan", ["-fsanitize=undefined", "-fno-sanitize-recover=all"]),
             ("asan", ["-fsanitize=address", "-fno-omit-frame-pointer"])]
    for mode, opts in modes:
        obj = out/(mode+"-string.o")
        rename = ["-D"+s+"=kernel_"+s for s in ("strlen", "strcmp", "strncmp", "strchr", "strcpy", "strcat")]
        execute(mode+"-formatter", [*flags, *opts, *rename, "-c", FORMATTER, "-o", obj])
        binary = out/mode
        execute(mode+"-build", [*flags, *opts, "-Wl,--gc-sections", *C_FILES, obj, "-o", binary])
        for case in cases:
            result = exercise(mode+"-"+case, binary, case)
            require(result == results["normal-"+case], (mode, case, "different report"))
            if case.startswith("prefix-") and case != "prefix-reference":
                require(result["counters"] == results[mode+"-prefix-reference"]["counters"],
                        (mode, case, "extra ECAM activity vs single wide window"))

    # Hosted fault injections in isolated translation units. Simulate hardware
    # not retaining one requested bit or the MSI vector. No hardware access.
    faults = [
        ("memory", "command-refused", "*command = original | memory_and_master;",
         "*command = original | (1u << 2);"),
        ("master", "command-refused", "*command = original | memory_and_master;",
         "*command = original | (1u << 1);"),
        ("vector", "msi-refused", "*msg_data_p = (uint16_t)(vector & 0xFFu);",
         "*msg_data_p = 0;"),
        ("boot-mask", "irq-mask-refused", "*control = (uint16_t)(value & ~PCI_MSI_CTL_ENABLE);",
         "*control = value;"),
        ("intx", "irq-intx-refused", "original |= PCI_COMMAND_INTX_DISABLE;\n        *command = original;",
         "original |= PCI_COMMAND_INTX_DISABLE;\n        *command = original & ~PCI_COMMAND_INTX_DISABLE;"),
        ("pvm32", "pvm32-race", "*control = value;\n    c->msi.enabled =",
         "*control = value;\n    cap[12] |= 1;\n    c->msi.enabled ="),
        ("pvm64", "pvm64-race", "*control = value;\n    c->msi.enabled =",
         "*control = value;\n    cap[16] |= 1;\n    c->msi.enabled ="),
        ("mask", "life-mask-refused", "*control = (uint16_t)(value & ~PCI_MSI_CTL_ENABLE);",
         "*control = c->service == PCI_MASKING ? value : (uint16_t)(value & ~PCI_MSI_CTL_ENABLE);"),
        ("stop", "life-stop-refused", "if (before != c->stopped_command)\n        *command = c->stopped_command;",
         "if (before != c->stopped_command)\n        *command = before;"),
        ("restore", "life-restore-refused", "*command = running;", "*command = c->stopped_command;"),
        ("route", "life-route-refused", "*msg_data_p = (uint16_t)(vector & 0xFFu);",
         "*msg_data_p = c->service == PCI_BOOT ? vector : 0;")
    ]
    scanner = (ROOT/C_FILES[1]).read_text()
    for name, case, old, new in faults:
        require(scanner.count(old) == 1, ("fault anchor", name))
        source = out/("injected-"+name+".c")
        source.write_text(scanner.replace(old, new))
        for mode, opts in modes:
            label = "injected-"+name
            binary = out/(label if mode == "normal" else mode+"-"+label)
            execute(binary.name+"-build", [*flags, *opts, "-Wl,--gc-sections", "-I", DRIVERS,
                                           C_FILES[0], source, *C_FILES[2:], out/(mode+"-string.o"),
                                           "-o", binary])
            result = exercise(binary.name, binary, case)
            require(result == results[label], (mode, case, "different fault report"))
    require(initial == hashes(), "inputs changed during tests")
    (out/"results.json").write_text(json.dumps(results, indent=2)+"\n")
    print(f"PCI inventory PASS {len(cases)} cases and {len(faults)} isolated write refusals x 3 builds")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True, help="new directory for logs and fixtures")
    run(parser.parse_args().output)
