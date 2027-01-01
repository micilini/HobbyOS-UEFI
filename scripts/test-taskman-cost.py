#!/usr/bin/env python3
"""Pair real shell and TASKMAN keyboard work under the same allocator load."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess
import time

HERE = Path(__file__).resolve().parent
INPUT = runpy.run_path(str(HERE / 'test-input-commands.py'))
BOOT, HOST, sha, require = [INPUT[k] for k in ('BOOT', 'HOST', 'sha', 'require')]
checked = runpy.run_path(str(HERE / 'test-task-monitor.py'))['checked']
ROLES = ('closed', 'open')
MAX_FRAMES, MAX_JOBS, KEYS = 512, 32768, 100
FRAME_WORDS, REFRESH_MS = 14, 50
SIZE = (16 + KEYS * 2 + MAX_FRAMES * FRAME_WORDS + MAX_JOBS) * 8
TAG = '[TASKMANTEST][COST'
END = TAG + '] PASS'
SOURCES = (Path(__file__).name, 'foundation-qemu.py', 'test-task-monitor.py',
           'test-input-commands.py', 'test-platform-boot.py', 'boot_protocol.py')


def sequence(role):
    yield 'start', [*('taskmantest cost ' + role), 'ret']
    arrows = ['down', 'up'] if role == 'open' else ['up', 'down']
    yield 'input', arrows * (KEYS // 2)
    if role == 'open':
        yield 'exit', ['esc']
    yield 'report', [*'taskmantest cost report', 'ret']


def event(key, down):
    if key in ('up', 'down', 'esc'):
        return [{'type': 'key', 'data': {'down': down, 'key': {'type': 'qcode', 'data': key}}}]
    return HOST['qmp_key_events'](key, down)


def symbol(folder):
    symbols = subprocess.check_output(['nm', '-S', '--defined-only', folder/'kernel.elf'], text=True)
    entry = [line.split() for line in symbols.splitlines() if line.endswith(' g_taskman_cost')]
    require(len(entry) == 1 and int(entry[0][1], 16) == SIZE, 'cost ABI')
    return int(entry[0][0], 16)


def exercise(folder, monitor, command, wait, text):
    role = folder.name
    INPUT['wait_for_retirement'](text, 0, ['usb-activation'])
    origin = len(text())
    address = symbol(folder)
    fd = os.open(folder, os.O_DIRECTORY | os.O_RDONLY)
    try:
        client = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for action, keys in sequence(role):
            for key in keys:
                for down in (True, False):
                    client.input(event(key, down), time.monotonic()+4)
                    time.sleep(.022 if down or action != 'input' else .103)
            if action == 'start':
                wait(re.escape(TAG + '_READY] ' + role))
                time.sleep(.25)
            elif action == 'exit':
                wait(r'\[MODAL\] session_end OK')
                time.sleep(.25)
            elif action == 'input':
                time.sleep(.25)
        wait(re.escape(END))
        names = ['cost-load'] + (['taskman-ui'] if role == 'open' else [])
        INPUT['wait_for_retirement'](text, origin, names)
    finally:
        client.close()
    monitor.sendall(f'memsave {address:#x} {SIZE} cost.raw\n'.encode())
    deadline = time.monotonic() + 5
    while not (folder/'cost.raw').exists() or (folder/'cost.raw').stat().st_size != SIZE:
        require(time.monotonic() < deadline, 'guest cost readback')
        time.sleep(.025)


def capture(args):
    args.accel, args.legacy_loader = 'kvm', None
    args.output.mkdir(parents=True, exist_ok=False)
    original = sha(args.image)
    for role in ROLES:
        def channels(folder, inputs):
            return ['-serial', 'file:console.log', '-qmp', 'unix:qmp,server=on,wait=off']
        row = BOOT['run'](args, role, uart=channels, exercise=exercise, usb_only=True)
        require(original == row['inputs']['disk.img'] == sha(args.image), 'image changed')
        (args.output/role/'guest.json').write_text(json.dumps(row, indent=2)+'\n')
        print('Collected', role, flush=True)


def describe(values):
    ordered = sorted(values)
    require(ordered and ordered[0] >= 0, 'invalid timing distribution')
    return dict(n=len(ordered), median=(ordered[(len(ordered)-1)//2]+ordered[len(ordered)//2])/2,
                p99=ordered[(len(ordered)*99-1)//100], maximum=ordered[-1],
                total=sum(ordered))


def analyze(raw, role):
    require(len(raw) == SIZE, 'unexpected cost size')
    modal, start, end, cpu0, cpu1, frames, jobs, work, received, completed, errors, worker, ui, shell, missed, done = (
        struct.unpack_from('<16Q', raw))
    require((modal, received, completed, errors, done) == (int(role == 'open'), KEYS, KEYS, 0, 1),
            'incomplete measurement')
    require(worker and shell and worker != shell and (ui not in (worker, shell)) and
            bool(ui) == bool(modal) and 0 < start < end and 0 < cpu1-cpu0 <= end-start and
            0 < work <= end-start and KEYS <= jobs <= MAX_JOBS, 'interval or worker')
    keys = list(struct.iter_unpack('<QQ', raw[128:128+KEYS*16]))
    last = start
    for a, b in keys:
        require(last < a < b < end, 'key bounds')
        last = b
    offset = 128 + KEYS*16
    stride = FRAME_WORDS * 8
    require((KEYS <= frames <= MAX_FRAMES if modal else frames == 0) and
            not any(raw[offset+frames*stride:offset+MAX_FRAMES*stride]), 'frame count')
    rows = list(struct.iter_unpack(f'<{FRAME_WORDS}Q', raw[offset:offset+frames*stride]))
    samples = [row for row in rows if row[1]]
    redraws = [row for row in rows if not row[1]]
    require(not modal or (len(samples) >= KEYS and rows[0][1] and redraws), 'sampling or navigation missing')
    offset += MAX_FRAMES*stride
    beats = struct.unpack_from(f'<{jobs}Q', raw, offset)
    require(not any(raw[offset+jobs*8:]) and start < beats[0] < keys[0][0] and
            keys[-1][1] < beats[-1] <= end + 1000000000 and
            all(a < b for a, b in zip(beats, beats[1:])), 'background progress')
    report = dict(keys_ns=describe([b-a for a, b in keys]), interval_ns=end-start,
                  heartbeat_gap_ns=describe([b-a for a, b in zip(beats, beats[1:])]),
                  jobs=jobs, work_cpu_ns=work, shell_cpu_ns=cpu1-cpu0,
                  frames=len(samples), presentations=frames, redraws=len(redraws),
                  missed=missed, work_per_s=round(jobs*10**9/(end-start), 2),
                  ui_cpu_ns=0, heap_bytes=0,
                  monitor_allocations_after_warmup=(rows[-1][8]-rows[0][8])//2 if rows else 0)
    require(missed == sum(max(0, (b[3]-a[3])//50000000-1) for a, b in zip(samples, samples[1:])),
            'missing updates')
    if samples:
        prior, last_cpu, prior_jobs, sample_ns, next_ms = start, 0, 0, 0, 0
        skipped = 0
        for a, b, c, d, t, u, live, peak, seq, growth, n, stale, observed, deadline in rows:
            require(prior < a <= c < d < end and last_cpu <= t < u and u-t <= d-a and
                    0 < live <= peak and not stale and seq > 0 and not seq % 2 and growth and
                    samples[0][6:10] == (live, peak, seq, growth) and prior_jobs <= n <= jobs,
                    'stale or invalid frame, allocation or growth')
            if b:
                # The decision is between start and collection. A late wake
                # stays on the absolute grid even after crossing a tick.
                require(a <= b < c and b <= observed <= c and observed > sample_ns and
                        a//10**6 < deadline and deadline-REFRESH_MS <= b//10**6 and
                        (next_ms or a//10**6 <= deadline-REFRESH_MS), 'sample interval')
                if next_ms:
                    require(deadline > next_ms and (deadline-next_ms) % REFRESH_MS == 0,
                            'sampling grid shifted')
                    skipped += (deadline-next_ms)//REFRESH_MS - 1
                sample_ns, next_ms = observed, deadline
            else:
                require(observed == sample_ns and deadline == next_ms and a//10**6 < next_ms and
                        sum(a <= ack <= d for _, ack in keys) == 1, 'unpaired or resampled redraw')
            require((not n or beats[n-1] <= d+1000000000) and
                    (n == jobs or beats[n] >= a), 'load correlation')
            prior, last_cpu, prior_jobs = d, u, n
        require(all(sum(row[0] <= b <= row[3] for row in rows) == 1 for _, b in keys) and
                all(sum(row[0] <= b <= row[3] for _, b in keys) <= 1 for row in rows),
                'acknowledgement outside presentation')
        report.update(collect_ns=describe([s[2]-s[1] for s in samples]),
                      draw_ns=describe([s[3]-s[2] for s in samples]),
                      frame_cpu_ns=describe([s[5]-s[4] for s in samples]),
                      frame_wall_ns=describe([s[3]-s[0] for s in samples]),
                      frame_gap_ns=describe([b[3]-a[3] for a, b in zip(samples, samples[1:])]),
                      redraw_cpu_ns=describe([s[5]-s[4] for s in redraws]),
                      redraw_wall_ns=describe([s[3]-s[0] for s in redraws]),
                      sample_interval_ns=describe([b[12]-a[12] for a,b in zip(samples,samples[1:])]),
                      skipped_periods=skipped, ui_cpu_ns=rows[-1][5]-rows[0][4],
                      heap_bytes=samples[0][6], peak_bytes=samples[0][7])
    return report, worker, ui, shell


def verify_events(records, role):
    expected = [{'execute': 'qmp_capabilities'}]
    for action, keys in sequence(role):
        expected.extend(dict(execute='input-send-event', arguments=dict(events=event(key, down)))
                        for key in keys for down in (True, False))
    require(len(records) == 1+2*len(expected) and 'QMP' in records[0]['message'], 'USB trace')
    previous = records[0]['host_monotonic']
    for i, request in enumerate(expected, 1):
        sent, reply = records[2*i-1:2*i+1]
        tag = f'input-{i}'
        require(previous <= sent['host_monotonic'] <= reply['host_monotonic'] and
                sent['direction'] == 'send' and sent['message'] == dict(request, id=tag) and
                reply['direction'] == 'receive' and reply['message'] == {'id': tag, 'return': {}},
                'unexpected USB event')
        previous = reply['host_monotonic']


def replay(folder, role):
    root = folder/role
    guest = json.loads((root/'guest.json').read_text())
    launch = json.loads((root/'launch.json').read_text())
    argv = launch['command']
    require(guest['role'] == role and guest['qemu_exit'] == 0 and guest['elapsed_seconds'] <= 90 and
            guest['serial_sha256'] == sha(root/'console.log') and
            guest['launch_sha256'] == sha(root/'launch.json') and launch['inputs'] == guest['inputs'] and
            argv[argv.index('-machine')+1] == 'q35,accel=kvm,i8042=off' and
            argv[argv.index('-smp')+1] == '4' and argv[argv.index('-m')+1] == '1024M' and
            'usb-kbd,bus=xhci.0' in argv and argv[argv.index('-serial')+1] == 'file:console.log',
            'unexpected guest or launch')
    for name in ('disk.img', 'kernel.elf', 'BOOTX64.EFI'):
        require(sha(root/name) == guest['inputs'][name], 'changed '+name)
    require({f.name:sha(f) for f in root.glob('*.bin')} == guest['captures'], 'boot readback')
    symbol(root)
    verify_events([json.loads(x) for x in (root/'events.jsonl').read_text().splitlines()], role)
    log = (root/'console.log').read_text(encoding='ascii', errors='replace')
    BOOT['verify_log'](role, log)
    require(not INPUT['FATAL'].search(log) and
            [x for x in log.splitlines() if TAG in x] == [TAG + '_READY] ' + role, END],
            'unexpected serial status')
    raw = (root/'cost.raw').read_bytes()
    report, worker, ui, shell = analyze(raw, role)
    roles = [(worker, 'cost-load')]
    if ui:
        roles.append((ui, 'taskman-ui'))
        require(log.count(f'[TASKMAN][OWNER] shell_id={shell} ui_id={ui} distinct=1') == 1 and
                log.count('[MODAL] session_end OK') == 1, 'modal identity')
    else:
        require('name=taskman-ui ' not in log and '[MODAL]' not in log, 'unexpected monitor')
    for pid, name in roles:
        born, freed = f'[TASK][CREATE] id={pid} name={name} ', f'[REAPER] FREE id={pid} '
        lines = [s for s in log.splitlines() if '[STACK_GUARD][RETIRE]' in s and f' task={pid} ' in s]
        require(log.count(born) == log.count(freed) == len(lines) == 1 and
                ' requested=f acknowledged=f status=COMPLETE' in checked(lines[0]) and
                log.index(born) < log.index(freed) < log.index(lines[0]) < log.index(END),
                'worker retirement')
    data = 16+KEYS*2
    mutations = [(8, 0), (9, 0), (10, 1), (14, 17), (15, 0), (17, 0),
                 (data+MAX_FRAMES*FRAME_WORDS+4, 0)]
    if ui:
        sample = data+FRAME_WORDS
        redraw = next(data+i*FRAME_WORDS for i in range(report['presentations'])
                      if not struct.unpack_from('<Q',raw,8*(data+i*FRAME_WORDS+1))[0])
        mutations += [(sample+i, 0) for i in (0, 1, 2, 3, 5, 6, 7, 8, 9, 12, 13)]
        mutations += [(redraw+1, 1), (redraw+12, 0), (redraw+13, 0), (redraw+11, 1)]
    for index, value in mutations:
        changed = bytearray(raw)
        struct.pack_into('<Q', changed, index*8, value)
        try:
            analyze(changed, role)
        except RuntimeError:
            continue
        raise RuntimeError(f'accepted mutation {index}')
    return dict(metrics=report, refused=len(mutations), inputs=guest['inputs'],
                hashes={f.name:sha(f) for f in sorted(root.iterdir()) if f.is_file()})


def main():
    p = argparse.ArgumentParser(allow_abbrev=False)
    p.add_argument('--output', type=Path)
    p.add_argument('--image', type=Path)
    p.add_argument('--replay', type=Path)
    p.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    args = p.parse_args()
    os.umask(0o077)
    folder = args.replay or args.output
    if not folder or (args.replay and (args.output or args.image)) or (not args.replay and not args.image):
        p.error('supply --image and --output, or --replay')
    args.timeout = 90
    sources = {s:sha(HERE/s) for s in SOURCES}
    if not args.replay:
        capture(args)
    rows = {r:replay(folder, r) for r in ROLES}
    require(rows['open']['inputs'] == rows['closed']['inputs'], 'different candidates')
    require(sources == {s:sha(HERE/s) for s in SOURCES}, 'changed reader')
    report = dict(sources=sources, status='PASS_TASKMAN_COST', trials=rows)
    if not args.replay:
        (folder/'receipt.json').write_text(json.dumps(report, indent=2)+'\n')
    require(report == json.loads((folder/'receipt.json').read_text()), 'replay mismatch')
    print(report['status'], sha(folder/'receipt.json'))


if __name__ == '__main__':
    main()
