#!/usr/bin/env python3
"""Observe the x86-64 EFI loader on q35 without ever supplying serial input."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shutil
import socket
import struct
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
HOST = ROOT / 'scripts/early-diagnostic-host.c'
BANNER = b'HobbyOS Started (UEFI Bootloader)\r\n'
OPEN = b'[UEFI] kernel.elf loaded.\r\n'
MAPPED = b'[UEFI] ELF mapped, entry_point=0x'
JUMP = b'[UEFI] Jumping to kernel...\r\n'
ENTRY = b'[KERNEL] ENTRY OK\r\n'
STOP = b'[UEFI][STOP]'
NO_GOP = ('no-gop', 'no-gop-missing')
REMOVE = {'lost-volume': (BANNER, b'[UEFI] Starting Bootloader...'),
          'lost-read': (OPEN, MAPPED), 'after-load': (MAPPED, b'[UEFI] MemoryMap OK.')}
ROLES = (*NO_GOP, 'missing', 'short-header', 'bad-entry', *REMOVE, 'normal')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}


def require(value, reason):
    if not value:
        raise ValueError(reason)


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def record(path, data):
    path.write_text(json.dumps(data, indent=2) + '\n')


def run_host(out):
    out.mkdir()
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(out),
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    inputs = [HOST, Path(__file__).resolve(), ROOT / 'bootloader/src/starter.c', ROOT / 'bootloader/src/gop.c',
              *(ROOT/'bootloader/src').glob('*.h'), *(ROOT/'shared').glob('*.h')]
    hashes = {str(p): sha(p) for p in sorted(inputs)}
    record(out/'sources.json', hashes)
    for mode, extra in MODES.items():
        exe = out / mode
        cmd = ['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-g',
               '-fno-pie', '-no-pie', '-fshort-wchar', '-DGNU_EFI_USE_MS_ABI',
               '-I/usr/include/efi', '-I/usr/include/efi/x86_64', *extra, str(HOST), '-o', str(exe)]
        for phase, args in [('build', cmd), ('run', [str(exe)])]:
            r = subprocess.run(args, env=env, capture_output=True, text=True, timeout=30)
            record(out/f'{mode}-{phase}.json', dict(argv=args, exit=r.returncode,
                                                    stdout=r.stdout, stderr=r.stderr))
            require(not r.returncode and not r.stderr, (mode, phase, r.stderr[-500:]))
        require(r.stdout == 'EFI_STOP checks=14 active=6 closing=3 exited=1 gop=4 PASS\n', mode)
    require(all(sha(p) == hashes[str(p)] for p in inputs), 'host sources changed')


def prepare(folder, original, role):
    image = folder/'disk.img'
    shutil.copyfile(original, image)

    def extract(name):
        return subprocess.run(['mtype', '-i', str(image), name], check=True,
                              capture_output=True, timeout=15).stdout

    loader = extract('::/EFI/BOOT/BOOTX64.EFI')
    kernel = extract('::/kernel.elf')
    require(loader[:2] == b'MZ' and kernel[:6] == b'\x7fELF\x02\x01' and
            len(kernel) >= 64 and struct.unpack_from('<Q', kernel, 24)[0], 'expected EFI and ELF64 input')
    if role in ('missing', 'no-gop-missing'):
        subprocess.run(['mdel', '-i', str(image), '::/kernel.elf'], check=True, timeout=10)
        listing = subprocess.run(['mdir', '-b', '-i', str(image), '::/'], check=True,
                                 capture_output=True, timeout=10).stdout
        require(b'kernel.elf' not in listing.lower(), 'kernel still present')
        kernel = b''
    elif role in ('bad-entry', 'short-header'):
        kernel = kernel[:24] + bytes(8) + kernel[32:] if role == 'bad-entry' else kernel[:63]
        file = folder/'kernel.elf'
        file.write_bytes(kernel)
        subprocess.run(['mcopy', '-o', '-i', str(image), str(file), '::/kernel.elf'], check=True, timeout=10)
        require(extract('::/kernel.elf') == kernel, 'changed kernel readback')
    require(extract('::/EFI/BOOT/BOOTX64.EFI') == loader, 'loader changed')
    return dict(disk=sha(image), loader=hashlib.sha256(loader).hexdigest(),
                kernel=hashlib.sha256(kernel).hexdigest() if kernel else None)


def verify(role, raw, evidence):
    require(raw.count(BANNER) == 1 and raw.count(b'[SERIAL][UEFI] order=0 io=0x03F8 ') == 1 and
            b' tx=ready\r\n' in raw, 'missing or repeated loader and UART')
    for marker in (b'UEFI Interactive Shell', b'Shell>', b'BdsDxe: failed', b'PANIC', b'[EXCEPTION]'):
        require(marker not in raw, f'unexpected fallback or fault {marker!r}')
    require(bool(evidence['display']) == (role not in NO_GOP), 'wrong PCI display population')
    if role in REMOVE:
        trigger, limit = REMOVE[role]
        cut = evidence['cut']
        require(0 < cut < len(raw) and trigger in raw[:cut] and limit not in raw[:cut] and
                evidence['deleted'] and hashlib.sha256(raw[:cut]).hexdigest() == evidence['prefix'],
                'invalid device removal boundary')
    if role in ('normal', 'after-load'):
        milestones = (BANNER, OPEN, MAPPED, b'[UEFI] MemoryMap OK.', JUMP, ENTRY)
        require(all(raw.count(x) == 1 for x in milestones) and
                list(map(raw.index, milestones)) == sorted(map(raw.index, milestones)), 'handoff order')
        require(STOP not in raw and b'[UEFI] ERROR' not in raw, 'accepted failure on handoff')
        for asset in (b'font', b'logo'):
            ok = raw.count(b'[UEFI] ' + asset.capitalize() + b' OK.')
            warn = raw.count(b'[UEFI] WARN: ' + asset + b' not found.')
            require(ok + warn == 1 and (role == 'after-load' or ok), 'unexpected asset state')
        return 'entry'

    require(not any(p in raw for p in (MAPPED, JUMP, b'[KERNEL]', b'[PHYSICAL][BOOT]')),
            'continued after refusal')
    match = re.search(rb'^\[UEFI\]\[STOP\] source=current phase=([a-z-]+) reason=([a-z-]+) '
                      rb'status=0x([0-9A-F]{16}) services=active watchdog=off action=halt rx=off\r\n\Z',
                      raw, re.M)
    require(raw.count(STOP) == 1 and match, 'incomplete or duplicate refusal')
    phase, reason, status = match.groups()
    code = int(status, 16) ^ (1 << 63)
    require(raw.count(OPEN) == int(phase == b'kernel-load'), 'opened kernel boundary')
    if role in NO_GOP:
        require((phase, reason, code) == (b'graphics', b'gop-absent', 14), 'expected EFI_NOT_FOUND')
        require(raw.count(b'[UEFI][GOP] ERROR: LocateProtocol(GOP) failed.') == 1 and
                b'[UEFI] GOP Mode Selected' not in raw and b'[UEFI] Starting Bootloader' not in raw,
                'graphics fallback')
        marker = b'GOP failed.'
    elif role == 'missing':
        require((phase, reason, code) == (b'kernel-open', b'file-not-found', 14), 'missing file')
        marker = b'kernel.elf not found.'
    elif role in ('bad-entry', 'short-header'):
        expected = b'invalid-layout' if role == 'bad-entry' else b'invalid-header'
        require((phase, reason, code) == (b'kernel-load', expected, 1), 'wrong ELF failure')
        marker = b'load_elf_kernel failed.'
    else:
        # FAT metadata and the ELF header may remain cached after device removal.
        # Require the first uncached operation to expose a real firmware error.
        require(role in ('lost-read', 'lost-volume'), 'unknown negative role')
        if phase == b'volume':
            require(role == 'lost-volume' and reason in (b'filesystem', b'open-volume') and
                    code in (2, 3, 7, 12, 13, 14, 18), 'volume status')
            marker = b'open_root_volume failed.'
        elif phase == b'kernel-open':
            require(role == 'lost-volume' and reason == b'file-open' and code in (2, 7, 12, 13, 18),
                    'file open status')
            marker = b'kernel.elf open failed.'
        else:
            require(phase == b'kernel-load' and reason in (b'storage-length', b'storage-read') and
                    code in (7, 12, 13, 18, 28, 31), 'storage failure confused with invalid ELF')
            marker = b'load_elf_kernel failed.'
    require(raw.count(b'[UEFI] ERROR: ') == 1 and raw.count(b'[UEFI] ERROR: ' + marker + b'\r\n') == 1,
            'legacy error marker')
    if role not in NO_GOP:
        require(raw.count(b'[UEFI] GOP Mode Selected:') == 1, 'no graphics before disk failure')
    states = evidence['halt']
    require(len(states) == 2 and states[0]['rip'] == states[1]['rip'] and
            all(s['hlt'] == 1 and not (s['flags'] & 0x200) and s['bytes'] == [0xfa, 0xf4]
                and s['running'] for s in states), 'CPU did not reach CLI HLT')
    return match[0].strip().decode('ascii')


def guest(args, role):
    folder = args.output/role
    folder.mkdir()
    inputs = prepare(folder, args.image, role)
    shutil.copyfile(args.firmware/'OVMF_VARS_4M.fd', folder/'vars.fd')
    storage = 'if=none,id=source,file=disk.img,format=raw,snapshot=on'
    if role in ('lost-read', 'after-load'):
        # Slow the medium to allow a host under load to observe the cut.
        storage += ',throttling.bps-read=524288'
    argv = ['qemu-system-x86_64', '-machine', 'q35,accel=tcg', '-cpu', 'max', '-m', '512M', '-smp', '1',
            '-display', 'none', '-vga', 'none' if role in NO_GOP else 'std', '-net', 'none',
            '-serial', 'file:serial.log', '-monitor', 'none', '-qmp', 'unix:qmp,server=on,wait=off',
            '-no-reboot', '-no-shutdown', '-boot', 'strict=on',
            '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={args.firmware}/OVMF_CODE_4M.fd',
            '-drive', 'if=pflash,format=raw,unit=1,file=vars.fd',
            '-device', 'qemu-xhci,id=usb', '-drive', storage, '-device',
            'usb-storage,bus=usb.0,drive=source,id=storage,removable=on,bootindex=1']
    record(folder/'inputs.json', dict(inputs=inputs, argv=argv))
    log = folder/'serial.log'
    evidence = {'halt': []}
    events = []
    with (folder/'qemu.log').open('wb') as out, (folder/'monitor.jsonl').open('w') as trace, \
            socket.socket(socket.AF_UNIX) as sock:
        start = time.monotonic()
        proc = subprocess.Popen(argv, cwd=folder, env=dict(os.environ, TMPDIR=str(folder), LC_ALL='C'),
                                stdin=subprocess.DEVNULL, stdout=out, stderr=out)

        def remaining():
            delay = start + args.timeout - time.monotonic()
            require(delay > 0 and proc.poll() is None, f'{role}: deadline or early QEMU exit')
            return delay

        def log_qmp(kind, row):
            trace.write(json.dumps(dict(seconds=time.monotonic()-start, kind=kind, data=row))+'\n')
            trace.flush()

        def read_qmp():
            sock.settimeout(min(5, remaining()))
            value = json.loads(stream.readline())
            log_qmp('reply', value)
            return value

        def call(command, **arguments):
            row = {'execute': command, 'arguments': arguments}
            log_qmp('command', row)
            sock.sendall((json.dumps(row)+'\n').encode())
            while True:
                reply = read_qmp()
                if 'event' in reply:
                    events.append(reply)
                    continue
                require('return' in reply, f'QMP refused {command} {reply}')
                return reply['return']

        def hmp(command):
            return call('human-monitor-command', **{'command-line': command})

        def halted():
            registers = hmp('info registers')
            match = re.search(r'RIP=([\da-f]+) RFL=([\da-f]+).*?HLT=(\d)', registers, re.I)
            require(match, 'missing CPU state')
            rip, flags, hlt = (int(v, 16) for v in match.groups())
            insn = hmp(f'x /2xb {rip - 2:#x}')
            require(re.fullmatch(r'[0-9a-f]+: 0x[\da-f]{2} 0x[\da-f]{2}', insn.strip()) and
                    int(insn.split(':')[0], 16) == rip-2, 'missing halt instructions')
            return dict(rip=rip, flags=flags, hlt=hlt, bytes=[int(x, 16) for x in insn.split()[1:]],
                        running=call('query-status')['running'])

        def present():
            return any(device['name'] == 'storage' and device['type'] == 'child<usb-storage>'
                       for device in call('qom-list', path='/machine/peripheral'))

        def wait(marker, interval=.025):
            while remaining():
                raw = log.read_bytes() if log.exists() else b''
                if marker in raw:
                    return
                require(not any(bad in raw for bad in (b'Shell>', b'UEFI Interactive Shell', b'PANIC',
                                                       b'[EXCEPTION]', b'action=halt rx=off\r\n', ENTRY)),
                        f'{role}: unexpected terminal path, see {log}')
                time.sleep(interval)

        try:
            while not (folder/'qmp').exists():
                remaining()
                time.sleep(.01)
            sock.connect(f'/proc/{proc.pid}/cwd/qmp')
            stream = sock.makefile('rb')
            require('QMP' in read_qmp(), 'missing QMP greeting')
            call('qmp_capabilities')
            require(present(), 'missing initial disk')
            evidence['display'] = [d['class_info'] for bus in call('query-pci') for d in bus['devices']
                                   if d['class_info']['class'] >> 8 == 3]
            if role in REMOVE:
                trigger, limit = REMOVE[role]
                wait(trigger, .0005)
                call('stop')
                require(call('query-status')['status'] == 'paused', 'failed to pause for unplug')
                prefix = log.read_bytes()
                require(trigger in prefix and limit not in prefix, f'{role}: missed removal boundary')
                call('device_del', id='storage')
                require(not present(), 'disk still attached while stopped')
                evidence.update(cut=len(prefix), prefix=hashlib.sha256(prefix).hexdigest())
                call('cont')
            if role in ('normal', 'after-load'):
                wait(ENTRY)
            else:
                wait(b'action=halt rx=off\r\n')
                for _ in range(2):
                    time.sleep(.12)
                    evidence['halt'].append(halted())
            require(call('query-status')['running'], 'firmware shutdown or reset')
            if role in REMOVE:
                evidence['deleted'] = not present() and sum(
                    x['event'] == 'DEVICE_DELETED' and x['data'].get('device') == 'storage'
                    for x in events) == 1
            require(not any(e['event'] in ('SHUTDOWN', 'GUEST_PANICKED') for e in events), 'guest shutdown')
            evidence['elapsed'] = time.monotonic()-start
            record(folder/'observation.json', evidence)
            call('quit')
            require(proc.wait(timeout=5) == 0, 'QEMU quit')
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
    raw = log.read_bytes()
    outcome = verify(role, raw, evidence)
    require(sha(folder/'disk.img') == inputs['disk'], 'disk modified by guest')
    result = dict(observed=outcome, serial_sha256=sha(log), evidence=evidence, **inputs)
    record(folder/'result.json', result)
    print(f'{role} {outcome}', flush=True)
    return result


def controls(output, results):
    rejected = []

    def reject(name, role, old=None, new=None, modify=None):
        raw = (output/role/'serial.log').read_bytes()
        evidence = json.loads(json.dumps(results[role]['evidence']))
        if old is not None:
            require(raw.count(old) == 1, name)
            raw = raw.replace(old, new)
        else:
            modify(evidence)
        try:
            verify(role, raw, evidence)
        except ValueError as err:
            rejected.append(dict(name=name, reason=str(err)))
            return
        raise ValueError('accepted negative control ' + name)

    reject('missing-stop', 'no-gop', STOP, b'')
    reject('duplicate-stop', 'short-header', STOP, STOP + STOP)
    reject('old-source', 'missing', b'source=current', b'source=previous')
    reject('wrong-phase', 'bad-entry', b'phase=kernel-load', b'phase=graphics')
    reject('rx-open', 'no-gop', b'rx=off', b'rx=on')
    reject('truncated', 'no-gop', b'rx=off\r\n', b'rx=off')
    reject('late-jump', 'missing', STOP, JUMP + STOP)
    reject('storage-as-elf', 'lost-read', b'reason=storage-', b'reason=invalid-')
    reject('firmware-fallback', 'normal', ENTRY, b'Shell>\r\n' + ENTRY)
    reject('no-entry', 'after-load', ENTRY, b'')
    reject('vga', 'no-gop', modify=lambda e: e.update(display=[{'class': 768}]))
    reject('not-removed', 'lost-volume', modify=lambda e: e.update(deleted=False))
    reject('early-removal', 'lost-read', modify=lambda e: e.update(cut=1))
    reject('busy-loop', 'no-gop', modify=lambda e: e['halt'][1].update(hlt=0))
    reject('interrupts-on', 'bad-entry', modify=lambda e: e['halt'][0].update(flags=512))
    reject('wrong-opcode', 'short-header', modify=lambda e: e['halt'][0].update(bytes=[0x90, 0xf4]))
    reject('monitor-pause', 'no-gop', modify=lambda e: e['halt'][0].update(running=False))
    return rejected


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--image', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    p.add_argument('--timeout', type=int, default=90, help='per-guest deadline in seconds')
    args = p.parse_args()
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    args.output = args.output.resolve()
    args.firmware = args.firmware.resolve()
    args.image = args.image.resolve()
    require(args.image.is_file() and 0 < args.timeout <= 180, 'regular image and finite deadline required')
    args.output.mkdir(parents=True)
    sources = [args.image, args.firmware/'OVMF_CODE_4M.fd', args.firmware/'OVMF_VARS_4M.fd',
               Path(__file__).resolve(), HOST]
    initial = {str(path): sha(path) for path in sources}
    record(args.output/'sources.json', initial)
    run_host(args.output/'host')
    results = {role: guest(args, role) for role in ROLES}
    require(len({r['loader'] for r in results.values()}) == 1, 'different EFI loaders')
    for role in (*REMOVE, 'normal', 'no-gop'):
        require(results[role]['disk'] == initial[str(args.image)], 'unexpected image derivative')
    negative = controls(args.output, results)
    require(all(sha(path) == initial[str(path)] for path in sources), 'inputs changed')
    record(args.output/'results.json', dict(status='PASS', roles=results, negative=negative,
           deadline_s=args.timeout, host_executions=14*len(MODES),
           authority='Hosted firmware seams and OVMF q35 TCG guests up to the first kernel entry marker.'))
    print(f'EFI diagnostic PASS {len(ROLES)} guests, {len(negative)} refusals, 14 x {len(MODES)} hosted cases')


if __name__ == '__main__':
    main()
