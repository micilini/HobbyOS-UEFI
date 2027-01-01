#!/usr/bin/env python3
"""Exercise real shell, timer and reaper work with two physical hole patterns."""
import argparse
from collections import namedtuple
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess
import time

HERE = Path(__file__).resolve().parent
COST = runpy.run_path(str(HERE/'test-taskman-cost.py'))
INPUT, HOST, BOOT, require, sha, checked, describe = [
    COST[k] for k in ('INPUT', 'HOST', 'BOOT', 'require', 'sha', 'checked', 'describe')]
verify_clock = runpy.run_path(str(HERE/'test-input-timing.py'))['verify_clock']
SOURCES = (Path(__file__).name, 'test-input-timing.py', *COST['SOURCES'])
ROLES = ('linear', 'fragmented')
WAVES, SHORT, TIMERS, SAMPLES = 12, 4, 24, 2048
JOBS, ALARMS = 1+WAVES*SHORT, WAVES*TIMERS
SERVICES = 16+3*4+2
MEMORY = SERVICES+6*6
INTERVALS = MEMORY+6*14
JOB = INTERVALS+WAVES*2
ALARM = JOB+JOBS*10
PROGRESS = ALARM+ALARMS*8
SIZE = (PROGRESS+SAMPLES*8)*8
TAG = '[BACKGROUND]'
DRAIN, PASS = TAG+'[DRAIN]', TAG+' PASS'


def marker(i):
    return f'{TAG}[WAVE] index={i}'


def sequence(role):
    yield None, f'taskmantest background {role}'
    for i in range(WAVES):
        yield marker(i), 'diag'
    yield DRAIN, 'taskmantest background report'
    yield PASS, 'taskdiag input'


def symbol(folder):
    symbols = subprocess.check_output(['nm', '-S', '--defined-only', folder/'kernel.elf'], text=True)
    entry = [line.split() for line in symbols.splitlines() if line.endswith(' g_background_probe')]
    reserve = [line.split() for line in symbols.splitlines() if line.endswith(' reserve')]
    require(len(entry) == 1 and entry[0][2] == 'b' and int(entry[0][1], 16) == SIZE, 'background ABI')
    require(len(reserve) == 1 and reserve[0][2] == 'b' and 256 <= int(reserve[0][1], 16) <= 4096,
            'missing static diagnostic workspace')
    return int(entry[0][0], 16), int(reserve[0][1], 16)


def exercise(folder, monitor, command, wait, text):
    verify_clock(text())
    INPUT['wait_for_retirement'](text, 0, ['usb-activation'])
    time.sleep(.3)
    address, _ = symbol(folder)
    fd = os.open(folder, os.O_DIRECTORY | os.O_RDONLY)
    try:
        client = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for boundary, word in sequence(folder.name):
            if boundary:
                wait('^'+re.escape(boundary)+'$')
            for key in [*word, 'ret']:
                for down in (True, False):
                    client.input(HOST['qmp_key_events'](key, down), time.monotonic()+4)
                    time.sleep(.022)
        wait(r'^\[TASKDIAG\]\[INPUT-LOSS\] .* modal_stale_pop=0$')
    finally:
        client.close()
        # Preserve the failing cut too, even when the serial verdict refused it.
        monitor.sendall(f'memsave {address:#x} {SIZE} background.raw\n'.encode())
        raw = folder/'background.raw'
        deadline = time.monotonic()+5
        while not raw.exists() or raw.stat().st_size != SIZE:
            require(time.monotonic() < deadline, 'background readback')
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


PAGE, STACK, WINDOW = 4096, 16384, 256
Memory = namedtuple('Memory', 'at ram requested backing free largest allocated retired '
                    'live owned slots quarantined changing used')
Job = namedtuple('Job', 'before ready entry finished pid generation actual lifecycle cpu completed')
Progress = namedtuple('Progress', 'at scans claimed reaped zombies inflight deferred running')


def rows(values, first, width, count):
    return [values[i:i+width] for i in range(first, first+width*count, width)]


