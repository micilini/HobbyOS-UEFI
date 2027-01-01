#!/usr/bin/env python3
"""Exercise a conflicting S5 and a cancelled CPU rendezvous with USB input only."""
import argparse
import difflib
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
BOARD = runpy.run_path(str(HERE/"test-platform-board.py"))
USB = runpy.run_path(str(HERE/"test-platform-usb.py"))
BOOT = BOARD["boot"]
require, sha = BOOT["require"], BOOT["sha"]
SMP = "kernel/src/power/power_smp.c"
ASSETS = {"bootloader/images/logo.bmp":"EFI/images/logo.bmp",
          "bootloader/fonts/zap-light16.psf":"EFI/fonts/zap-light16.psf",
          "bootloader/startup.nsh":"startup.nsh"}
INPUT_PATHS = runpy.run_path(str(HERE/"memory_evidence.py"))["input_paths"]
READERS = [Path(__file__), *(HERE/p for p in ("test-platform-boot.py", "boot_protocol.py",
            "test-platform-board.py", "test-platform-acpi.py", "test-platform-usb.py"))]
PRODUCTION = b"[BOOT][IMAGE] schema=2 profile=production source="
CONFLICT, CANCEL = "conflicting-sleep", "cancel-before-commit"
NO_SERVICE = "no-reset-service"
REFUSAL = {CONFLICT:"[POWER] request=shutdown stage=refused reason=s5-unavailable online=4 peers=0",
           NO_SERVICE:"[POWER] request=shutdown stage=refused reason=s5-unavailable online=4 peers=0",
           CANCEL:"[POWER] request=restart stage=refused reason=cpu-timeout online=4 peers=3"}


def save(path, data):
    path.write_text(json.dumps(data, indent=2)+"\n")


def inventory(tree):
    names = set(INPUT_PATHS(tree)) | {"scripts/serial-build-id.py"}
    require(all((tree/p).is_file() and not (tree/p).is_symlink() for p in names),
            "missing or indirect build input")
    return {p:sha(tree/p) for p in sorted(names)}


def source_id(inputs):
    digest = hashlib.sha256()
    for path, value in sorted(inputs.items()):
        if path in ("makefile", "scripts/serial-build-id.py") or Path(path).suffix in (".c",".h",".ld",".S"):
            digest.update(path.encode()+b"\0"+bytes.fromhex(value))
    return digest.hexdigest()[:16]


def patch(directory):
    path = directory/SMP
    before = path.read_bytes()
    start = b"static bool gather("
    stop = b"\nbool power_smp_park("
    decision = b"return (decide(request, POWER_COMMIT) & 3u) == POWER_COMMIT;"
    branch = b"if (count == online - 1u)\n            "+decision
    require(before.count(start) == before.count(stop) == before.count(decision) == 1 and
            before[before.index(start):before.index(stop)].count(branch) == 1,
            "CPU rendezvous no longer has the expected final commit point")
    after = before.replace(decision, b"return false;")
    path.write_bytes(after)
    delta = "".join(difflib.unified_diff(before.decode().splitlines(True),
                    after.decode().splitlines(True), "a/"+SMP, "b/"+SMP))
    (directory.parent/"cancel.patch").write_text(delta)
    return hashlib.sha256(after).hexdigest()


