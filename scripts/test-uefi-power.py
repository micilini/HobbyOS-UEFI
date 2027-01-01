#!/usr/bin/env python3
"""Exercise OVMF ResetSystem on q35/KVM with one and four CPUs and USB input."""
import argparse
import difflib
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import zlib

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
POWER = runpy.run_path(str(HERE/'test-platform-power.py'))
BUILD = runpy.run_path(str(HERE/'test-power-refusal.py'))
BOARD = BUILD['BOARD']
check, sha, save = POWER['check'], POWER['sha'], POWER['save']
inventory = BUILD['inventory']
SEQUENCE = 'kernel/src/power/power_sequence.c'
# Name (WTST, 0x80) and OperationRegion (WREG, SystemIO, WTST, One).
# The region is never accessed. Its named base needs nonliteral AML support.
SSDT = BOARD['ssdt'](1, b'\x08WTST\x0a\x80\x5b\x80WREG\x01WTST\x01')


RUNTIME, READ_PROTECT, XP, RO = 1 << 63, 0x2000, 0x4000, 0x20000


def attributes(capture, address, entry, regions):
    """Check the protections OVMF advertises inside its mixed runtime-code range."""
    def readable(size):
        return sum(max(0, min(hi, address+size)-max(lo, address))
                   for kind, lo, hi, flags in regions
                   if kind in (2,4,6,9,10) and not flags & READ_PROTECT) == size

    check(address >= 4096 and address % 8 == 0 and readable(16), 'missing or invalid MAT address')
    header = capture('mat-header', address, 16)
    version, count, stride, flags = struct.unpack('<4I', header)
    size = 16+count*stride
    check(version in (1,2) and flags in (0,1) and 0 < count <= 4096 and
          40 <= stride <= 256 and not stride % 8 and readable(size), 'invalid MAT geometry')
    block = 256*1024
    body = b''.join(capture(f'mat-{off}', address+off, min(block, size-off))
                    for off in range(0, size, block))
    check(len(body) == size and body.startswith(header), 'MAT changed during readback')
    # Compare independent intervals. Every split must tile its parent exactly.
    parents = {}
    previous = 0
    for pos in range(16, size, stride):
        kind, lo, pages, protection = struct.unpack_from('<I4xQ8xQQ', body, pos)
        hi = lo+4096*pages
        if kind not in (5,6):
            continue
        check(lo >= previous and not lo % 4096 and pages and protection & RUNTIME and
              not protection & ~(RUNTIME|RO|XP), 'invalid MAT runtime descriptor')
        previous = hi
        owner = [r for r in regions if r[0] == kind and r[1] <= lo and hi <= r[2] and r[3] & RUNTIME]
        check(len(owner) == 1, 'MAT descriptor outside its EFI allocation')
        parents.setdefault(owner[0], []).append((lo, hi, protection))
    for (_, first, last, _), spans in parents.items():
        check(first == spans[0][0] and last == spans[-1][1] and
              all(a[1] == b[0] for a,b in zip(spans, spans[1:])), 'MAT coverage gap')
    owners = [r for r in parents if r[0] == 5 and r[1] <= entry < r[2]]
    check(len(owners) == 1, 'MAT does not describe ResetSystem')
    owner = owners[0]
    spans = parents[owner]
    code = [a for lo, hi, a in spans if lo <= entry < hi]
    check(code == [RUNTIME|RO] and not owner[3] & (READ_PROTECT|XP),
          'ResetSystem lacks readable, executable, read-only code')
    pages = sum((hi-lo)//4096 for lo, hi, attrs in spans if attrs == (RUNTIME|XP))
    check(pages and not owner[3] & RO, 'no writable XP data in mixed EFI code region')
    return dict(address=address, version=version, count=count, stride=stride, reset=entry,
                reset_attributes=code[0], xp_data_pages=pages, region_start=owner[1], region_end=owner[2])


def map_summary(regions):
    """Count from the captured UEFI descriptors, independently of the guest."""
    asked = [(kind, lo, hi) for kind, lo, hi, flags in regions if flags & RUNTIME]
    counts = [sum(bool(flags & bit) for *_, flags in regions) for bit in (READ_PROTECT, RO, XP)]
    code, data, mmio = [sum(t == kind for t, *_ in asked) for kind in (5, 6, 11)]
    other = len(asked) - code - data - mmio
    large = sum(max(0, hi // 2097152 - (lo + 2097151) // 2097152)
                for t, lo, hi in asked if t == 11)
    small = sum((hi-lo)//4096 for _, lo, hi in asked) - 512 * large
    return (f'[EFI_MAP] regions={len(regions)} rp={counts[0]} ro={counts[1]} xp={counts[2]} '
            f'runtime={len(asked)} code={code} data={data} mmio={mmio} other={other} '
            f'leaves_4k={small} leaves_2m={large}')


def runtime(folder, capture, model=False, log=None, *, smbios=None):
    """Validate the model and physical EFI tables from independent QMP reads."""
    info = (folder/'original.bin').read_bytes()
    retained = (folder/'retained.bin').read_bytes()
    check(len(info) == len(retained) == 656 and info[320:] == retained[320:],
          'changed runtime or platform handoff')
    table, platform, mat = struct.unpack_from('<Q320sQ', info, 320)
    vendor, product = ((b'Acer', b'TravelMate X514-51T') if model else
                       (b'QEMU', b'Standard PC (Q35 + ICH9, 2009)'))
    if smbios is not None:
        check(not model and len(smbios) == 2 and
              all(isinstance(s, bytes) and 0 < len(s) < 64 and b'\0' not in s for s in smbios),
              'ambiguous or invalid SMBIOS fixture')
        vendor, product = smbios
    check(platform[:128] == struct.pack('<64s64s', vendor, product), 'unexpected SMBIOS model')
    stride, = struct.unpack_from('<Q', (folder/'original-map.bin').read_bytes(), 16)
    raw = (folder/'efi-descriptors.bin').read_bytes()
    regions = []
    for i in range(0, len(raw), stride):
        kind, first, pages, attrs = struct.unpack_from('<I4xQ8xQQ', raw, i)
        regions.append((kind, first, first+4096*pages, attrs))
    if log is not None:
        check(log.count('[EFI_MAP]') == 1 and log.splitlines().count(map_summary(regions)) == 1,
              'incorrect region counts, protections or runtime mapping')

    def covers(addr, length, expected):
        return sum(max(0, min(hi, addr+length)-max(lo, addr))
                   for kind, lo, hi, attrs in regions
                   if kind == expected and attrs & RUNTIME and not attrs & READ_PROTECT) == length

    check(table % 8 == 0 and covers(table, 24, 6), 'invalid EFI runtime table address')
    header = capture('runtime-header', table, 24)
    sig, rev, size, crc, reserved = struct.unpack('<8s4I', header)
    check(sig == b'RUNTSERV' and rev and not reserved and 112 <= size <= 4096 and
          covers(table, size, 6), 'bad runtime header or extent')
    body = capture('runtime-table', table, size)
    check(body.startswith(header) and zlib.crc32(body[:16]+bytes(4)+body[20:]) == crc,
          'runtime header changed or bad CRC')
    entry, = struct.unpack_from('<Q', body, 104)
    check(covers(entry, 1, 5), 'ResetSystem outside EFI runtime code')
    return attributes(capture, mat, entry, regions)


class Fixture:
    def __init__(self, role, build, *, model=False):
        check(not model or role == 'restart', 'model override only applies to restart')
        self.model = model
        self.policy = 'acer-x514-51t' if model else 'default'
        self.attributes = []
        self.build = build
        self.shutdown = role == 'shutdown'
        self.plan = POWER['PLAN']
        if self.shutdown:
            self.plan = self.plan.replace('s5=ok', 's5=incomplete')
        method = 'uefi-shutdown' if self.shutdown else 'uefi-reset'
        reason = 's5-unavailable' if self.shutdown else 'reset-unavailable'
        if model:
            reason = 'platform-preference'
        self.planned = f'{method} port=0x0 reason={reason}'
        self.executed = f'{method} port=0x0 polls=0'

    def options(self, folder, inputs):
        check(all(inputs[k] == self.build['hashes'][k] for k in ('kernel.elf','BOOTX64.EFI')),
              'wrong kernel or loader')
        if self.model:
            return ['-smbios', 'type=1,manufacturer=Acer,product=TravelMate X514-51T']
        if not self.shutdown:
            return []
        f = folder/'named-region.aml'
        f.write_bytes(SSDT)
        inputs[f.name] = sha(f)
        return ['-acpitable', 'file='+f.name]

    def inspect(self, folder, data, capture, root, regions):
        self.attributes.append(runtime(folder, capture, self.model, data))
        rows = BOARD['acpi']['firmware'](capture, root, regions)
        tables = [(pa, (folder/f'sdt-{i}.bin').read_bytes())
                  for i, tag, pa, *_ in rows if tag == 'SSDT']
        check([raw for _,raw in tables] == ([SSDT] if self.shutdown else []),
              'injected SSDT differs from guest memory')
        for pa, _ in tables:
            check(data.splitlines().count(f'[AML] kind=SSDT physical={pa:#x} status=unsupported') == 1,
                  'unsupported AML not attributed to injected SSDT')

    def verify(self, data, image):
        check(image == self.build['source'], 'wrong production source marker')
        marker = '[POWER_FIRMWARE] reset-system=ready policy='+self.policy
        check(data.count('[POWER_FIRMWARE]') == 1 and data.splitlines().count(marker) == 1,
              'firmware not ready or unexpected platform policy')
        count = int(self.shutdown)
        check(data.count('[AML]') == 1+count and
              len(re.findall(r'^\[AML\] kind=DSDT physical=0x[0-9a-f]+ status=ok$', data, re.M)) == 1 and
              len(re.findall(r'^\[AML\] kind=SSDT physical=0x[0-9a-f]+ status=unsupported$', data, re.M)) == count,
              'unexpected AML results')


def reset_source(tree):
    """Only change capability inputs to select_reset and its caller's consistency checks."""
    path = tree/SEQUENCE
    before = path.read_text()
    call = '        if (select_reset(ops, r, p)) {'
    check(before.count(call) == 1 and '    if (r->request == POWER_RESTART) {\n'+call in before,
          'restart selector changed')
    after = before.replace(call, '''        acpi_power_plan_t unavailable_ports = *p;
        unavailable_ports.reset = unavailable_ports.i8042 = ACPI_POWER_ABSENT;
        unavailable_ports.reset_port = unavailable_ports.reset_value = 0;
        p = &unavailable_ports;
''' + call)
    path.write_text(after)
    patch = tree.parent/'reset.patch'
    patch.write_text(''.join(difflib.unified_diff(before.splitlines(True), after.splitlines(True),
                                                 'a/'+SEQUENCE, 'b/'+SEQUENCE)))
    return sha(path)


def reset_image(out, control_tree, sources, control):
    tree = out/'reset-source'
    for name in sources:
        path = tree/name
        path.parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(control_tree/name, path)
    check(inventory(tree) == sources, 'build inputs changed before derivative')
    expected = {**sources, SEQUENCE:reset_source(tree)}
    source = BUILD['source_id'](expected)
    check(inventory(tree) == expected and source != control['source'], 'unexpected source delta')
    save(out/'reset-inputs.json', expected)
    cmd = control['command']
    env = dict(PATH='/usr/bin:/bin', HOME=str(tree), TMPDIR=str(tree), LC_ALL='C',
               HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks', PYTHONDONTWRITEBYTECODE='1')
    log = out/'reset-build.log'
    with log.open('wb') as stream:
        subprocess.run(cmd, cwd=tree, env=env, check=True, stdout=stream,
                       stderr=subprocess.STDOUT, timeout=300)
    policy = tree/'artifacts/build/baremetal-boot-trace/production-test-policy.log'
    check(policy.read_text().count('[BOOT][PRODUCTION_TEST_POLICY] PASS ') == 1 and
          inventory(tree) == expected, 'production policy or source mismatch')
    result = dict(source=source, command=cmd, log=sha(log), policy=sha(policy),
                  patch=sha(out/'reset.patch'), inventory=sha(out/'reset-inputs.json'),
                  hashes={p:sha(tree/p) for p in ('kernel.elf','BOOTX64.EFI','hobbyos.img')})
    return tree/'hobbyos.img', result


def run(args, receipt):
    out = args.output
    tools = [*BUILD['READERS'], Path(__file__), HERE/'test-platform-power.py', HERE/'memory_evidence.py',
             Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    sources = inventory(ROOT)
    image = sha(args.image)
    tree, control = BUILD['build'](out, sources, False, boot_menu=args.boot_menu)
    original = BUILD['payloads'](args.image, out/'production-payload', control)
    reset, derived = reset_image(out, tree, sources, control)
    modified = BUILD['payloads'](reset, out/'reset-payload', derived)
    check({k for k in original if original[k] != modified[k]} == {'kernel.elf'},
          'unexpected payload delta')
    receipt.update(image_sha256=image, shutdown=control, restart=derived)
    for smp in (1, 4):
        dest = out/f'smp{smp}'
        (dest/'model').mkdir(parents=True)
        for role, disk, build, identity, model in (
                ('shutdown', args.image, control, image, False),
                ('restart', reset, derived, derived['hashes']['hobbyos.img'], False),
                ('restart', args.image, control, image, True)):
            opts = argparse.Namespace(image=disk, output=dest/'model' if model else dest,
                                      firmware=args.firmware, smp=smp, baseline=False)
            fixture = Fixture(role, build, model=model)
            row = POWER['collect'](opts, role, fixture)
            check(identity == sha(disk) == row['inputs']['disk.img'], 'input image changed')
            check(len(fixture.attributes) == len(row['boots']), 'missing attribute readback')
            receipt['rows'].append(dict(smp=smp, policy=fixture.policy,
                                        attributes=fixture.attributes, **row))
    check(len({row['uuid'] for row in receipt['rows']}) == 6 and
          sum(len(row['boots']) for row in receipt['rows']) == 10, 'incomplete guest matrix')
    check(inventory(ROOT) == sources and image == sha(args.image) and
          receipt['tools'] == {p.name:sha(p) for p in tools}, 'test input drift')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--boot-menu', action='store_true', help='match a BOOT_MENU=1 production image')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file(), 'expected regular FAT image')
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    os.umask(0o077)
    args.output.mkdir(parents=True)
    receipt = dict(rows=[], hardware=False)
    try:
        run(args, receipt)
    except Exception as exc:
        receipt.update(status='REFUSED', error=str(exc))
        save(args.output/'refusal.json', receipt)
        raise
    receipt['status'] = 'PASS_UEFI_POWER'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