def memory(values, fragmented, piece, physical, task_bytes, window_time):
    cuts = [Memory(*r) for r in rows(values, MEMORY, 14, 6)]
    baseline, worker, filled, split, returned, final = cuts
    require(all(a.at < b.at for a, b in zip(cuts, cuts[1:])) and
            filled.at < window_time < split.at, 'memory sample order')
    require(physical and physical % PAGE == 0 and physical+WINDOW*PAGE <= 2**64 and
            worker.ram >= 33*1024**2 and worker.largest >= 4*1024**2 and
            piece == worker.largest//20//PAGE*PAGE, 'controlled pressure')
    maps = []
    for words in rows(values, 16, 4, 3):
        maps.append(''.join(str((w >> k) & 1) for w in words for k in range(64)))
    expected = '10'*128 if fragmented else '1'*128+'0'*128
    require(maps == ['0'*WINDOW, expected, '1'*WINDOW], 'physical window ownership')
    runs = [max(map(len, bitmap.split('0'))) for bitmap in maps]
    for i, cut in enumerate(cuts):
        allocated = (0, 1, 1, 1, JOBS, JOBS)[i]
        retired = (0, 0, 0, 0, JOBS-1, JOBS)[i]
        extra = allocated-retired
        require(cut.allocated == baseline.allocated+allocated and
                cut.retired == baseline.retired+retired and cut.live == baseline.live+extra and
                cut.owned == baseline.owned+extra*STACK and cut.slots+extra == baseline.slots and
                cut.quarantined == cut.changing == 0, f'stack balance at cut {i}')
        pages = (0, 0, WINDOW, WINDOW//2, 0, 0)[i]
        require(cut.ram+pages*PAGE+extra*STACK == baseline.ram and
                cut.backing == baseline.backing == cut.used+cut.free and
                0 < cut.largest <= cut.free and 0 < cut.requested <= cut.used,
                f'RAM or heap balance at cut {i}')
    require(task_bytes > STACK and worker.requested-baseline.requested == task_bytes-STACK and
            filled.requested == worker.requested+16*piece and split.requested == worker.requested+8*piece and
            filled.used == worker.used+16*piece and split.used == worker.used+8*piece and
            filled.largest <= split.largest < worker.largest and split.largest > 0 and
            (split.largest < 8*piece if fragmented else split.largest >= 8*piece),
            'heap fragment pattern')
    # The shell can have a live sleep timer at RETURNED. Use the stable shell
    # cuts before creation and after retirement for exact heap conservation.
    require((final.requested, final.used, final.free) ==
            (baseline.requested, baseline.used, baseline.free), 'heap did not recover')
    return cuts, dict(window_base=physical, window_pages=WINDOW, page_bytes=PAGE,
                      free_pages=[s.count('1') for s in maps], largest_run_pages=runs,
                      heap_piece_bytes=piece, cuts={name: cut._asdict() for name, cut in
                        zip(('base', 'worker', 'filled', 'split', 'returned', 'restored'), cuts)})


def collection(values, samples, begin, end, short_clear, all_clear, cuts, intervals, jobs, task_bytes):
    require(1 < samples <= SAMPLES and not any(values[PROGRESS+samples*8:]), 'sample count')
    p = [Progress(*r) for r in rows(values, PROGRESS, 8, samples)]
    first, last = p[0], p[-1]
    initial, peak = values[SERVICES-2:SERVICES]
    require(begin <= first.at <= cuts[0].at and short_clear < last.at <= cuts[-1].at <= all_clear and
            first.zombies == first.inflight == last.zombies == last.inflight == 0 and
            last.reaped-first.reaped == JOBS and last.scans > first.scans and
            initial < peak <= JOBS and max(r.zombies for r in p) <= peak, 'collection endpoints')
    require(all(a.at < b.at and a.scans <= b.scans and a.claimed <= b.claimed and a.reaped <= b.reaped
                for a, b in zip(p, p[1:])), 'regressing collection')
    for r in p:
        require(r.inflight == r.claimed-r.reaped == r.deferred+r.running and
                r.zombies+r.claimed-first.claimed <= sum(j.finished <= r.at for j in jobs),
                'unbalanced retirement')
    require(any(r.at < end and r.reaped > first.reaped for r in p) and
            any(end < r.at <= cuts[4].at and not r.zombies+r.inflight and
                r.reaped == first.reaped+JOBS-1 for r in p), 'no progress before or after bursts')
    waves = []
    for start, finish in intervals:
        inside = [r for r in p if start <= r.at <= finish]
        require(inside, 'unobserved burst')
        waves.append(dict(reaped=inside[-1].reaped-first.reaped,
                          max_pending=max(r.zombies+r.inflight for r in inside)))
    changes = [dict(at_ns=b.at-begin, count=b.reaped-a.reaped)
               for a, b in zip(p, p[1:]) if b.reaped > a.reaped]
    scan_times = [b.at for a, b in zip(p, p[1:]) if b.scans > a.scans]
    pending = max(r.zombies+r.inflight for r in p)
    return dict(waves=waves, samples=samples, max_zombies=peak, sampled_max_pending=pending,
                sampled_stack_bytes=pending*STACK, sampled_task_and_stack_bytes=pending*task_bytes,
                reaped=last.reaped-first.reaped, observed_releases=changes, scans=last.scans-first.scans,
                sample_gap_ns=describe([b.at-a.at for a, b in zip(p, p[1:])]),
                observed_scan_gap_ns=describe([b-a for a, b in zip(scan_times, scan_times[1:])]),
                after_burst_to_short_clear_ns=short_clear-end, after_burst_to_base_ns=all_clear-end)


def analyze(raw, role):
    require(len(raw) == SIZE, 'readback size')
    v = struct.unpack(f'<{SIZE//8}Q', raw)
    fragmented = role == 'fragmented'
    require(v[:5] == (2, fragmented, WAVES, JOBS, ALARMS), 'workload geometry')
    piece, physical, begin, end, short_clear, all_clear, samples, task_bytes, failed, done, split = v[5:16]
    require(not failed and done == 1 and 0 < begin < end < short_clear < all_clear < begin+36*10**9,
            'timed out or incomplete')
    services = rows(v, SERVICES, 6, 6)
    service_runs = {}
    for i, (name, cpu) in enumerate((('input-thread', 0), ('shell-thread', 0), ('reaper', 1))):
        a, b = services[i], services[i+3]
        require(a[0] and a[1] and a[2:5] == (cpu, 1, cpu) and a[:5] == b[:5] and 0 < a[-1] < b[-1],
                'service identity, affinity or progress')
        service_runs[name] = dict(id=a[0], generation=a[1], cpu=cpu, schedules=b[-1]-a[-1])
    cuts, mem = memory(v, fragmented, piece, physical, task_bytes, split)
    intervals = rows(v, INTERVALS, 2, WAVES)
    previous = cuts[3].at
    for start, stop in intervals:
        require(previous <= start and start+750000000 <= stop <= end, 'wave timing')
        previous = stop
    jobs = [Job(*row) for row in rows(v, JOB, 10, JOBS)]
    require(len({j.pid for j in jobs} | {s[0] for s in services}) == JOBS+3, 'task reuse')
    for i, j in enumerate(jobs):
        require(j.pid and j.generation and j.pid == j.actual and j.generation == j.lifecycle and
                j.cpu == j.completed == 1 and j.before <= j.ready <= j.entry < j.finished,
                'task dispatch')
        if i:
            a, b = intervals[(i-1)//SHORT]
            require(a <= j.before < j.finished <= b, 'job outside its burst')
        else:
            require(cuts[0].at <= j.before < j.entry <= cuts[1].at and
                    end < cuts[4].at <= short_clear <= j.finished <= cuts[-1].at,
                    'maintenance lifecycle')
    previous_id, previous_generation, delays = 0, 0, []
    for i, row in enumerate(rows(v, ALARM, 8, ALARMS)):
        before, armed, fired, owner, cpu, completed, tid, gen = row
        a, b = intervals[i//TIMERS]
        require(owner == cpu == completed == 1 and a <= before <= armed <= fired <= b and
                fired//1000000 >= before//1000000+120 and tid & 0xffff == gen >> 48 == 2 and
                tid >> 16 and gen & ((1 << 48)-1) and tid > previous_id and gen > previous_generation,
                'missing, duplicate, early or misdirected timer')
        previous_id, previous_generation = tid, gen
        delays.append(fired-before)
    stats = collection(v, samples, begin, end, short_clear, all_clear, cuts, intervals, jobs, task_bytes)
    return dict(services=service_runs, memory=mem, retirement=stats,
                maintenance_ready_to_entry_ns=jobs[0].entry-jobs[0].ready,
                short_ready_to_entry_ns=describe([j.entry-j.ready for j in jobs[1:]]),
                timer_request_to_callback_ns=describe(delays),
                burst_span_ns=end-intervals[0][0]), jobs


def verify_usb(records, role):
    expected = [{'execute': 'qmp_capabilities'}]
    keys = 0
    for _, word in sequence(role):
        keys += len(word)+1
        expected.extend(dict(execute='input-send-event', arguments=dict(events=HOST['qmp_key_events'](k, down)))
                        for k in [*word, 'ret'] for down in (True, False))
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
    return keys+len('mem\ncpu\n')


def diagnostics(log, sent, split_ram):
    boundaries = [marker(i) for i in range(WAVES)]+[DRAIN, PASS]
    lines = log.splitlines()
    require([x for x in lines if TAG in x] == boundaries and
            log.count('[DIAG]') == 8*WAVES and log.count('[TASKDIAG]') == 3,
            'missing or repeated command')
    pos = [lines.index(tag) for tag in boundaries]
    free = []
    for i in range(WAVES):
        diag = [x for x in lines[pos[i]:pos[i+1]] if '[DIAG]' in x]
        require(len(diag) == 8 and diag[:3] == [
            '[DIAG][CURRENT] source=current mode=normal reason=none video=1 ps2=0 usb=1 rx=off',
            '[DIAG][PREVIOUS] source=firmware status=absent reason=none entries=0',
            '[DIAG][LAST] source=current cause=unknown'] and diag[4:] == [
            '[DIAG][CPU] online=4 failed=0',
            '[DIAG][PCI] status=COMPLETE functions=6 omitted=0 errors=0 deferred=0',
            '[DIAG][DRIVER] type=xhci hc=0 owner=131074 generation=1 state=ready available=1 '
            'last_failure=none step=none error=0', '[DIAG][END] status=complete'],
            f'no complete diagnostic during burst {i}')
        m = re.fullmatch(r'\[DIAG\]\[MEM\] total=(\d+) global_free=(\d+|busy) cached=excluded', diag[3])
        require(m and int(m[1]) >= split_ram, 'invalid diagnostic RAM')
        free.append(None if m[2] == 'busy' else int(m[2]))
    # Emergency diagnostics intentionally never wait for the allocator lock.
    measured = [n for n in free if n is not None]
    require(measured and 32*1024**2 <= min(measured) <= max(measured) <= split_ram,
            'missing memory headroom')
    INPUT['diagnostics']([x for x in lines[pos[-1]:] if '[TASKDIAG]' in x], sent, False)
    return dict(commands=WAVES, usb_events=sent, global_free=free, busy=free.count(None))


def stacks(log, jobs, physical, fragmented):
    first = log.find(f'[TASK][CREATE] id={jobs[0].pid} name=bg-maint ')
    start = log.rfind('[STACK_GUARD][ALLOC]', 0, first)
    require(0 <= start < first and log.count(' name=bg-') == JOBS, 'coordinator creation')
    rows = log[start:].splitlines()
    allocations = [i for i, line in enumerate(rows) if '[STACK_GUARD][ALLOC]' in line]
    retirements = [i for i, line in enumerate(rows) if '[STACK_GUARD][RETIRE]' in line]
    require(len(allocations) == len(retirements) == JOBS and
            sum('[REAPER] FREE' in line for line in rows) == JOBS, 'stack count')
    tokens, requests, reused = set(), set(), 0
    for n, (position, job) in enumerate(zip(allocations, jobs)):
        name = 'bg-short' if n else 'bg-maint'
        born = f'[TASK][CREATE] id={job.pid} name={name} flags=0x000000000000000A class=NORMAL source=kthread'
        freed = rf'\[REAPER\] FREE id={job.pid} generation=[1-9]\d* reason=NORMAL stack_bytes={STACK}'
        free = [i for i, line in enumerate(rows) if re.fullmatch(freed, line)]
        retired = [i for i in retirements if f' task={job.pid} ' in rows[i]]
        require(rows.count(born) == len(free) == len(retired) == 1 and
                position < rows.index(born) < free[0] < retired[0] < rows.index(PASS),
                'stack retirement order')
        if n:
            wave = (n-1)//SHORT
            stop = marker(wave+1) if wave+1 < WAVES else DRAIN
            require(rows.index(marker(wave)) < position < rows.index(born) < rows.index(stop),
                    'unexpected short task')
        prefix = r'slot=(\d+) generation=([1-9]\d*) '
        tail = (r'base=([a-f0-9]{16}) physical=([a-f0-9]{16}) bytes=16384 '
                r'request=([1-9]\d*) requested=f acknowledged=f status=COMPLETE')
        alloc = re.fullmatch(r'\[STACK_GUARD\]\[ALLOC\] '+prefix+tail, checked(rows[position]))
        retire = re.fullmatch(r'\[STACK_GUARD\]\[RETIRE\] '+prefix+
                              f'task={job.pid} lifecycle={job.generation} '+tail, checked(rows[retired[0]]))
        require(alloc and retire and alloc.groups()[:4] == retire.groups()[:4] and
                int(alloc[5]) < int(retire[5]), 'allocation or retirement acknowledgement')
        tokens.add(alloc.groups()[:2])
        requests.update([alloc[5], retire[5]])
        # Short tasks can use released pages. A four-page stack cannot fit
        # inside alternating single holes or overlap any retained fragment.
        frame = int(alloc[4], 16)
        require(frame and not frame % PAGE, 'stack frame alignment')
        intersection = range(max(physical, frame), min(physical+WINDOW*PAGE, frame+STACK), PAGE)
        if intersection:
            require(n and not fragmented and max(intersection) < physical+WINDOW*PAGE//2,
                    'stack overlaps held frames')
            reused += 1
    require(len(tokens) == JOBS and len(requests) == JOBS*2, 'repeated stack or shootdown')
    return reused


def console(log, role, sent, metrics, jobs):
    require(not INPUT['FATAL'].search(log), 'guest failure')
    BOOT['verify_log'](role, log)
    verify_clock(log)
    for name, service in metrics['services'].items():
        require(log.count(f"[TASK][CREATE] id={service['id']} name={name} ") == 1, 'service creation')
    mem = metrics['memory']
    diags = diagnostics(log, sent, mem['cuts']['split']['ram'])
    reused = stacks(log, jobs, mem['window_base'], role == 'fragmented')
    return dict(diagnostics=diags, stack_allocations_touching_window=reused)


def controls(raw, role, log, sent, metrics, jobs, usb):
    # Test semantic rejection before the outer evidence hashes are compared.
    mutations = [(1, int(role == 'linear')), (5, 0), (6, 0), (9, 0), (10, 0), (11, 0),
                 (12, STACK), (13, 1), (14, 0), (15, 0), (16, 1), (20, 0), (24, 0), (29, 0),
                 (SERVICES+2, 1), (SERVICES+14, 0), (SERVICES+23, 1),
                 (MEMORY+3*14+1, 0), (MEMORY+3*14+5, 0), (MEMORY+5*14+2, 0),
                 (MEMORY+5*14+7, 0), (MEMORY+5*14+11, 1), (INTERVALS+1, 0),
                 (JOB+11, 0), (JOB+17, 0), (JOB+18, 0), (JOB+19, 2),
                 (ALARM+2, 0), (ALARM+3, 0), (ALARM+5, 2), (ALARM+14, 2),
                 (PROGRESS+2, 0), (PROGRESS+5, 1), (PROGRESS+8, 0), (SIZE//8-1, 1)]
    for index, value in mutations:
        changed = bytearray(raw)
        struct.pack_into('<Q', changed, index*8, value)
        try:
            analyze(changed, role)
        except RuntimeError:
            continue
        raise RuntimeError(f'accepted readback mutation {index}')
    bad = [('[DIAG][END]', ''), (marker(5), marker(4)), ('usb_drops=0', 'usb_drops=1'),
           ('[BACKGROUND] PASS', ''), ('[CLOCKSOURCE_CPU]', ''),
           (f'task={jobs[1].pid} lifecycle=', 'task=0 lifecycle=')]
    for before, after in bad:
        try:
            console(log.replace(before, after, 1), role, sent, metrics, jobs)
        except RuntimeError:
            continue
        raise RuntimeError('accepted log mutation '+before)
    try:
        verify_usb(usb[:-2]+usb[-4:-2], role)
    except RuntimeError:
        return len(mutations)+len(bad)+1
    raise RuntimeError('accepted duplicate USB transaction')


def replay(folder, role):
    root = folder/role
    guest = json.loads((root/'guest.json').read_text())
    launch = json.loads((root/'launch.json').read_text())
    argv = launch['command']
    require(guest['role'] == role and guest['qemu_exit'] == 0 and 0 < guest['elapsed_seconds'] <= 90 and
            guest['serial_sha256'] == sha(root/'console.log') and
            guest['launch_sha256'] == sha(root/'launch.json') and launch['inputs'] == guest['inputs'] and
            argv[:9] == ['qemu-system-x86_64', '-machine', 'q35,accel=kvm,i8042=off', '-cpu', 'host',
                         '-smp', '4', '-m', '1024M'] and
            argv[-8:] == ['-device', 'qemu-xhci,id=xhci', '-device', 'usb-kbd,bus=xhci.0',
                          '-serial', 'file:console.log', '-qmp', 'unix:qmp,server=on,wait=off'],
            'unexpected guest or launch')
    for name in ('disk.img', 'kernel.elf', 'BOOTX64.EFI'):
        require(sha(root/name) == guest['inputs'][name], 'changed '+name)
    require(guest['captures'] and {f.name:sha(f) for f in root.glob('*.bin')} == guest['captures'],
            'boot readback')
    _, reserve = symbol(root)
    records = [json.loads(x) for x in (root/'events.jsonl').read_text().splitlines()]
    sent = verify_usb(records, role)
    raw = (root/'background.raw').read_bytes()
    log = (root/'console.log').read_text(encoding='ascii', errors='replace')
    metrics, jobs = analyze(raw, role)
    metrics.update(console(log, role, sent, metrics, jobs))
    metrics['diagnostics']['static_workspace_bytes'] = reserve
    refused = controls(raw, role, log, sent, metrics, jobs, records)
    return dict(inputs=guest['inputs'], metrics=metrics, refused=refused,
                hashes={f.name:sha(f) for f in sorted(root.iterdir()) if f.is_file()})


def main():
    p = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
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
        args.firmware = args.firmware.resolve(strict=True)
        capture(args)
    trials = {r:replay(folder, r) for r in ROLES}
    a, b = [trials[r]['metrics'] for r in ROLES]
    require(trials['linear']['inputs'] == trials['fragmented']['inputs'], 'different candidates')
    require(a['memory']['heap_piece_bytes'] == b['memory']['heap_piece_bytes'], 'different load')
    require(a['stack_allocations_touching_window'] > 0 == b['stack_allocations_touching_window'],
            'no physical allocation contrast')
    left, right = [m['memory']['cuts']['split'] for m in (a, b)]
    require(left['largest'] > right['largest'] and left['ram'] == right['ram'] and
            left['free'] == right['free'], 'unmatched fragmentation comparison')
    require(sources == {s:sha(HERE/s) for s in SOURCES}, 'changed reader')
    report = dict(status='PASS_BACKGROUND_PROBE', sources=sources, trials=trials)
    receipt = folder/'receipt.json'
    if not args.replay:
        receipt.write_text(json.dumps(report, indent=2)+'\n')
    require(json.loads(receipt.read_text()) == report, 'replay mismatch')
    print(report['status'], sha(receipt))


if __name__ == '__main__':
    main()