def build(out, sources, derived, *, boot_menu=False):
    label = "cancel" if derived else "control"
    tree = out/(label+"-source")
    tree.mkdir()
    for name in sources:
        dst = tree/name
        dst.parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(ROOT/name, dst)
    require(inventory(tree) == sources, "copied inputs do not match")
    expected = sources.copy()
    if derived:
        expected[SMP] = patch(tree)
    require(inventory(tree) == expected, "unexpected source changes")
    save(out/(label+"-inputs.json"), expected)
    env = dict(PATH="/usr/bin:/bin", HOME=str(tree), TMPDIR=str(tree), LC_ALL="C",
               HOBBYOS_VALIDATION_CONTRACT="guarded-kernel-stacks", PYTHONDONTWRITEBYTECODE="1")
    source = subprocess.check_output(["python3", "-B", "scripts/serial-build-id.py"],
                                     env=env, cwd=tree, timeout=15).decode().strip()
    require(source == source_id(expected), "production identity differs from input inventory")
    cmd = ["make", "-j4", "production-image"]
    if boot_menu:
        cmd.append("BOOT_MENU=1")
    log = out/(label+"-build.log")
    with log.open("wb") as stream:
        subprocess.run(cmd, cwd=tree, env=env, check=True, stdout=stream,
                       stderr=subprocess.STDOUT, timeout=300)
    require(inventory(tree) == expected and inventory(ROOT) == sources, "build input drift")
    policy = tree/"artifacts/build/baremetal-boot-trace/production-test-policy.log"
    require(policy.read_text().count("[BOOT][PRODUCTION_TEST_POLICY] PASS ") == 1,
            "production policy confirmation missing")
    require((tree/"kernel.elf").read_bytes().count(PRODUCTION+source.encode()+b" rx=0\n") == 1,
            "unexpected kernel source ID or RX policy")
    result = dict(source=source, command=cmd, log=sha(log), policy=sha(policy),
                  inventory=sha(out/(label+"-inputs.json")),
                  hashes={p:sha(tree/p) for p in ("kernel.elf", "BOOTX64.EFI", "hobbyos.img")})
    save(out/(label+"-build.json"), result)
    return tree, result


def payloads(image, directory, build_info):
    directory.mkdir()
    hashes = {}
    for name, entry in {**ASSETS, "kernel.elf":"kernel.elf", "BOOTX64.EFI":"EFI/BOOT/BOOTX64.EFI"}.items():
        copy = directory/Path(entry).name
        subprocess.run(["mcopy", "-i", image, "::/"+entry, copy], timeout=15, check=True)
        hashes[entry] = sha(copy)
        expected = sha(ROOT/name) if name in ASSETS else build_info["hashes"][name]
        require(hashes[entry] == expected, "FAT payload mismatch "+entry)
    return hashes


def sampler(folder, capture):
    """Inspect published state and LAPIC counters directly in guest RAM."""
    text = subprocess.check_output(["readelf", "-Ws", folder/"kernel.elf"], text=True,
                                   env=dict(os.environ, LC_ALL="C"), timeout=10)
    (folder/"symbols.txt").write_text(text)
    layout = {"power_claim":"I", "last_generation":"I", "g_power_smp_request":"Q",
              "g_dpc_activity":"Q", "confirmation":"4Q", "g_timer_irqs":"4Q"}
    symbols = {}
    for line in text.splitlines():
        fields = line.split()
        if len(fields) != 8 or fields[3] != "OBJECT" or fields[7] not in layout:
            continue
        name = fields[7]
        addr, size = int(fields[1], 16)-0xffffffff80000000, int(fields[2], 0)
        width = struct.calcsize("<"+layout[name])
        require(name not in symbols and 0x2000000 <= addr < addr+size <= 0x40000000 and
                (size == width if width <= 8 else size >= width and size % 8 == 0),
                "wrong symbol extent "+name)
        symbols[name] = (addr, width)
    require(layout.keys() == symbols.keys(), "missing power or timer state")

    def sample(label):
        result = {}
        for name, (addr, width) in symbols.items():
            raw = capture(label+"-"+name, addr, width)
            values = struct.unpack("<"+layout[name], raw)
            result[name] = list(values) if len(values) > 1 else values[0]
        require(result["power_claim"] == result["g_power_smp_request"] == 0 and
                result["g_dpc_activity"] < 1 << 63, "power request or DPC admission still held")
        return result
    return sample


