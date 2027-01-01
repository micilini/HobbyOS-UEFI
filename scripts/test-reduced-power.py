#!/usr/bin/env python3
"""Exercise hardware-reduced power with a private Q35 firmware handoff.

Production must power off through UEFI without touching the sleep ports.
It must restart cold without an 8042 and warm with one, then boot again.
A separate test kernel removes only the reduced-platform preference. It
must write both sleep bytes in order before falling back to UEFI.
"""
import argparse
import difflib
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
ADAPTER = HERE/'efi-reduced-fixture.h'
STARTER = 'bootloader/src/starter.c'
MARKER = '    EFI_STATUS status = prepare_low(prepared_boot_info, &boot_info);'


def compact(path):
    """Reclaim zero blocks only on new, isolated test images."""
    digest = sha(path)
    subprocess.run(['fallocate', '--dig-holes', path], check=True, timeout=20)
    check(sha(path) == digest, 'disk changed during hole punching')
    return digest


def build(args, receipt, inputs):
    out = args.output
    tree = out/'loader-source'
    for name, digest in inputs.items():
        if not name.startswith(('bootloader/', 'shared/')) and name not in ('makefile', 'scripts/serial-build-id.py'):
            continue
        dst = tree/name
        dst.parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(args.source/name, dst)
        check(sha(dst) == digest, 'source copy changed')
    cmd = ['make', '-j4', 'BOOTX64.EFI', 'BOOT_MENU='+str(int(args.boot_menu))]
    env = dict(PATH='/usr/bin:/bin', HOME=str(tree), TMPDIR=str(tree), LC_ALL='C',
               HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks', PYTHONDONTWRITEBYTECODE='1')

    def compile_loader(label):
        log = out/(label+'.log')
        with log.open('wb') as stream:
            subprocess.run(cmd, cwd=tree, env=env, stdout=stream, stderr=subprocess.STDOUT,
                           check=True, timeout=60)
        raw = log.read_text()
        check('warning:' not in raw and 'error:' not in raw and not (tree/'kernel.elf').exists(),
              'unexpected compiler diagnostic or kernel build')
        receipt[label] = dict(command=cmd, log=sha(log), loader=sha(tree/'BOOTX64.EFI'))
        return sha(tree/'BOOTX64.EFI')

    # First prove the same toolchain and sources reproduce the stock loader.
    source = BUILD['source_id'](inputs)
    stock = compile_loader('stock')
    stock_hashes = {'kernel.elf':sha(args.source/'kernel.elf'), 'BOOTX64.EFI':stock}
    original = BUILD['payloads'](args.image, out/'production-payload', dict(hashes=stock_hashes))
    marker = BUILD['PRODUCTION'] + source.encode() + b' rx=0\n'
    kernel = (out/'production-payload/kernel.elf').read_bytes()
    check(kernel.count(BUILD['PRODUCTION']) == kernel.count(marker) == 1, 'wrong production ELF identity')
    check(b'acpi-reduced-s5\0' in kernel, 'kernel lacks reduced sleep')
    if not args.shutdown_only:
        check(b'uefi-warm\0' in kernel, 'kernel lacks warm restart')

    path = tree/STARTER
    before = path.read_text()
    hook = 'void start_kernel(EFI_HANDLE ImageHandle, void *entry_point, BootInfo *prepared_boot_info)'
    check(before.count(MARKER) == before.count(hook) == 1, 'handoff hook changed')
    after = before.replace(hook, '#define HOBBYOS_Q35_REDUCED_FIXTURE 1\n'
                           '#include "efi-reduced-fixture.h"\n\n'+hook).replace(MARKER,
        '    if (!reduced_handoff(prepared_boot_info))\n'
        '        stop_before_handoff(prepared_boot_info, "reduced-fixture",\n'
        '                            (BootFailure){"invalid-guest", EFI_ABORTED});\n'+MARKER)
    path.write_text(after)
    shutil.copyfile(ADAPTER, path.with_name(ADAPTER.name))
    delta = out/'starter.patch'
    delta.write_text(''.join(difflib.unified_diff(before.splitlines(True), after.splitlines(True),
                                                 'a/'+STARTER, 'b/'+STARTER)))
    loader = compile_loader('reduced')
    check(stock != loader, 'fixture did not change the loader')
    image = out/'reduced.img'
    shutil.copyfile(args.image, image)
    subprocess.run(['mcopy', '-o', '-i', image, tree/'BOOTX64.EFI', '::/EFI/BOOT/BOOTX64.EFI'],
                   check=True, timeout=15)
    hashes = {**stock_hashes, 'BOOTX64.EFI':loader}
    modified = BUILD['payloads'](image, out/'reduced-payload', dict(hashes=hashes))
    check({p for p in original if original[p] != modified[p]} == {'EFI/BOOT/BOOTX64.EFI'},
          'unexpected FAT payload delta')
    receipt.update(patch=sha(delta), source=source, stock_payload=original, reduced_payload=modified,
                   reduced_image=compact(image))
    return image, hashes


def register_image(args, receipt, inputs, image, hashes):
    """Keep the production loader fixture and replace only the copied ELF."""
    out = args.output/'register-first'
    tree = out/'source'
    for name in inputs:
        dst = tree/name
        dst.parent.mkdir(exist_ok=True, parents=True)
        shutil.copyfile(args.source/name, dst)
    check(BUILD['inventory'](tree) == inputs, 'changed inputs before derivative')
    name = 'kernel/src/power/power.c'
    path = tree/name
    before = path.read_bytes()
    term = b'policy.prefer_efi_shutdown || (plan && plan->reduced)'
    check(before.count(term) == 1, 'reduced shutdown preference changed')
    after = before.replace(term, b'policy.prefer_efi_shutdown')
    path.write_bytes(after)
    patch = out/'preference.patch'
    patch.write_text(''.join(difflib.unified_diff(before.decode().splitlines(True),
                     after.decode().splitlines(True), 'a/'+name, 'b/'+name)))
    expected = {**inputs, name:sha(path)}
    source = BUILD['source_id'](expected)
    check(source != receipt['source'] and BUILD['inventory'](tree) == expected,
          'unexpected derivative source delta')
    save(out/'inputs.json', expected)

    cmd = ['make', '-j4', 'production-image', 'BOOT_MENU='+str(int(args.boot_menu))]
    env = dict(PATH='/usr/bin:/bin', HOME=str(tree), TMPDIR=str(tree), LC_ALL='C',
               HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks', PYTHONDONTWRITEBYTECODE='1')
    log = out/'build.log'
    with log.open('wb') as stream:
        subprocess.run(cmd, cwd=tree, env=env, stdout=stream, stderr=subprocess.STDOUT,
                       check=True, timeout=300)
    policy = tree/'artifacts/build/baremetal-boot-trace/production-test-policy.log'
    kernel = tree/'kernel.elf'
    marker = BUILD['PRODUCTION'] + source.encode() + b' rx=0\n'
    raw = kernel.read_bytes()
    check(policy.read_text().count('[BOOT][PRODUCTION_TEST_POLICY] PASS ') == 1 and
          raw.count(BUILD['PRODUCTION']) == raw.count(marker) == 1 and
          sha(tree/'BOOTX64.EFI') == receipt['stock']['loader'] and
          BUILD['inventory'](tree) == expected, 'invalid derivative build')
    candidate = out/'register-first.img'
    shutil.copyfile(image, candidate)
    subprocess.run(['mcopy', '-o', '-i', candidate, kernel, '::/kernel.elf'], check=True, timeout=15)
    modified = {**hashes, 'kernel.elf':sha(kernel)}
    payload = BUILD['payloads'](candidate, out/'payload', dict(hashes=modified))
    check({p for p in payload if payload[p] != receipt['reduced_payload'][p]} == {'kernel.elf'},
          'unexpected guest payload change')
    receipt['derivative'] = dict(source=source, parent=receipt['source'], patch=sha(patch),
        command=cmd, log=sha(log), policy=sha(policy), inputs=sha(out/'inputs.json'),
        build_image=compact(tree/'hobbyos.img'), payload=payload, image=compact(candidate))
    return candidate, modified


def readback(folder, capture, root, regions, i8042):
    """Derive the expected copies from unmodified OVMF bytes read via QMP."""
    rsdp, = struct.unpack_from('<Q', (folder/'original.bin').read_bytes(), 40)
    xsdt, fadt = rsdp + 4096, rsdp + 8192
    check(len(root) == 36 and rsdp % 4096 == 0 and
          any(lo <= rsdp and hi >= fadt+4096 and kind == 9 for lo, hi, kind in regions),
          'missing private ACPI reclaim pages')
    magic, original = struct.unpack('<8sQ', capture('fixture', rsdp+64, 16))
    check(magic == b'HOBRED01', 'missing fixture marker')

    def original_bytes(label, where, size):
        check((where+size <= rsdp or where >= fadt+4096) and
              any(lo <= where and hi >= where+size and kind in (4, 6, 9, 10)
                  for lo, hi, kind in regions), 'original table not separately reserved')
        return bytearray(capture('ovmf-'+label, where, size))

    def seal(raw, offset, size):
        raw[offset] = 0
        raw[offset] = -sum(raw[:size]) & 255

    # The common reader verifies every root entry and the indirect DSDT.
    items = UEFI['BOARD']['acpi']['firmware'](capture, root, regions)
    slots = [i for i, tag, pa, size, rev in items if tag == 'FACP' and
             (pa, size, rev) == (fadt, 268, 5)]
    check(len(slots) == sum(r[1] == 'FACP' for r in items) == 1, 'wrong reduced FADT')
    slot = slots[0]
    r = original_bytes('rsdp', original, 36)
    check(r[:8] == b'RSD PTR ' and r[9:16] == b'BOCHS \x02' and
          not sum(r[:20]) % 256 and not sum(r) % 256, 'invalid original RSDP')
    old_xsdt, = struct.unpack_from('<Q', r, 24)
    struct.pack_into('<IIQ', r, 16, 0, 36, xsdt)
    seal(r, 8, 20)
    seal(r, 32, 36)
    check(r == root, 'unexpected RSDP changes')
    x = original_bytes('xsdt', old_xsdt, 36+8*len(items))
    check(x[:4] == b'XSDT' and not sum(x) % 256, 'invalid original XSDT')
    old_fadt, = struct.unpack_from('<Q', x, 36+8*slot)
    struct.pack_into('<Q', x, 36+8*slot, fadt)
    seal(x, 9, len(x))
    check(x == (folder/'xsdt.bin').read_bytes(), 'unexpected XSDT changes')
    f = original_bytes('fadt', old_fadt, 244)
    check(struct.unpack_from('<4sIB', f) == (b'FACP', 244, 3) and not sum(f) % 256 and
          f[64:68] == struct.pack('<I', 0x604) and not f[114] & 0x10, 'wrong stock FADT')
    boot_arch, = struct.unpack_from('<H', f, 109)
    check(f[10:24] == b'BOCHS BXPC    ' and boot_arch == (2 if i8042 else 0),
          'wrong QEMU identity or 8042 declaration')
    struct.pack_into('<IB', f, 4, 268, 5)
    f[48:96] = bytes(48)
    f[114] |= 0x10
    f[148:244] = bytes(96)
    f.extend(b''.join(struct.pack('<4BQ', 1, 8, 0, 1, p) for p in (0xa40, 0xa41)))
    seal(f, 9, len(f))
    check(f == (folder/f'sdt-{slot}.bin').read_bytes(), 'unexpected FADT changes')
    dsdt, = struct.unpack_from('<Q', f, 140)
    return dict(original=[original,old_xsdt,old_fadt], copy=[rsdp,xsdt,fadt], boot_arch=boot_arch,
                dsdt=dsdt, dsdt_sha256=sha(folder/'dsdt.bin'))


class Fixture:
    def __init__(self, role, hashes, source, i8042, *, register_first=False):
        self.role, self.hashes, self.source = role, hashes, source
        self.i8042 = i8042
        self.register_first = register_first
        self.plan = POWER['PLAN'].replace('pm1a=0x604', 'pm1a=0x0')
        self.tables = []
        if register_first:
            check(role == 'shutdown' and not i8042, 'unexpected derivative role')
            self.planned = 'acpi-reduced-s5 port=0xa40'
            self.executed = self.planned+' polls=1000000'
        else:
            method = 'uefi-shutdown' if role == 'shutdown' else 'uefi-warm' if i8042 else 'uefi-reset'
            self.planned = method+' port=0x0 reason=platform-preference'
            self.executed = method+' port=0x0 polls=0'

    def options(self, folder, inputs):
        self.folder = folder
        check(all(inputs[name] == value for name, value in self.hashes.items()), 'FAT files changed')
        check(compact(folder/'disk.img') == inputs['disk.img'], 'disk changed')
        # Separate character devices identify each destination. Both append
        # their exact writes to a common stream to establish the order.
        # The shared launcher selects i8042=off. For the warm profile only,
        # override this property and require bit 1 in both copies on each boot.
        options = ['-machine', 'i8042=on'] if self.i8042 else []
        for name, port, read in [('control',0xa40,0xa5), ('status',0xa41,0x5a)]:
            options += ['-chardev', f'file,id={name},path={name}.bin,logfile=order.bin,logappend=on',
                        '-device', f'isa-debugcon,iobase={port:#x},readback={read:#x},chardev={name}']
        return options

    def ports(self, end):
        expected = [b'\x80', b'\x20', b'\x80\x20'] if end and self.register_first else [b'']*3
        data = {name:(self.folder/(name+'.bin')).read_bytes() for name in ('status','control','order')}
        check(list(data.values()) == expected, 'unexpected sleep I/O '+repr(data))
        return {k:v.hex() for k,v in data.items()}

    def inspect(self, folder, data, capture, root, regions):
        self.ports(False)
        result = readback(folder, capture, root, regions, self.i8042)
        check(data.splitlines().count(f"[AML] kind=DSDT physical={result['dsdt']:#x} status=ok") == 1,
              'AML address differs from original DSDT')
        result['runtime'] = UEFI['runtime'](folder, capture, False, data)
        self.tables.append(result)

    def verify(self, data, image):
        check(image == self.source and data.count('[POWER_FIRMWARE]') == 1 and
              data.splitlines().count('[POWER_FIRMWARE] reset-system=ready policy=default') == 1,
              'unexpected production marker or firmware not ready')
        check(data.count('[AML]') == 1 and len(re.findall(
              r'^\[AML\] kind=DSDT physical=0x[0-9a-f]+ status=ok$', data, re.M)) == 1,
              'unexpected AML plan')


def power_proof(boot, tail, role, smp, baseline, fixture):
    """Only the register-first derivative can emit the two fallback records."""
    extra = []
    if fixture.register_first:
        extra = ['[POWER] request=shutdown stage=fallback method=uefi-shutdown reason=no-effect polls=0',
                 '[POWER] request=shutdown stage=execute method=uefi-shutdown port=0x0 polls=0']
        end = '\n'.join(extra)+'\n'
        check(tail.endswith(end), 'missing terminal UEFI fallback')
        tail = tail[:-len(end)]
    proof = POWER['power_proof'](boot, tail, role, smp, baseline, fixture)
    check(tail.endswith(proof['markers'][-1]+'\n'), 'unexpected data following primary request')
    proof['markers'].extend(extra)
    return proof


def run(args, receipt):
    tools = [*BUILD['READERS'], Path(__file__), ADAPTER, HERE/'test-platform-power.py',
             HERE/'test-uefi-power.py', HERE/'memory_evidence.py', Path(shutil.which('qemu-system-x86_64'))]
    receipt['tools'] = {p.name:sha(p) for p in tools}
    receipt['production_image'] = sha(args.image)
    inputs = BUILD['inventory'](args.source)
    save(args.output/'inputs.json', inputs)
    image, hashes = build(args, receipt, inputs)
    roles = [('shutdown', False, False)]
    if not args.shutdown_only:
        roles.extend([('restart', False, False), ('restart', True, False)])
    roles.append(('shutdown', False, True))
    # Keep the common reader used by other fixtures untouched. Extend the
    # marker grammar only in this run's private collector namespace.
    collector = runpy.run_path(str(HERE/'test-platform-power.py'))
    collector['replay'].__globals__['power_proof'] = power_proof
    for role, i8042, register_first in roles:
        dest = args.output
        disk, payload = image, hashes
        source, expected = receipt['source'], receipt['reduced_image']
        if register_first:
            disk, payload = register_image(args, receipt, inputs, image, hashes)
            source, expected = receipt['derivative']['source'], receipt['derivative']['image']
            dest = args.output/'register-first'
        elif i8042:
            dest = args.output/'i8042'
            dest.mkdir()
        opts = argparse.Namespace(output=dest, image=disk, firmware=args.firmware,
                                  smp=args.smp, baseline=False)
        fixture = Fixture(role, payload, source, i8042, register_first=register_first)
        row = collector['collect'](opts, role, fixture)
        check(len(fixture.tables) == len(row['boots']) and
              expected == sha(disk) == row['inputs']['disk.img'],
              'missing table checks or changed disk')
        receipt['rows'].append(dict(**row, i8042=i8042, register_first=register_first,
                                    ports=fixture.ports(True), tables=fixture.tables))
    check(len({r['uuid'] for r in receipt['rows']}) == len(roles) and
          receipt['reduced_image'] == sha(image) and
          inputs == BUILD['inventory'](args.source) and receipt['production_image'] == sha(args.image)
          and receipt['tools'] == {p.name:sha(p) for p in tools}, 'input drift or duplicate VM')


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True, help='regular production FAT image')
    parser.add_argument('--source', type=Path, help='matching build directory, defaults to image directory')
    parser.add_argument('--output', type=Path, required=True, help='new isolated directory')
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--boot-menu', action='store_true')
    parser.add_argument('--smp', type=int, choices=[1,4], default=4)
    parser.add_argument('--shutdown-only', action='store_true', help='omit both restart VMs')
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    check(args.image.is_file() and args.image.stat().st_size == 64*1024*1024, 'expected 64 MiB FAT file')
    args.source = (args.source or args.image.parent).resolve(strict=True)
    args.output = args.output.resolve()
    args.firmware = args.firmware.resolve(strict=True)
    os.umask(0o077)
    args.output.mkdir(parents=True)
    receipt = dict(rows=[], smp=args.smp, hardware=False, synthetic_reduced_registers=True)
    try:
        run(args, receipt)
    except Exception as exc:
        receipt.update(status='REFUSED', error=str(exc))
        save(args.output/'refusal.json', receipt)
        raise
    receipt['status'] = 'PASS_REDUCED_SHUTDOWN' if args.shutdown_only else 'PASS_REDUCED_POWER'
    save(args.output/'receipt.json', receipt)
    print(receipt['status'], sha(args.output/'receipt.json'))


if __name__ == '__main__':
    main()
