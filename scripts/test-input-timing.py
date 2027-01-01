#!/usr/bin/env python3
"""Reconcile keyboard events from QMP, interrupt or poll, queues, and video."""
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
INPUT = runpy.run_path(str(HERE/'test-input-commands.py'))
BOOT, HOST, sha, require = [INPUT[k] for k in ('BOOT', 'HOST', 'sha', 'require')]
TRIALS = ('usb-edges', 'usb-keys', 'usb-full', 'ps2-full', 'poll-full', 'maintenance-full',
          'repeat-full', 'ps2repeat-full', 'monitor-edges', 'monitor-full')
LEVELS = ('edges', 'keys', 'full')
KEYS = 48
CAPACITY = 160
SIZE = 8*(42+44*CAPACITY)


def sequence(role):
    kind, level = role.split('-')
    mode = kind if kind in ('monitor', 'poll', 'maintenance') else 'shell'
    yield 'start', [*f'taskmantest timing {mode} {level}', 'ret']
    keys = ['down', 'up'] if mode == 'monitor' else ['a', 'b']
    yield 'hold' if 'repeat' in kind else 'sample', (['x'] if 'repeat' in kind else keys*(KEYS//2))
    yield 'end', ['esc' if mode == 'monitor' else 'ret']


def event(key, down):
    if key in ('down', 'up', 'esc'):
        return [dict(type='key', data=dict(down=down, key=dict(type='qcode', data=key)))]
    return HOST['qmp_key_events'](key, down)


def symbols(folder):
    output = subprocess.check_output(['nm', '-S', '--defined-only', folder/'kernel.elf'], text=True)
    result = {}
    for name in ('g_input_timing', 'g_input_intervals', 'g_buffer', 'g_len', 'g_pos', 'g_shell_active'):
        lines = [line.split() for line in output.splitlines() if line.endswith(' '+name)]
        require(len(lines) == 1, 'ambiguous observer')
        result[name] = tuple(int(x, 16) for x in lines[0][:2])
    require(result['g_input_timing'][1] == SIZE and 0 < result['g_input_intervals'][1] <= 8*1024*1024,
            'unexpected timing layout')
    address = result['g_buffer'][0]
    require([result[k][0]-address for k in ('g_len', 'g_pos', 'g_shell_active')] == [256, 260, 264],
            'unexpected shell layout')
    return result


def read_bytes(monitor, address, size, path):
    monitor.sendall(f'memsave {address:#x} {size} {path.name}\n'.encode())
    end = time.monotonic()+10
    while not path.exists() or path.stat().st_size != size:
        require(time.monotonic() < end, 'guest capture deadline')
        time.sleep(.025)
    return path.read_bytes()


def verify_command(data, role):
    text = ''.join(next(sequence(role))[1][:-1]).encode('ascii')
    require(len(data) == 265 and data[:len(text)+1] == text+b'\x00' and
            struct.unpack_from('<IIB', data, 256) == (len(text), len(text), 1),
            'command not delivered exactly')


def exercise(folder, monitor, command, wait, text):
    role = folder.name
    # Refuse HPET before sending the timed command or any sample. The full
    # boot capture is retained. A started measurement is never retried here.
    if rejected_reference(text()):
        return
    verify_clock(text())
    if not role.startswith('ps2'):
        INPUT['wait_for_retirement'](text, 0, ['usb-activation'])
    layout = symbols(folder)
    fd = os.open(folder, os.O_DIRECTORY | os.O_RDONLY)
    try:
        client = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for action, keys in sequence(role):
            for key in keys:
                if action == 'start' and key == 'ret':
                    verify_command(read_bytes(monitor, layout['g_buffer'][0], 265, folder/'command.raw'), role)
                directions = ([True]*12+[False] if action == 'hold' and role.startswith('ps2')
                              else [True, False])
                for down in directions:
                    client.input(event(key, down), time.monotonic()+4)
                    time.sleep((.035 if role.startswith('ps2') else .85) if action == 'hold' and down else .022)
            if action == 'start':
                wait(r'^\[KEY_TIMING\] (READY|START_REFUSED cause=\S+)$')
                require('[KEY_TIMING] START_REFUSED' not in text(), 'observer did not start')
                if role.startswith('monitor'):
                    wait(r'^\[MODAL\] session_begin OK')
            time.sleep(.20)
        wait(r'^\[KEY_TIMING\] (COMPLETE|FAIL)$')
        if role.startswith('monitor'):
            wait(r'^\[MODAL\] session_end OK')
        if role.startswith('maintenance'):
            INPUT['wait_for_retirement'](text, 0, ['timing-maintain'])
    finally:
        client.close()
    for name in ('g_input_timing', 'g_input_intervals'):
        if name == 'g_input_intervals' and not role.endswith('full'):
            continue
        read_bytes(monitor, *layout[name], folder/(name+'.raw'))


def capture(args, role):
    args.accel, args.legacy_loader, args.timeout = 'kvm', None, 90
    before = sha(args.image)
    def channels(folder, inputs):
        return ['-serial', 'file:console.log', '-qmp', 'unix:qmp,server=on,wait=off']
    ps2 = role.startswith('ps2')
    r = BOOT['run'](args, role, uart=channels, exercise=exercise, usb_only=not ps2, ps2_only=ps2, usb_msi=not ps2)
    require(r['inputs']['disk.img'] == before == sha(args.image), 'changed image')
    (args.output/role/'guest.json').write_text(json.dumps(r, indent=2)+'\n')
    print('Collected', role, flush=True)


def events(records, role):
    expect = [{'execute':'qmp_capabilities'}]
    pauses = [0.0]
    for action, keys in sequence(role):
        for key in keys:
            directions = ([True]*12+[False] if action == 'hold' and role.startswith('ps2')
                          else [True, False])
            for down in directions:
                expect.append(dict(execute='input-send-event', arguments=dict(events=event(key, down))))
                pauses.append((.035 if role.startswith('ps2') else .85)
                              if action == 'hold' and down else .022)
    require(len(records) == 1+2*len(expect) and records[0]['direction'] == 'receive' and
            'QMP' in records[0]['message'], 'QMP handshake or count')
    previous = records[0]['host_monotonic']
    for i, request in enumerate(expect, 1):
        a, b = records[2*i-1:2*i+1]
        name = f'input-{i}'
        delay = pauses[i-2] if i > 1 else 0.0
        require(previous+delay <= a['host_monotonic'] <= b['host_monotonic'] and
                a['direction'] == 'send' and a['message'] == dict(request, id=name) and
                b['direction'] == 'receive' and b['message'] == {'id': name, 'return': {}},
                'input order or acknowledgement')
        previous = b['host_monotonic']


def describe(series):
    data = sorted(series)
    require(data and data[0] >= 0, 'negative or empty sample')
    n = len(data)
    return dict(n=n, median=data[(n-1)//2], p99=data[(99*n-1)//100], maximum=data[-1],
                above_50us=sum(x > 50000 for x in data),
                at_or_above_50us=sum(x >= 50000 for x in data))


def task_ids(log, modal):
    ids = []
    for name in ('input-thread', 'taskman-ui' if modal else 'shell-thread'):
        matches = re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name='+name+r' ', log, re.M)
        require(len(matches) == 1, 'consumer identity')
        ids.append(int(matches[0]))
    require(ids[0] != ids[1], 'same consumer')
    return ids


def rejected_reference(log):
    if '[CLOCKSOURCE] version=3 source=1 epoch=1 cpus=4 ' not in log:
        return {}
    require(log.count('[CLOCKSOURCE] version=') == 1, 'conflicting clock selections')
    bad = re.findall(r'^\[CLOCKSOURCE_CPU\] version=3 cpu=(\d+) status=4 reason=6 ', log, re.M)
    bounds = {}
    for cpu in bad:
        pairs = re.findall(r'^\[CLOCKSOURCE_POINT\] version=3 cpu='+cpu+
                           r' index=\d+ .*? ns0=(\d+) .*? ns1=(\d+) .* valid=1$', log, re.M)
        if not pairs:
            return {}
        first, last = map(int, pairs[-1])
        if not first or last-first <= 100000:
            return {}
        bounds[cpu] = last-first
    return bounds


def verify_clock(log):
    require(len(re.findall(r'^\[CLOCKSOURCE\] version=3 source=2 epoch=2 cpus=4 ', log, re.M)) == 1,
            'KVM clock selection')
    require(sorted(re.findall(r'^\[CLOCKSOURCE_CPU\] version=3 cpu=(\d+) status=3 reason=0 ', log, re.M))
            == list('0123'), 'clock admission')
    points = re.findall(r'^\[CLOCKSOURCE_POINT\] version=3 cpu=(\d+) index=(\d+) .* valid=1$', log, re.M)
    require(sorted(points) == [(str(i), str(j)) for i in range(4) for j in range(4)],
            'missing CPU clock points')
    brackets = re.findall(r'^\[CLOCKSOURCE_POINT\] .*? ns0=(\d+) .*? ns1=(\d+) ', log, re.M)
    require(len(brackets) == 16 and all(0 <= int(b)-int(a) <= 100000 for a,b in brackets),
            'wide boot reference')


def decode(raw, role, ids):
    require(len(raw) == SIZE, 'raw length')
    kind, level_name = role.split('-')
    ps2 = kind.startswith('ps2')
    repeat = 'repeat' in kind
    index = LEVELS.index(level_name)
    version, level, modal, poll, clock, epoch, begin, end, seen, displayed, errors, posted, merged, closed = (
        struct.unpack_from('<14Q', raw))
    require((version, level, modal, poll, clock, epoch, errors, closed) ==
            (1, index, int(kind == 'monitor'), int(kind == 'poll'), 2, 2, 0, 1),
            'bad acquisition profile or recording error')
    require(0 < begin < end and end-begin < 10000000000 and seen == displayed and
            0 < seen <= CAPACITY and (seen == 12 if kind == 'ps2repeat' else
            seen >= 2 if repeat else seen == KEYS), 'incomplete keyboard window')
    require(0 <= merged <= posted <= 768 and bool(posted) != ps2, 'USB activity')
    maintenance, worker = struct.unpack_from('<QQ', raw, 14*8)
    require((maintenance > 0 and worker > 0) if kind == 'maintenance' else
            (maintenance == worker == 0), 'unexpected maintenance work')
    stats = struct.unpack_from('<26Q', raw, 16*8)
    delta = [b-a for a, b in zip(stats[:13], stats[13:])]
    require(min(delta) >= 0 and all(delta[i] == 0 for i in (0, 1, 3, 4, 7, 9, 12)), 'source loss')
    # The closing Return or Esc is intentionally outside the timed population.
    count = seen+1
    repeats = seen-1 if repeat else 0
    require(delta[5:7] == ([0, 0] if ps2 else [count, repeats]) and
            delta[10:12] == ([count, repeats] if ps2 else [0, 0]), 'driver count mismatch')
    # The interval includes the opening Return release and closing press.
    # Set 1 typematic sends twelve makes, one break. USB repeats locally.
    # This QEMU USB keyboard produces four reports per extended arrow
    # press/release pair in the monitor, two per letter in the shell.
    # Both produce one logical press. Check the exact populations separately.
    reports = (seen+3 if ps2 else 4) if repeat else (4 if modal else 2)*seen+2
    require((delta[2],delta[8]) == ((0,reports) if ps2 else (reports,0)),
            'unexpected transport or number of reports')
    rows = list(struct.iter_unpack('<44Q', raw[336:]))
    require(not any(any(row) for row in rows[seen:]), 'uncommitted tail')
    windows, paths, records = [], {}, []
    last_seq, last_end, source_id, last_service = [0, 0], begin, None, 0
    for i, row in enumerate(rows[:seen]):
        token, source, hc, slot, generation, typ, value, usage, repeated, cause, service, glyphs = row[:12]
        expected = ((244, 81) if i%2 == 0 else (243, 82)) if modal else (
            (120, 27) if repeat else (97+i%2, 4+i%2))
        require(token == i+1 and (typ, value, usage) == (modal, *expected) and
                repeated == int(repeat and i > 0), 'event identity or order')
        require((source, hc, slot, generation) == (1, 0, 0, 1) if ps2 else
                source == 2 and hc == 0 and 0 < slot < 64 and generation, 'bad device')
        if i == 0:
            source_id = row[1:5]
        require(row[1:5] == source_id, 'replaced device')
        work = not ps2 and not repeated
        require((cause == 1 if ps2 else cause == 4 if repeated else
                 cause == 3 if poll else cause in (2, 3)), 'transport classification')
        require(last_service < service <= posted if work else service == 0, 'notification ticket')
        last_service = service
        times, cpus = row[20::2], row[21::2]
        stages = [0, 11] if not level else [n for n in range(12) if n != 1 or work]
        require(all((t > 0 and cpu < 4) if j in stages else (t == cpu == 0)
                    for j, (t, cpu) in enumerate(zip(times, cpus))), 'missing mark or CPU')
        if cause in (2, 3):
            require(cpus[0] == 0, 'MSI or poll outside BSP')
        if level and i:
            previous = rows[i-1][20::2]
            require(all(times[j] >= previous[j] for j in range(4, 12)),
                    'reordered queue or drawing')
        ordered = [begin, *(times[j] for j in stages), end]
        require(all(a <= b for a, b in zip(ordered, ordered[1:])) and
                times[0] < times[11] and times[11] > last_end, 'clock or presentation order')
        last_end = times[11]
        if level:
            require(glyphs > 0 and times[10] < times[11], 'no completed glyph')
            for side in (0, 1):
                seq, wake, task, life = row[12+4*side:16+4*side]
                require(seq and (not i or seq == last_seq[side]+1) and wake in (0, 1) and
                        task == ids[side] and life == task,
                        'consumer, sequence or wake')
                require(cpus[4+3*side] == cpus[5+3*side], 'producer moved under queue lock')
                last_seq[side] = seq
        else:
            require(not any(row[11:20]), 'control contains interior work')
        name = ('unknown', 'ps2', 'msi', 'poll', 'usb-repeat')[cause]
        if ps2 and repeated:
            name = 'ps2-repeat'
        paths.setdefault(name, []).append(times[11]-times[0])
        windows.append((times[0], times[11]))
        records.append(dict(token=token, path=name, cpu=list(cpus), ns=list(times),
                            wake=[row[13],row[17]], sequence=[row[12],row[16]], glyphs=glyphs))
    # Each cold press in this paced workload took a distinct reserved
    # notification. A coalesced attempt cannot create another ticket.
    require(sum(1 for row in rows[:seen] if row[10]) <= posted-merged,
            'too few independent notifications')
    result = dict(keys=seen, maintenance=maintenance, worker=worker, lost=0, duplicates=0, repeats=repeats, transport=delta,
                  paths={k:describe(v) for k,v in paths.items()}, posted=posted, merged=merged,
                  overall=describe([b-a for a,b in windows]), records=records)
    if kind == 'repeat':
        # Guest repeat uses integer milliseconds sampled just before the
        # decoder. Bound the initial delay and every repeat gap with a
        # margin of one tick at each end. Publish the actual variation.
        origins = [rows[0][24]] + [r[20] for r in rows[1:seen]]
        gaps = [b-a for a,b in zip(origins,origins[1:])]
        require(gaps[0] >= 498000000 and all(g >= 28000000 for g in gaps[1:]),
                'early USB repeat')
        result['repeat_gaps_ns'] = gaps
    if level:
        names = ['to_decode','translate','to_fifo','wake_input','take_input',
                 'to_route','wake_client','take_client','to_draw','present']
        pairs = [(0,2)] + [(i,i+1) for i in range(2,11)]
        result['stages'] = {k:describe([r['ns'][b]-r['ns'][a] for r in records])
                            for k,(a,b) in zip(names,pairs)}
        deferred = [r['ns'][1]-r['ns'][0] for r in records if r['ns'][1]]
        if deferred:
            result['stages']['worker'] = describe(deferred)
        result['wake'] = [sum(r['wake'][i] for r in records) for i in range(2)]
    return result, windows


def refusals(raw, role, ids, qmp):
    # Exercise semantic checks independently of the hashes.
    mistakes = [(0,2), (4,1), (5,1), (7,0), (8,1), (9,0), (10,1), (11,769), (13,0),
                (29+7,1), (42,0), (42+4,0), (42+6,3), (42+7,0), (42+8,1), (42+9,0),
                (42+20,0), (42+21,4), (42+42,1), (42+44,1), (42+44+4,2**64-1),
                (42+44*(CAPACITY-1),1)]
    if not role.startswith('ps2'):
        mistakes += [(12, struct.unpack_from('<Q', raw, 11*8)[0]), (42+21,2)]
    if not role.endswith('edges'):
        mistakes += [(42+11,0),(42+12,0),(42+13,2),(42+14,0),(42+15,1),(42+44+16,0),
                     (42+17,2),(42+18,0),(42+19,0),(42+24,0),(42+29,4),
                     (42+32,0),(42+38,0),(42+40,0)]
    else:
        mistakes += [(42+28,1)]
    counter = 29+(8 if role.startswith('ps2') else 2)
    reports = struct.unpack_from('<Q', raw, counter*8)[0]
    mistakes += [(counter,reports-1), (counter,reports+1)]
    if role.startswith('monitor'):
        mistakes += [(counter, reports-2*KEYS)]
    if role == 'repeat-full':
        mistakes += [(42+44+20, struct.unpack_from('<Q',raw,(42+24)*8)[0]+100000000)]
    if role == 'maintenance-full':
        mistakes += [(14,0),(15,0)]
    for field, value in mistakes:
        changed = bytearray(raw)
        struct.pack_into('<Q', changed, field*8, value)
        try:
            decode(changed, role, ids)
        except RuntimeError:
            continue
        raise RuntimeError(f'accepted field {field}')
    # Keep every QMP command and acknowledgement but eliminate dwell.
    short = [dict(r) for r in qmp]
    first = 2*(2+len(next(sequence(role))[1])*2)-1
    short[first+2]['host_monotonic'] = short[first+1]['host_monotonic']
    for bad in (short, qmp[:-1], qmp[:3]+qmp[5:], qmp[:3]+qmp[1:3]+qmp[5:]):
        try:
            events(bad, role)
        except RuntimeError:
            continue
        raise RuntimeError('accepted invalid QMP')
    return len(mistakes)+4


def verify(folder, image):
    role = folder.name
    guest = json.loads((folder/'guest.json').read_text())
    launch = json.loads((folder/'launch.json').read_text())
    argv = launch['command']
    ps2 = role.startswith('ps2')
    require(guest['role'] == role and guest['qemu_exit'] == 0 and guest['elapsed_seconds'] <= 90 and
            guest['serial_sha256'] == sha(folder/'console.log') and
            guest['launch_sha256'] == sha(folder/'launch.json') and
            guest['inputs'] == launch['inputs'] and guest['inputs']['disk.img'] == image and
            argv[argv.index('-machine')+1] == 'q35,accel=kvm,i8042='+('on' if ps2 else 'off') and
            argv[argv.index('-smp')+1] == '4' and argv[argv.index('-m')+1] == '1024M' and
            argv[argv.index('-serial')+1] == 'file:console.log' and
            [argv[i+1] for i,k in enumerate(argv) if k == '-device'] ==
            ([] if ps2 else ['nec-usb-xhci,id=xhci,msi=on,msix=off', 'usb-kbd,bus=xhci.0']),
            'changed guest or topology')
    for name in ('disk.img', 'kernel.elf', 'BOOTX64.EFI'):
        require(sha(folder/name) == guest['inputs'][name], 'changed '+name)
    require({p.name:sha(p) for p in folder.glob('*.bin')} == guest['captures'], 'boot readback')
    log = (folder/'console.log').read_text()
    BOOT['verify_log'](role, log.split('[KEY_TIMING] READY')[0], ps2)
    require(log.count('[KEY_TIMING] READY\n') == log.count('[KEY_TIMING] COMPLETE\n') == 1
            and log.index('[KEY_TIMING] READY') < log.index('[KEY_TIMING] COMPLETE') and
            not re.search(r'PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b|START_REFUSED|\] ERROR[: ]',log),
            'timing window not complete')
    if not ps2:
        require(log.count('MSI Prepared: vector=64 apic_id=0') == 1 and
                log.count('[PCI] MSI service release complete.') == 1, 'MSI not available')
    verify_clock(log)
    verify_command((folder/'command.raw').read_bytes(), role)
    symbols(folder)
    qmp = [json.loads(line) for line in (folder/'events.jsonl').read_text().splitlines()]
    events(qmp, role)
    ids = task_ids(log, role.startswith('monitor'))
    raw = (folder/'g_input_timing.raw').read_bytes()
    result, windows = decode(raw, role, ids)
    if not ps2 and role != 'poll-full':
        require('msi' in result['paths'], 'no MSI service')
    result['refused'] = refusals(raw, role, ids, qmp)
    if role.endswith('full'):
        intervals = runpy.run_path(str(HERE/'test-input-intervals.py'))['read_intervals']
        data = result['intervals'] = intervals(folder/'g_input_intervals.raw', windows)
        require(data['slots'] == 4 and len(data['overlap']) == result['keys'], 'interval population')
        if role == 'maintenance-full':
            counts, n = data['metrics'], result['maintenance']
            require(counts['cache_request']['n'] == n and counts['tlb_request']['n'] >= n and
                    data['remote']['cache_local'] == 3*n and data['remote']['tlb_local'] >= 3*n and
                    log.count(f"[TASK][CREATE] id={result['worker']} name=timing-maintain ") == 1 and
                    log.count(f"[REAPER] FREE id={result['worker']} ") == 1, 'missing maintenance requests')
    result['files'] = {f.name:sha(f) for f in sorted(folder.iterdir()) if f.is_file()}
    return result


def preflight(folder, image, role):
    log = (folder/'console.log').read_text()
    wide = rejected_reference(log)
    BOOT['verify_log'](role, log, role.startswith('ps2'))
    guest = json.loads((folder/'guest.json').read_text())
    require(wide and '[KEY_TIMING]' not in log and not (folder/'events.jsonl').exists()
            and not any(folder.glob('*.raw')) and guest['qemu_exit'] == 0 and
            guest['role'] == role and guest['inputs']['disk.img'] == image == sha(folder/'disk.img') and
            guest['serial_sha256'] == sha(folder/'console.log') and
            guest['launch_sha256'] == sha(folder/'launch.json'), 'invalid clock refusal')
    return dict(status='REFUSED_HPET_BEFORE_TIMING', wide_ns=wide,
                files={f.name:sha(f) for f in sorted(folder.iterdir()) if f.is_file()})


def observer_deltas(rows):
    # Independent boots. Differences reflect both observation and run
    # variability. Preserve the transport distribution for each comparison.
    summary = {}
    for prev, cur in [('usb-edges','usb-keys'), ('usb-keys','usb-full'),
                      ('usb-edges','usb-full'), ('monitor-edges','monitor-full')]:
        a, b = rows[prev], rows[cur]
        require(a['keys'] == b['keys'] == KEYS, 'different sample sizes')
        summary[prev+' to '+cur] = dict(
            paths=[{name:vals['n'] for name,vals in x['paths'].items()} for x in (a,b)],
            delta_ns={k:b['overall'][k]-a['overall'][k] for k in ('median','p99','maximum')})
    return summary


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument('--replay', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    args = parser.parse_args()
    os.umask(0o077)
    sources = {n:sha(HERE/n) for n in (Path(__file__).name,'test-input-intervals.py',
               'test-platform-boot.py','test-input-commands.py','foundation-qemu.py','boot_protocol.py')}
    if args.replay:
        require(not args.output and not args.image, 'replay accepts one path')
        root = args.replay
        saved = json.loads((root/'receipt.json').read_text())
        require(sources == saved['sources'], 'different readers')
        image = saved['image']
    else:
        require(args.output and args.image, 'provide output and image')
        root = args.output
        root.mkdir(parents=True, exist_ok=False)
        image = sha(args.image)
    rows, refusals_before_start = {}, {}
    for role in TRIALS:
        for attempt in range(4):
            key = f'{role}-clock-refusal-{attempt+1}'
            if not args.replay:
                capture(args, role)
                if not rejected_reference((root/role/'console.log').read_text()):
                    break
                (root/role).rename(root/key)
            elif not (root/key).exists():
                break
            refusals_before_start[key] = preflight(root/key, image, role)
            print(key, 'REFUSED_HPET_BEFORE_TIMING', flush=True)
        else:
            raise RuntimeError('clock admission exhausted')
        result = rows[role] = verify(root/role, image)
        print(role, result['overall'], 'refusals', result['refused'], flush=True)
    require(sources == {n:sha(HERE/n) for n in sources}, 'changed sources during evaluation')
    require({d.name for d in root.iterdir() if d.is_dir()} == set(rows) | set(refusals_before_start),
            'unaccounted capture')
    receipt = dict(status='PASS_INPUT_TIMING', sources=sources, image=image, trials=rows,
                   preflight_refusals=refusals_before_start, observed_deltas=observer_deltas(rows))
    require(json.loads(json.dumps(receipt)) == receipt, 'non-portable receipt type')
    if args.replay:
        require(receipt == saved, 'different receipt')
    else:
        (root/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(receipt['status'], sha(root/'receipt.json'))


if __name__ == '__main__':
    main()