def verify_cpu(role, samples):
    before, refused, after = samples
    require(before["last_generation"] == 0 and before["confirmation"] == [0]*4,
            "CPU rendezvous already used before command")
    if role == CANCEL:
        tokens = refused["confirmation"]
        require(tokens.count(0) == 1, "not exactly three peers confirmed")
        owner = tokens.index(0)
        token = (1 << 32) | (owner << 2) | 1
        require(tokens.count(token) == 3, "mixed generations or initiators")
    for row in (refused, after):
        require(row["last_generation"] == int(role == CANCEL) and
                row["confirmation"] == refused["confirmation"], "unexpected power decision")
    require(all(0 < a < b < c for a, b, c in zip(*(r["g_timer_irqs"] for r in samples), strict=True)),
            "one or more CPUs stopped receiving LAPIC ticks")


def verify_log(role, data, source, offsets):
    cancel = role == CANCEL
    require(not re.search(r"PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b|ERROR|USB service unavailable|"
                          r"\[USB_DRIVER_RETRY\]|\[USB_TEST\]|\ufffd", data), "unexpected diagnostic")
    require(data.count("[UEFI] kernel.elf loaded.") == data.count("[BOOT][IMAGE]") == 1 and
            PRODUCTION.decode()+source+" rx=0\n" in data, "unexpected boot identity")
    sleep = "ok" if cancel else "conflict"
    plan = ("[POWER_PLAN] reset=ok port=0xcf9 value=0xf control=ok pm1a=0x604 pm1b=0x0 "
            f"s5={sleep} a=0 b=0")
    if role == NO_SERVICE:
        plan = ("[POWER_PLAN] reset=not_advertised port=0x0 value=0x0 control=ok pm1a=0x604 pm1b=0x0 "
                "s5=incomplete a=0 b=0")
    require(data.count("[POWER_PLAN]") == 1 and plan+"\n" in data[:offsets[0]], "wrong ACPI plan")
    expected = ["[POWER] request=restart stage=plan method=acpi-reset port=0xcf9",
                "[POWER] request=restart stage=drained usb=stopped"] if cancel else []
    expected.append(REFUSAL[role])
    request = data[offsets[0]:offsets[1]]
    require(data.count("[POWER]") == len(expected) and
            re.findall(r"^\[POWER\] .+$", request, re.M) == expected, "unexpected power stages")
    require(data.count(USB["SUCCESS"]) == data.count("[XHCI] Keyboard ready!") == 1+cancel,
            "unexpected keyboard or controller activation count")
    if cancel:
        require(request.index(expected[0]) < request.index("generation=1 state=stopped") <
                request.index(expected[1]) < request.index("[XHCI] Keyboard ready!") <
                request.index(USB["SUCCESS"]) < request.index("generation=2 state=ready") <
                request.index(expected[2]), "recovery order")
    else:
        require("stopped" not in request and "state=stopped" not in data, "premature device stop")

    boot = data[:offsets[0]]
    pci, mem, cpu = (data[a:b] for a, b in zip(offsets[1:], [*offsets[2:],len(data)], strict=True))
    records = r"^\[(?:PCI_INSTANCE|PCI_ECAM|PCI\]\[(?:BEGIN|MCFG|FUNCTION|END))\] source=(?:boot|command) (.+)$"
    inventory = re.findall(records, boot, re.M)
    require(inventory and inventory == re.findall(records, pci, re.M) and
            data.count("[PCI][END] source=command ") == 1 and
            "[PCI][END] source=command status=COMPLETE " in pci,
            "post-refusal inventory differs from boot")
    owners = re.findall(r"^\[PCI_INSTANCE\] source=boot bdf=0000:00:02\.0 id=(\d+) "
                        r"generation=(\d+) state=ready reason=none owner=\1 .*claimed=1 driver=xhci ",
                        boot, re.M)
    require(len(owners) == 1 and all(map(int, owners[0])), "USB reservation missing")
    ready = (2 if cancel else 1, "ready")
    states = [(1,"ready")] + ([(1,"stopped"), ready] if cancel else []) + [ready]
    lines = re.findall(r"^\[USB_DRIVER\] (.+)$", data, re.M)
    require(len(lines) == data.count("[USB_DRIVER]") == len(states) and
            pci.count("[USB_DRIVER]") == 1 and pci.index("[PCI][END]") < pci.index("[USB_DRIVER]"),
            "missing or extra USB lifecycle records")
    for line, (generation, state) in zip(lines, states, strict=True):
        stopped = int(state == "stopped")
        buffers = 0 if stopped else 17
        fields = BOARD["fields"](line)
        require((fields.pop("owner"), fields.pop("reservation")) == owners[0], "USB owner changed")
        for key in ("irq", "work"):
            require(0 <= int(fields.pop(key)) <= (0 if stopped else 32767), "undrained callbacks")
        actual = {k:int(v) if v.isdecimal() else v for k,v in fields.items()}
        require(actual == dict(generation=generation, state=state, failure="none", step="none",
                error=0, failed_generation=0, masked=stopped, drained=stopped, halted=stopped,
                master_off=stopped, released=stopped, quarantined=0, dma_known=1, buffers=buffers,
                bytes=4096*buffers, persistent=buffers, inflight=0, uncertain=0, users=0),
                "invalid controller state or DMA proof "+line)
    require(data.count("[MEM][SUMMARY]") == data.count("[CPU][SUMMARY]") == 2 and
            re.search(r"^\[MEM\]\[SUMMARY\] PASS .*pmm_integrity=1 heap_integrity=1$", mem, re.M) and
            re.search(r"^\[CPU\]\[SUMMARY\] PASS .* logical_cpus=4 ", cpu, re.M) and
            re.findall(r"^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ", cpu, re.M) == ["0","1","2","3"],
            "USB commands did not complete after refusal")
    return dict(owner=owners[0], states=states, power=expected, offsets=offsets)


