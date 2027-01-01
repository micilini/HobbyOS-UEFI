#!/usr/bin/env python3
"""Prove acpi power is read-only in two production q35/KVM guests."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import socket
import subprocess
import sys
import time
import uuid

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
UEFI = runpy.run_path(str(HERE / 'test-uefi-power.py'))
P, BOARD = UEFI['POWER'], UEFI['BOARD']
check, sha, save, decode = (P[k] for k in ('check', 'sha', 'save', 'decode'))
STATUS = 'acpi power'
WORDS = ('mem', 'cpu', STATUS, 'mem', STATUS, 'mem')
ROLES = ('acpi', 'incomplete-s5')


def memory_returned(text, smp):
    """cmd_mem finishes with the topology row, after the allocator row."""
    trailer = (r'^\[NUMA_ALLOC\]\[SUMMARY\] schema=1 active=[01] reason=\d+ nodes=\d+ '
               rf'cpus={smp} metadata_bytes=\d+\n\n'
               r'\[NUMA\]\[SUMMARY\] schema=1 generation=1 source=\d+ reason=\d+ '
               rf'cpus={smp} nodes=\d+ ranges=\d+ managed_bytes=\d+ '
               r'distance_source=\d+ distance_reason=\d+ metadata_bytes=\d+ peak_bytes=\d+\n')
    return re.search(P['MEM'], text, re.M) and re.search(trailer, text, re.M)


class Fixture(UEFI['Fixture']):
    """Reuse the production SSDT, EFI runtime checks and guest ACPI readback."""
    def __init__(self, role, build):
        super().__init__('shutdown' if role == 'incomplete-s5' else 'restart', build)

    def inspect(self, folder, data, capture, root, regions):
        super().inspect(folder, data, capture, root, regions)
        fadt, = [raw for file in folder.glob('sdt-*.bin') if 'header' not in file.name
                 and (raw := file.read_bytes())[:4] == b'FACP']
        check(len(fadt) >= 148 and fadt[8] >= 3 and int.from_bytes(fadt[112:116], 'little') & 1024 and
              int.from_bytes(fadt[120:128], 'little') == 0xcf9 and fadt[128] == 15 and
              int.from_bytes(fadt[64:68], 'little') == 0x604 and not any(fadt[68:72]) and
              int.from_bytes(fadt[48:52], 'little') == 0xb2 and fadt[52], 'unexpected q35 FADT')
        keyboard = 'ok' if fadt[109] & 2 else 'not_advertised'
        sleep = 'incomplete' if self.shutdown else 'ok'
        self.report = (
            'Power capabilities at boot\n'
            'UEFI ResetSystem  ready   Restart policy  default\n'
            f'Shutdown  ACPI PM1  control=ok  S5={sleep}\n'
            '          PM1a=0x604  PM1b=0x0  ACPI enable=ok\n'
            f'Restart   ACPI reset=ok  port=0xcf9  8042={keyboard}\n'
            'Live checks run only when you request shutdown or restart.\n')

        # The QMP reader permits only alphanumeric, hyphenated basenames.
        def read(label, address, size):
            return capture(label.replace('_', '-'), address, size)
        tables = BOARD['acpi']['snapshot_reader'](folder, read)
        devices = BOARD['registry_reader'](folder, read)
        self.snapshot = lambda label: tables(label) | devices(label)
        self.before = self.snapshot('before')


def verify_serial(raw, cuts, role, smp, fixture):
    check(raw.endswith(b'\r\n') and len(cuts) == len(WORDS), 'truncated serial capture')
    text = decode(raw)
    check(not re.search(P['FATAL'], text) and '[POWER]' not in text and
          text.count('[USB_DRIVER') == text.count('[BOOT][IMAGE]') == 1,
          'fatal output, power transition or device restart')
    check(text.count('Power capabilities at boot') == text.count(fixture.report) == 2 and
          text.count('[MEM][SUMMARY]') == text.count('[NUMA_ALLOC][SUMMARY]') == 3 and
          text.count('[CPU][SUMMARY]') == 1 and text.count('[POWER_PLAN]') == 1,
          'missing or extra status, memory or CPU report')
    before = decode(raw[:cuts[2]])
    P['verify_boot'](before, smp, fixture.build['source'], False, fixture)
    check(re.search(r'^\[USB_DRIVER\] .* state=ready failure=none .* quarantined=0 dma_known=1 ',
                    before, re.M), 'USB controller not ready')
    for i, word in enumerate(WORDS):
        section = decode(raw[cuts[i]:cuts[i+1] if i+1 < len(cuts) else None])
        if word == STATUS:
            check(section.count(fixture.report) == 1, role+' status not tied to Enter')
        elif word == 'mem':
            check(len(re.findall(P['MEM'], section, re.M)) == 1 and
                  section.count('[NUMA_ALLOC][SUMMARY]') == 1 and
                  memory_returned(section, smp), 'no complete mem return')
        else:
            check(section.count('[CPU][SUMMARY] PASS') == 1, 'no cpu return')


def replay(folder, ident, closed, captures):
    """Require a complete, ordered QMP transcript and the sole host quit."""
    raw = (folder / 'console.log').read_bytes()
    lines = (folder / 'qmp.jsonl').read_text().splitlines()
    pending = None
    seq = last = offset = 0
    keys, cuts, actions, shutdown = [], [], [], []
    reads = set()
    for index, line in enumerate(lines):
        row = json.loads(line)
        check(last <= row['ns'] <= closed and offset <= row['serial'] <= len(raw),
              'nonmonotone QMP time or serial cursor')
        last, offset = row['ns'], row['serial']
        msg = json.loads(row['wire'])
        if row['direction'] == 'tx':
            seq += 1
            check(not pending and msg['id'] == seq, 'QMP request ordering')
            pending = msg['execute']
            actions.append(pending)
            args = msg.get('arguments')
            if pending == 'send-key':
                key = args['keys'][0]['data']
                check(args == {'keys': [{'type': 'qcode', 'data': key}], 'hold-time': 50},
                      'unexpected keyboard injection')
                keys.append(key)
                if key == 'ret':
                    cuts.append(offset)
            elif pending == 'human-monitor-command':
                match = re.fullmatch(r'p?memsave 0x[0-9a-f]+ ([0-9]+) boot1/([a-z0-9-]+\.bin)',
                                     args['command-line'])
                check(match and match[2] in captures and match[2] not in reads and
                      (folder / 'boot1' / match[2]).stat().st_size == int(match[1]),
                      'invalid QMP readback')
                reads.add(match[2])
            else:
                check(not args and pending in ('qmp_capabilities', 'query-uuid', 'query-status',
                                               'cont', 'quit'), 'unexpected QMP operation')
            if pending == 'quit':
                check(closed-last <= P['EXIT_NS'], 'late QEMU exit')
            continue
        check(row['direction'] == 'rx', 'wrong QMP direction')
        if not index:
            check('QMP' in msg, 'missing QMP greeting')
        elif 'event' in msg:
            check(msg['event'] in ('RESUME', 'RTC_CHANGE', 'SHUTDOWN'), 'unexpected event '+str(msg))
            if msg['event'] == 'SHUTDOWN':
                check(actions[-1] == 'quit' and msg['data']['guest'] is False and
                      msg['data']['reason'] == 'host-qmp-quit', 'unexpected guest shutdown')
                shutdown.append(msg)
        else:
            check(pending and msg.get('id') == seq and 'return' in msg, 'wrong QMP reply')
            result = msg['return']
            if pending == 'query-uuid':
                check(result['UUID'] == ident, 'wrong VM')
            elif pending == 'query-status':
                check(result['status'] == ('prelaunch' if seq == 3 else 'running') and
                      result['running'] == (seq != 3), 'guest not in expected state')
            pending = None
    check(not pending and len(shutdown) == 1 and offset == len(raw) and reads == set(captures),
          'incomplete QMP transcript')
    ctrl = [a for a in actions if a not in ('send-key', 'human-monitor-command')]
    check(ctrl == ['qmp_capabilities', 'query-uuid', 'query-status', 'cont'] +
          ['query-status'] * 5 + ['quit'] and actions[-1] == 'quit', 'wrong control sequence')
    expected = ['spc' if k == ' ' else k for word in WORDS for k in [*word, 'ret']]
    check(keys == expected, 'keyboard transcript')
    return cuts, shutdown[0]


def session(q, proc, role, smp, fixture, ident):
    greeting = q.receive(q.start + 10*P['NS'])
    check(greeting and 'QMP' in greeting, 'QMP greeting')
    q.call('qmp_capabilities')
    check(q.call('query-uuid')['UUID'] == ident, 'wrong VM')
    check(q.call('query-status')['status'] == 'prelaunch', 'expected paused guest')
    q.call('cont')
    boot = P['observe_boot'](q, proc, role, smp, fixture.build['source'], 1,
                             q.start, 0, False, fixture)
    q.boot_deadline = deadline = time.monotonic_ns() + P['ACTION_NS']
    for i, word in enumerate(WORDS[2:]):
        start = q.log.stat().st_size
        q.word(['spc' if k == ' ' else k for k in word], deadline)
        while True:
            P['remaining'](deadline)
            check(proc.poll() is None, 'guest quit during '+word)
            text = decode(q.log.read_bytes()[start:])
            check('[POWER]' not in text and not re.search(P['FATAL'], text), 'transition or failure')
            if word == STATUS and 'Live checks run only' in text and text.endswith('\n'):
                check(fixture.report in text, 'status differs from retained firmware')
                break
            if word == 'mem' and memory_returned(text, smp):
                break
            time.sleep(.05)
        if word == STATUS:
            check(fixture.snapshot('after-'+str(i//2+1)) == fixture.before, 'query mutated state')
        check(q.call('query-status', deadline=deadline)['running'] is True, 'guest stopped')
        check(not any(m['event'] in ('RESET', 'SHUTDOWN') for m, _ in q.events), 'guest power event')
    end = time.monotonic_ns() + P['EXIT_NS']
    q.call('quit', deadline=end)
    check(proc.wait(timeout=P['remaining'](end)) == 0, 'unclean QEMU exit')
    try:
        while q.receive(end) is not None:
            pass
    except ConnectionResetError:
        pass
    return boot, time.monotonic_ns()-q.start


def guest(args, role, build):
    folder = args.output / role
    folder.mkdir()
    inputs = build['hashes'].copy()
    fixture = Fixture(role, build)
    os.link(args.output/'kernel.elf', folder/'kernel.elf')
    code, variables = (args.firmware/name for name in ('OVMF_CODE_4M.fd', 'OVMF_VARS_4M.fd'))
    inputs.update({p.name: sha(p) for p in (code, variables)})
    shutil.copyfile(variables, folder/'vars.fd')
    ident = str(uuid.uuid4())
    argv = ['qemu-system-x86_64', '-machine', 'q35,accel=kvm,i8042=off', '-cpu', 'host',
            '-smp', str(args.smp), '-m', '1024M', '-S', '-uuid', ident,
            '-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={code}',
            '-drive', 'if=pflash,format=raw,unit=1,file=vars.fd',
            '-drive', 'format=raw,file=../disk.img,snapshot=on', '-display', 'none', '-net', 'none',
            '-monitor', 'none', '-qmp', 'unix:qmp,server=on,wait=off', '-serial', 'file:console.log',
            '-device', 'qemu-xhci,id=xhci', '-device', 'usb-kbd,bus=xhci.0']
    argv.extend(fixture.options(folder, inputs))
    save(folder/'launch.json', dict(command=argv, inputs=inputs))
    started = time.monotonic_ns()
    with (folder/'qemu.log').open('wb') as err, (folder/'qmp.jsonl').open('w') as trace, \
            socket.socket(socket.AF_UNIX) as sock:
        proc = subprocess.Popen(argv, cwd=folder, stdin=subprocess.DEVNULL, stdout=err, stderr=err,
                                env=dict(os.environ, TMPDIR=str(folder)))
        try:
            sock.settimeout(3)
            while not (folder/'qmp').exists():
                check(proc.poll() is None, 'QEMU launch failed')
                P['remaining'](started+10*P['NS'])
                time.sleep(.02)
            sock.connect(f'/proc/{proc.pid}/cwd/qmp')
            with sock.makefile('rb') as stream:
                q = P['Monitor'](sock, stream, trace, folder, started)
                boot, closed = session(q, proc, role, args.smp, fixture, ident)
        finally:
            forced = proc.poll() is None
            if forced:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            save(folder/'process.json', dict(pid=proc.pid, exit=proc.returncode, forced_cleanup=forced))
    check(not forced and (folder/'qemu.log').stat().st_size == 0, 'QEMU error or forced cleanup')
    check(all(inputs[p.name] == sha(p) for p in (code, variables)), 'firmware changed')
    captures = {p.name: sha(p) for p in (folder/'boot1').glob('*.bin')}
    check(boot['captures'].items() <= captures.items(), 'boot capture changed')
    cuts, event = replay(folder, ident, closed, captures)
    verify_serial((folder/'console.log').read_bytes(), cuts, role, args.smp, fixture)
    row = dict(role=role, uuid=ident, inputs=inputs, status=fixture.report.splitlines(),
               stable=fixture.before, captures=captures, exit=0, closed_ns=closed,
               command_offsets=cuts, event=event, attributes=fixture.attributes,
               hashes={p.name: sha(p) for p in folder.iterdir() if p.is_file()})
    save(folder/'receipt.json', row)
    print('PASS', role, 'queries=2 mem=3 guest_transitions=0 exit=0', flush=True)
    return row


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--smp', type=int, choices=(1, 4), default=4)
    args = parser.parse_args()
    args.image = args.image.resolve(strict=True)
    args.firmware = args.firmware.resolve(strict=True)
    args.output = args.output.resolve()
    os.umask(0o077)
    args.output.mkdir(parents=True)
    tools = [Path(__file__), *(HERE/name for name in ('test-uefi-power.py', 'test-power-refusal.py',
             'test-platform-power.py', 'test-platform-boot.py', 'test-platform-board.py',
             'test-platform-usb.py', 'test-platform-acpi.py', 'boot_protocol.py', 'memory_evidence.py')),
             *(Path(shutil.which(name)) for name in ('qemu-system-x86_64', 'mcopy', 'readelf', 'fallocate'))]
    result = dict(smp=args.smp, commands=WORDS, tools={p.name: sha(p) for p in tools}, rows=[])
    try:
        # An isolated build carries its own inputs beside the disk. Bind
        # those exact sources even if the development tree changes mid-run.
        tree = args.image.parent if (args.image.parent/'scripts/serial-build-id.py').is_file() else HERE.parent
        sources = UEFI['inventory'](tree)
        save(args.output/'sources.json', sources)
        source = UEFI['BUILD']['source_id'](sources)
        image_hash = sha(args.image)
        hashes = P['BOOT']['prepare'](args.output, args.image, 'production', None)
        check(hashes['disk.img'] == image_hash, 'disk copy changed')
        subprocess.run(['fallocate', '--dig-holes', args.output/'disk.img'], check=True, timeout=30)
        marker = re.findall(P['IMAGE'][1:-1], (args.output/'kernel.elf').read_bytes().decode('latin1'))
        check(marker == [source] and sha(args.output/'disk.img') == image_hash, 'wrong production image')
        build = dict(hashes=hashes, source=source)
        result.update(build=build, source_tree=str(tree), sources_sha256=sha(args.output/'sources.json'))
        peers = [tree/name for name in ('kernel.elf', 'BOOTX64.EFI') if (tree/name).is_file()]
        check(all(sha(p) == hashes[p.name] for p in peers), 'production files differ from disk')
        for role in ROLES:
            result['rows'].append(guest(args, role, build))
            check(sha(args.image) == image_hash and all(sha(args.output/p) == h for p,h in hashes.items()),
                  'image or production binaries changed')
        check(result['rows'][0]['uuid'] != result['rows'][1]['uuid'], 'VM identity reused')
        check(all(sha(p) == result['tools'][p.name] for p in tools) and
              all(sha(p) == hashes[p.name] for p in peers) and
              sources == UEFI['inventory'](tree), 'source or tools changed')
    except Exception as exc:
        result.update(status='REFUSED', error=str(exc))
        save(args.output/'refusal.json', result)
        raise
    result['status'] = 'PASS_POWER_STATUS'
    save(args.output/'result.json', result)
    print(result['status'], 'source='+source, flush=True)


if __name__ == '__main__':
    main()
