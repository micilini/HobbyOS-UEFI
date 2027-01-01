#!/usr/bin/env python3
"""Compare stock Acer 8042 restart selection with absent hardware and a near match.

All three Q35/KVM guests receive commands from the same virtual USB
keyboard. Only the simulated SMBIOS product and QEMU 8042 presence vary.
"""
import argparse
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess

HERE = Path(__file__).resolve().parent
UEFI = runpy.run_path(str(HERE/'test-uefi-power.py'))
POWER, BUILD = UEFI['POWER'], UEFI['BUILD']
check, sha, save = POWER['check'], POWER['sha'], POWER['save']
CASES = [('advertised', 'AOA110', True), ('absent', 'AOA110', False),
         ('near-match', 'AOA1100', True)]


def compact(path):
    digest = sha(path)
    subprocess.run(['fallocate', '--dig-holes', path], timeout=20, check=True)
    check(sha(path) == digest, 'disk changed during compaction')


class KeyboardFixture(UEFI['Fixture']):
    def __init__(self, build, product, present):
        super().__init__('restart', build)
        self.product, self.present = product, present
        self.keyboard = product == 'AOA110' and present
        self.policy = 'acer-aoa110' if product == 'AOA110' else 'default'
        self.planned = '8042 port=0x64' if self.keyboard else 'acpi-reset port=0xcf9'
        self.executed = self.planned+' polls=1000000'

    def options(self, folder, inputs):
        self.trace = folder/'keyboard.trace'
        options = super().options(folder, inputs)
        # The common launch command already selects i8042=off. Verify
        # every override against the FADT in the actual guest on both boots.
        if self.present:
            options.extend(['-machine', 'i8042=on'])
        return options + ['-smbios', 'type=1,manufacturer=Acer,product='+self.product,
                          '-trace', 'enable=pckbd_kbd_write_command,file=keyboard.trace']

    def pulse_count(self, after):
        lines = self.trace.read_bytes().splitlines()
        commands = []
        for line in lines:
            match = re.fullmatch(rb'pckbd_kbd_write_command 0x([0-9a-fA-F]{2})', line)
            check(match, 'unexpected keyboard trace '+repr(line))
            commands.append(int(match[1], 16))
        check(bool(commands) == self.present, 'controller traffic and presence disagree')
        count = commands.count(0xfe)
        check(count == int(after and self.keyboard), 'unexpected 8042 reset pulse count')
        return count

    def inspect(self, folder, data, capture, root, regions):
        witness = self.pulse_count(bool(self.attributes))
        runtime = UEFI['runtime'](folder, capture, log=data, smbios=(b'Acer', self.product.encode()))
        tables = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
        fadts = [folder/f'sdt-{i}.bin' for i, sig, *_ in tables if sig == 'FACP']
        check(len(fadts) == 1 and all(t[1] != 'SSDT' for t in tables), 'unexpected ACPI tables')
        raw = fadts[0].read_bytes()
        check(len(raw) == 244 and raw[8] == 3 and not sum(raw) % 256, 'wrong FADT')
        arch, = struct.unpack_from('<H', raw, 109)
        flags, = struct.unpack_from('<I', raw, 112)
        space, width, bit, access, port, value = struct.unpack_from('<4BQB', raw, 116)
        check(arch == (2 if self.present else 0) and flags & (1 << 10) and
              not flags & (1 << 20) and access in (0,1) and
              (space,width,bit,port,value) == (1,8,0,0xcf9,0x0f),
              'invalid keyboard declaration or competing ACPI reset')
        self.attributes.append(dict(runtime=runtime, fadt=sha(fadts[0]), arch=arch, pulses=witness))


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), HERE/'test-platform-power.py',
             HERE/'test-uefi-power.py', HERE/'memory_evidence.py', Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    sources = BUILD['inventory'](HERE.parent)
    receipt['image_sha256'] = sha(args.image)
    tree, control = BUILD['build'](args.output, sources, False, boot_menu=args.boot_menu)
    receipt['control'] = control
    compact(tree/'hobbyos.img')
    receipt['payload'] = BUILD['payloads'](args.image, args.output/'payload', control)
    for label, product, present in CASES:
        dest = args.output/label
        dest.mkdir()
        opts = argparse.Namespace(output=dest, image=args.image, firmware=args.firmware,
                                  smp=4, baseline=False)
        fixture = KeyboardFixture(control, product, present)
        row = POWER['collect'](opts, 'restart', fixture)
        check(sha(args.image) == receipt['image_sha256'] == row['inputs']['disk.img'] and
              len(fixture.attributes) == len(row['boots']) == 2, 'wrong disk or missing readback')
        count = fixture.pulse_count(True)
        compact(dest/'restart/disk.img')
        receipt['rows'].append(dict(label=label, product=product, present=present, pulses=count,
                                    trace=sha(fixture.trace), attributes=fixture.attributes, **row))
    check(len({r['uuid'] for r in receipt['rows']}) == len(CASES) and
          BUILD['inventory'](HERE.parent) == sources and
          receipt['tools'] == {p.name:sha(p) for p in tools}, 'guest identity or input drift')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--boot-menu', action='store_true')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file(), 'expected regular FAT image')
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    os.umask(0o077)
    args.output.mkdir(parents=True)
    receipt = dict(smp=4, hardware=False, simulated_smbios=True, rows=[])
    try:
        run(args, receipt)
    except Exception as exc:
        receipt.update(status='REFUSED', error=str(exc))
        save(args.output/'refusal.json', receipt)
        raise
    receipt['status'] = 'PASS_KEYBOARD_RESET'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