def guest(args, role, image, build_info, *, no_service=None):
    require(role in REFUSAL and (role == NO_SERVICE) == (no_service is not None),
            "unexpected refusal fixture")
    extra = BOARD["fixtures"](CONFLICT) if role == CONFLICT else []
    if role == NO_SERVICE:
        extra = [no_service.ssdt]
    folder = args.output/role
    samples, hardware, offsets = [], [], []
    get_sample = None

    def launch(directory, inputs):
        options = ["-serial","file:console.log"]
        if role == NO_SERVICE:
            options.extend(no_service.options(directory, inputs))
        for i, raw in enumerate(extra):
            path = directory/f"extra-{i}.aml"
            path.write_bytes(raw)
            inputs[path.name] = sha(path)
            options.extend(["-acpitable", "file="+path.name])
        return options

    def inspect(directory, capture, root, regions, command, wait, text):
        nonlocal get_sample
        rows = BOARD["acpi"]["firmware"](capture, root, regions)
        ssdts = [(directory/f"sdt-{i}.bin").read_bytes() for i,t,*_ in rows if t == "SSDT"]
        require(ssdts == extra, "SSDT readback mismatch")
        if role == NO_SERVICE:
            no_service.inspect(directory, text(), capture, root, regions, rows=rows)
        get_sample = sampler(directory, capture)
        samples.append(get_sample("initial"))

    def exercise(directory, monitor, command, wait, text):
        def issue(word, pattern):
            offsets.append(len(text()))
            command(word)
            # A matching boot-time mem/cpu observation cannot satisfy this command.
            wait(r"\A(?s:.{"+str(offsets[-1])+r"}.*?)"+pattern+r"\n")

        hardware.append(USB["read_regs"](directory, monitor, "initial"))
        issue("restart" if role == CANCEL else "shutdown", "^"+re.escape(REFUSAL[role]))
        hardware.append(USB["read_regs"](directory, monitor, "refused"))
        samples.append(get_sample("refused"))
        issue("pci", r"^\[PCI\]\[END\] source=command status=COMPLETE [^\n]*\n\[USB_INSTANCE\] hc=0 owner=131074 vector=64 port=5 slot=1 dci=3 reports=[1-9]\d*\n\[USB_DRIVER\] [^\n]+")
        issue("mem", r"^\[MEM\]\[SUMMARY\] PASS [^\n]*pmm_integrity=1 heap_integrity=1")
        issue("cpu", r"^\[CPU_TOPOLOGY\]\[CPU\] [^\n]* slot=3 [^\n]* native_model=\d+ [^\n]*llc_index=\d+")
        hardware.append(USB["read_regs"](directory, monitor, "after"))
        samples.append(get_sample("after"))
        save(directory/"readback.json", dict(samples=samples, hardware=hardware, offsets=offsets))

    current = argparse.Namespace(**vars(args))
    current.image = image
    digest = sha(image)
    row = BOOT["run"](current, role, uart=launch, inspect=inspect, exercise=exercise, usb_only=True)
    require(digest == row["inputs"]["disk.img"] == sha(image) and
            all(row["inputs"][p] == build_info["hashes"][p] for p in ("kernel.elf","BOOTX64.EFI")),
            "wrong test payload")
    require(re.fullmatch(r"(?:qemu-system-x86_64: terminating on signal 15 from pid \d+ \(python3\)\n)?",
                         (folder/"qemu.log").read_text()), "QEMU diagnostics")
    verify_cpu(role, samples)
    raw = (folder/"console.log").read_bytes().decode("ascii", "replace").replace("\r", "")
    row.update(verified=verify_log(role, raw, build_info["source"], offsets),
               samples=samples, hardware=hardware,
               captures={p.name:sha(p) for p in folder.glob("*.bin")})
    save(folder/"result.json", row)
    print("PASS", role, REFUSAL[role], flush=True)
    return row


