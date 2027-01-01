#!/usr/bin/env python3
"""Exercise private copies of a production FAT image with OVMF and a USB keyboard."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import struct
import subprocess
import time
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import boot_protocol


def sha(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def prepare(folder, source, role, legacy):
    image = folder / 'disk.img'
    shutil.copyfile(source, image)
    kernel = folder / 'kernel.elf'
    loader = folder / 'BOOTX64.EFI'
    for entry, path in [('::/kernel.elf', kernel), ('::/EFI/BOOT/BOOTX64.EFI', loader)]:
        subprocess.run(['mcopy', '-i', image, entry, path], check=True, timeout=10)
    if role == 'no-logo':
        subprocess.run(['mdel', '-i', image, '::/EFI/images/logo.bmp'], check=True, timeout=10)
    elif role == 'no-font':
        subprocess.run(['mdel', '-i', image, '::/EFI/fonts/zap-light16.psf'], check=True, timeout=10)
    elif role == 'legacy-loader':
        require(sha(loader) != sha(legacy), 'legacy loader must be distinct')
        subprocess.run(['mcopy', '-o', '-i', image, legacy, '::/EFI/BOOT/BOOTX64.EFI'],
                       check=True, timeout=10)
        subprocess.run(['mcopy', '-o', '-i', image, '::/EFI/BOOT/BOOTX64.EFI', loader],
                       check=True, timeout=10)
        require(sha(loader) == sha(legacy), 'legacy loader readback failed')
    elif role in ('bad-entry', 'short-header'):
        elf = bytearray(kernel.read_bytes())
        require(elf[:6] == b'\x7fELF\x02\x01' and len(elf) >= 64, 'expected ELF64 input')
        if role == 'bad-entry':
            # Preserve all real segments but move the entry point outside them.
            struct.pack_into('<Q', elf, 24, 0)
        else:
            del elf[63:]
        kernel.write_bytes(elf)
        subprocess.run(['mcopy', '-o', '-i', image, kernel, '::/kernel.elf'], check=True, timeout=10)
        subprocess.run(['mcopy', '-o', '-i', image, '::/kernel.elf', kernel], check=True, timeout=10)
        require(kernel.read_bytes() == elf, 'negative ELF fixture readback failed')
    return {p.name: sha(p) for p in (image, kernel, loader)}


def readback(folder, monitor, data, role, extra=None, *, legacy=False):
    """Inspect both copies after mem/cpu, without asking the guest to validate itself."""
    def address(pattern):
        values = re.findall(pattern, data, re.M)
        require(len(values) == 1, f'missing or repeated address {pattern}')
        return int(values[0], 16)

    def capture(name, addr, size, virtual=False):
        require(0 < size <= 256 * 1024, f'bad readback size {name}')
        require(addr >= (0xffff800000000000 if virtual else 4096) and
                addr + size <= (1 << (64 if virtual else 32)), f'bad readback address {name}')
        cmd = 'memsave' if virtual else 'pmemsave'
        path = folder / (name+'.bin')
        monitor.sendall(f'{cmd} {addr:#x} {size} {path.name}\n'.encode())
        end = time.monotonic()+3
        while time.monotonic() < end:
            if path.exists() and path.stat().st_size == size:
                return path.read_bytes()
            time.sleep(.02)
        raise TimeoutError(f'missing QEMU memory readback {path}')

    pa = address(r'^\[PHYSICAL\]\[BOOT\] READY .* handoff=0x([0-9a-f]+) ')
    va = address(r'^\[KERNEL\] boot_info ptr=0x([0-9a-fA-F]+)$')
    size = 320 if legacy else 656
    raw = capture('original', pa, size)
    retained = capture('retained', va, size, True)
    original, view = boot_protocol.decode_pair(raw, retained, 2 if legacy else 3)
    require(bool(original[1]) == bool(view[1]) == (role != 'no-font'), 'unexpected font state')
    require(bool(original[2]) == bool(view[2]) == (role != 'no-logo'), 'unexpected logo state')
    for original_ptr, current_ptr in zip(original, view):
        if original_ptr:
            require(4096 <= original_ptr < 1 << 32 and current_ptr >= 0xffff800000000000,
                    'expected low physical and high virtual addresses')
        else:
            require(not current_ptr, 'unexpected replacement pointer')
    old = struct.unpack('<4Q', capture('original-map', original[4], 32))
    new = struct.unpack('<4Q', capture('retained-map', view[4], 32, True))
    base, size, stride, _ = old
    require(old[1:] == new[1:] and 40 <= stride <= 256 and not stride % 8 and
            0 < size <= 1024 * stride and not size % stride, 'map descriptor mismatch')
    table = capture('efi-descriptors', base, size)
    require(table == capture('kernel-descriptors', new[0], size, True), 'map copy mismatch')
    regions = []
    for offset in range(0, size, stride):
        kind, first, pages = struct.unpack_from('<I4xQ8xQ', table, offset)
        require(pages and not first % 4096 and first + pages*4096 <= 1 << 48, 'bad EFI extent')
        regions.append((first, first + pages*4096, kind))
    regions.sort()
    require(all(a[1] <= b[0] for a, b in zip(regions, regions[1:])), 'overlapping EFI regions')

    occupied = []

    def check(first, length, allowed=(2,)):
        stop = first + length
        total = sum(max(0, min(hi, stop)-max(lo, first))
                    for lo, hi, kind in regions if kind in allowed)
        require(length and total == length, f'wrong EFI reservation at {first:#x}')
        occupied.append((first, stop))

    check(pa, len(raw))
    check(original[4], 32)
    check(base, size)
    check(original[0], 32)
    fb, fb_bytes = struct.unpack_from('<QQ', capture('framebuffer', original[0], 32))
    require(fb and fb_bytes and all(lo >= fb+fb_bytes or hi <= fb or kind in (0, 11)
                                  for lo, hi, kind in regions), 'framebuffer overlaps RAM')
    occupied.append((fb, fb+fb_bytes))
    if original[1]:
        check(original[1], 16)
        hdr, glyphs = struct.unpack('<QQ', capture('font', original[1], 16))
        check(hdr, 4)
        magic, mode, height = struct.unpack('<HBB', capture('psf', hdr, 4))
        require(magic == 0x0436 and mode <= 5 and height, 'bad font descriptor')
        check(glyphs, (512 if mode & 1 else 256) * height)
    root = capture('rsdp-base', original[3], 20)
    require(root[:8] == b'RSD PTR ' and not sum(root) % 256, 'bad firmware root')
    if root[15] >= 2:
        length = int.from_bytes(capture('rsdp-length', original[3]+20, 4), 'little')
        require(36 <= length <= 4096, 'extended firmware root length')
        full = capture('rsdp', original[3], length)
        require(full.startswith(root) and not sum(full) % 256, 'bad extended firmware root')
        root = full
    check(original[3], len(root), (0, 2, 4, 6, 9, 10))
    if original[2]:
        check(original[2], 24)
        width, height, length, pixels = struct.unpack('<III4xQ', capture('logo', original[2], 24))
        require(length in (width*height*3, width*height*4), 'bad logo descriptor')
        check(pixels, length)
    elf = (folder/'kernel.elf').read_bytes()
    start = struct.unpack_from('<Q', elf, 32)[0]
    count = struct.unpack_from('<H', elf, 56)[0]
    segments = [struct.unpack_from('<II6Q', elf, start+56*i) for i in range(count)]
    loads = [s for s in segments if s[0] == 1 and s[6]]
    first = min(s[4] for s in loads) & ~4095
    last = (max(s[4]+s[6] for s in loads)+4095) & ~4095
    check(first, last-first)
    occupied.sort()
    require(all(a[1] <= b[0] for a, b in zip(occupied, occupied[1:])),
            'overlapping boot objects or kernel pages')
    if extra:
        extra(capture, root, regions)
    return {path.name: sha(path) for path in sorted(folder.glob('*.bin'))}


def verify_log(role, data, ps2_only=False, *, cpus=4, legacy=False):
    # Validate the finished file including output delivered during memory reads.
    negative = role in ('bad-entry', 'short-header')
    def once(message):
        require(data.count(message) == 1, f'{role}: expected once {message!r}')

    once('[UEFI] kernel.elf loaded.')
    require(not re.search(r'PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b', data), f'{role}: fatal output')
    if role == 'legacy-loader':
        once('[UEFI] Jumping to kernel...')
        once('[KERNEL] ENTRY OK')
        once('[PHYSICAL][BOOT] ERROR reason=bootinfo_magic')
        once('] ERROR')
        for forbidden in ('[PHYSICAL][BOOT] READY', '[PHYSICAL][HANDOFF] READY',
                          '[PMM] Initializing', '[BOOT][RUNTIME_READY]'):
            require(forbidden not in data, f'{role}: proceeded past handoff rejection')
    elif negative:
        once('[UEFI] ERROR: load_elf_kernel failed.')
        once('] ERROR')
        for forbidden in ('[UEFI] ELF mapped', '[UEFI] Jumping', '[KERNEL]', '[PHYSICAL][BOOT]'):
            require(forbidden not in data, f'{role}: proceeded past rejection')
    else:
        require('ERROR' not in data, f'{role}: unexpected error')
        require(re.search(r'^\[MEM\]\[SUMMARY\] PASS .*pmm_integrity=1 heap_integrity=1$', data, re.M),
                f'{role}: no verified memory census')
        require(re.search(rf'^\[CPU\]\[SUMMARY\] PASS .* logical_cpus={cpus} ', data, re.M),
                f'{role}: CPU count mismatch')
        once(f'[PHYSICAL][HANDOFF] READY version={1 if legacy else 2} reservations=checked')
        once('[UEFI] WARN: font not found.' if role == 'no-font' else '[UEFI] Font OK.')
        if role == 'no-logo':
            once('[UEFI] WARN: logo not found.')
            once('result=SKIPPED_NO_LOGO console_suspended=0')
        else:
            once('[UEFI] Logo OK.')
            once('result=COMPLETE console_suspended=0')
        for message in ('[UEFI] ELF mapped, entry_point=', '[UEFI] Jumping to kernel...',
                        '[KERNEL] ENTRY OK', '[PHYSICAL][BOOT] READY schema=1 early_sealed=1',
                        '[BOOT][SHELL_READY] PASS',
                        f'[BOOT][RUNTIME_READY] PASS cpus={cpus}/{cpus} scheduler=1 dpc=1 shell=1 input=1',
                        '[BOOT][TEST_READY] PASS autorun=0 selftests=0', '[KERNEL] Entering Main Loop.',
                        '[MEM][SUMMARY] PASS', '[CPU][SUMMARY] PASS'):
            once(message)
        if ps2_only:
            require('[XHCI] Keyboard ready!' not in data, 'unexpected USB keyboard')
        else:
            once('[XHCI] Keyboard ready!')
        require(re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] .*? slot=(\d+) ', data, re.M)
                == [str(i) for i in range(cpus)], 'incomplete or repeated CPU inventory')


def finish_diagnostic(log, proc):
    """Let the emulated UART finish a failed run without more guest input."""
    if not log.is_file():
        return
    deadline = time.monotonic() + 8
    while proc.poll() is None:
        with log.open('rb') as stream:
            stream.seek(max(0, os.fstat(stream.fileno()).st_size - 65536))
            tail = stream.read().replace(b'\r', b'')
        owner = max(0, tail.rfind(b'[PANIC][OWNER]'))
        if b'[PANIC]' not in tail and b'[EXCEPTION]' not in tail:
            return
        if b'[PANIC][DUMP_END] status=complete channel=serial\n' in tail[owner:]:
            return
        if time.monotonic() >= deadline:
            return
        time.sleep(.05)


def run(args, role, uart=None, silent=None, inspect=None, exercise=None, usb_only=False, ps2_only=False, usb_msi=False,
        *, geometry=None, cpu_topology=False):
    folder = args.output / role
    folder.mkdir()
    inputs = prepare(folder, args.image, role, args.legacy_loader)
    captures = {}
    boundary = None
    code = args.firmware / 'OVMF_CODE_4M.fd'
    variables = args.firmware / 'OVMF_VARS_4M.fd'
    shutil.copyfile(variables, folder / 'vars.fd')
    inputs.update({p.name: sha(p) for p in (code, variables)})
    cpus, smp, mib = 4, '4', 1024
    if geometry is not None:
        sockets, cores, threads, mib = geometry
        cpus = sockets*cores*threads
        require(all(type(x) is int and x > 0 for x in geometry) and cpus <= 2048,
                'invalid guest geometry')
        smp = f'{cpus},sockets={sockets},cores={cores},threads={threads}'
    argv = ['qemu-system-x86_64', '-machine', 'q35,accel=' + args.accel,
            '-cpu', 'host' if args.accel == 'kvm' else 'max', '-smp', smp, '-m', f'{mib}M',
            '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
            '-drive', 'if=pflash,format=raw,unit=1,file=vars.fd',
            '-drive', 'format=raw,file=disk.img', '-display', 'none', '-net', 'none',
            '-monitor', 'unix:monitor,server=on,wait=off',
            '-no-reboot', '-no-shutdown', '-device', 'qemu-xhci,id=xhci',
            '-device', 'usb-kbd,bus=xhci.0']
    if usb_msi:
        require(usb_only and not ps2_only, 'MSI requires USB keyboard')
        argv[-3] = 'nec-usb-xhci,id=xhci,msi=on,msix=off'
    if ps2_only:
        require(not usb_only and exercise is not None, 'incompatible keyboard exercise')
        argv = argv[:-4]
        argv[2] += ',i8042=on'
    if usb_only:
        argv[2] += ',i8042=off'
    argv.extend(uart(folder, inputs) if uart else ['-serial', 'file:console.log'])
    (folder / 'launch.json').write_text(json.dumps(dict(inputs=inputs, command=argv), indent=2)+'\n')
    log = folder / 'console.log'
    start = time.monotonic()
    with (folder / 'qemu.log').open('wb') as stderr, socket.socket(socket.AF_UNIX) as monitor:
        proc = subprocess.Popen(argv, cwd=folder, stdout=stderr, stderr=stderr)

        def text():
            return log.read_bytes().decode('ascii', 'replace').replace('\r', '') if log.exists() else ''

        def wait_for(pattern):
            while time.monotonic() - start < args.timeout:
                require(proc.poll() is None, f'{role}: QEMU exited early')
                current = text()
                if re.search(pattern, current, re.M):
                    return
                require(not re.search(r'PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b|\] ERROR[: ]', current),
                        f'{role}: unexpected failure, see {log}')
                time.sleep(.05)
            raise TimeoutError(f'{role}: {pattern!r} absent, see {log}')

        def type_command(word):
            for key in [*word, 'ret']:
                if key == ' ':
                    key = 'spc'
                monitor.sendall(f'sendkey {key} 50\n'.encode())
                time.sleep(.18)

        try:
            negative = role in ('bad-entry', 'short-header')
            if silent:
                monitor.settimeout(5)
                while not (folder/'monitor').exists():
                    require(proc.poll() is None and time.monotonic()-start < 10, 'QEMU did not start')
                    time.sleep(.05)
                monitor.connect(f'/proc/{proc.pid}/cwd/monitor')
                captures = silent(folder, monitor, start, args.timeout)
            elif role == 'legacy-loader':
                wait_for(r'^\[PHYSICAL\]\[BOOT\] ERROR reason=bootinfo_magic$')
                time.sleep(.5)
            elif negative:
                wait_for(r'^\[UEFI\] ERROR: load_elf_kernel failed\.$')
                time.sleep(.5)
            else:
                wait_for(r'^\[KERNEL\] Entering Main Loop\.$')
                # Keep the monitor path short even in deeply nested workspaces.
                monitor.settimeout(3)
                monitor.connect(f'/proc/{proc.pid}/cwd/monitor')
                type_command('mem')
                wait_for(r'^\[MEM\]\[SUMMARY\] PASS .*pmm_integrity=1 heap_integrity=1$')
                type_command('cpu topology' if cpu_topology else 'cpu')
                wait_for(rf'^\[CPU_TOPOLOGY\]\[CPU\] .* slot={cpus-1} .* native_model=\d+ .*llc_index=\d+$')
                def extra(capture, root, regions):
                    inspect(folder, capture, root, regions, type_command, wait_for, text)
                captures = readback(folder, monitor, text(), role, extra if inspect else None)
                if exercise:
                    boundary = len(text())
                    verify_log(role, text()[:boundary], ps2_only, cpus=cpus)
                    exercise(folder, monitor, type_command, wait_for, text)
                require('[PANIC]' not in text(), f'{role}: late panic, see {log}')
        except Exception:
            # Keep the original failure, including when collection itself fails.
            try:
                finish_diagnostic(log, proc)
            except OSError as error:
                print(f'{role}: incomplete diagnostic collection ({error})', file=sys.stderr)
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
                    raise
    require(proc.returncode == 0, f'{role}: unclean QEMU termination {proc.returncode}')
    if not silent:
        verify_log(role, text()[:boundary], ps2_only, cpus=cpus)
    if not uart:
        print('PASS', role, sha(log), flush=True)
    return dict(role=role, inputs=inputs, captures=captures, serial_sha256=None if silent else sha(log), launch_sha256=sha(folder/'launch.json'),
                elapsed_seconds=round(time.monotonic()-start, 3), qemu_exit=proc.returncode)


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--legacy-loader', type=Path, required=True,
                        help='Unversioned BOOTX64.EFI from the pre-handoff build (85d709e)')
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--timeout', type=int, default=90, help='Seconds per boot')
    args = parser.parse_args()
    args.firmware = args.firmware.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=False)
    image_hash = sha(args.image)
    legacy_hash = sha(args.legacy_loader)
    rows = [run(args, role) for role in ['production', 'legacy-loader', 'no-logo', 'no-font', 'bad-entry', 'short-header']]
    require(image_hash == sha(args.image) == rows[0]['inputs']['disk.img'], 'input image changed')
    require(legacy_hash == sha(args.legacy_loader) == rows[1]['inputs']['BOOTX64.EFI'],
            'legacy loader changed')
    reference = rows[0]['inputs']
    for row in rows[1:]:
        changed = {k for k, v in row['inputs'].items() if v != reference[k]}
        expected = {'disk.img'}
        if row['role'] == 'legacy-loader':
            expected.add('BOOTX64.EFI')
        elif row['role'] in ('bad-entry', 'short-header'):
            expected.add('kernel.elf')
        require(changed == expected, f"unexpected modified payloads in {row['role']}")
    result = dict(status='PASS_PLATFORM_BOOT', image_sha256=image_hash, rows=rows, script_sha256=sha(Path(__file__)),
                  decoder_sha256=sha(Path(boot_protocol.__file__)))
    (args.output / 'receipt.json').write_text(json.dumps(result, indent=2) + '\n')
    print(result['status'])


if __name__ == '__main__':
    main()