def run(args):
    args.output = args.output.resolve()
    args.output.mkdir(parents=True)
    args.image = args.image.resolve(strict=True)
    args.firmware = args.firmware.resolve(strict=True)
    args.legacy_loader = None
    require(args.image.is_file() and args.timeout > 0, "regular FAT image and positive timeout required")
    sources = inventory(ROOT)
    readers = {p.name:sha(p) for p in READERS}
    original = sha(args.image)
    _, control = build(args.output, sources, False, boot_menu=args.boot_menu)
    payload = payloads(args.image, args.output/"production-payload", control)
    first = guest(args, CONFLICT, args.image, control)
    target, derived = build(args.output, sources, True, boot_menu=args.boot_menu)
    image = target/"hobbyos.img"
    altered = payloads(image, args.output/"cancel-payload", derived)
    require({k for k in payload if payload[k] != altered[k]} == {"kernel.elf"} and
            control["source"] != derived["source"], "unexpected FAT payload changes")
    second = guest(args, CANCEL, image, derived)
    require(sha(args.image) == original == first["inputs"]["disk.img"] and
            sha(image) == derived["hashes"]["hobbyos.img"] and inventory(ROOT) == sources and
            readers == {p.name:sha(p) for p in READERS}, "test input changed")
    receipt = dict(status="PASS_POWER_REFUSAL", image_sha256=original, scripts=readers,
                   patch_sha256=sha(args.output/"cancel.patch"), changed_input=SMP,
                   control=control, derived=derived, rows=[first, second], hardware=False)
    save(args.output/"receipt.json", receipt)
    print(receipt["status"])


if __name__ == "__main__":
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--firmware", default=Path("/usr/share/OVMF"), type=Path)
    parser.add_argument("--boot-menu", action="store_true", help="match a BOOT_MENU=1 production image")
    parser.add_argument("--accel", choices=("kvm", "tcg"), default="kvm")
    parser.add_argument("--timeout", default=120, type=int, help="seconds per guest")
    opts = parser.parse_args()
    run(opts)
