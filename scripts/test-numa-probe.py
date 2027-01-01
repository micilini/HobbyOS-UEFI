#!/usr/bin/env python3
"""Compare directed virtual NUMA distances with fixed, cache-controlled reads."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import numa_profiles as profiles
import numa_verify as firmware
import numa_allocation_verify as allocator

TIMING = runpy.run_path(str(HERE/'test-input-timing.py'))
BOOT, HOST, INPUT, require, sha = [TIMING[k] for k in ('BOOT', 'HOST', 'INPUT', 'require', 'sha')]
checked = runpy.run_path(str(HERE/'test-task-monitor.py'))['checked']
SOURCES = (Path(__file__).name, 'test-input-timing.py', 'test-platform-boot.py', 'test-input-commands.py',
           'test-task-monitor.py', 'foundation-qemu.py', 'boot_protocol.py', 'numa_verify.py',
           'numa_allocation_verify.py', 'numa_profiles.py')
ROLES = ('pair-forward', 'pair-inverted', 'quad-forward', 'quad-inverted')
CPUS, MIB, PAGES, PRIME, ROUNDS, STRIDE = 4, 1024, 64, 2, 8, 2053
LINE, PAGE = 64, 4096
LINES = PAGE*PAGES//LINE
CENSUS, REGIONS, CLIENTS, READINGS = 16, 64, 84, 132
SIZE = 8*(READINGS+18*128)
COMMANDS = (('alloctest numa', r'^\[NUMA_ALLOC\]\[END\] .* rc=0 crc=[0-9a-f]{8}$'),
            ('taskmantest numa', r'^\[NUMA_PROBE\] PASS$'),
            ('taskdiag input', r'^\[TASKDIAG\]\[INPUT-LOSS\] .* modal_stale_pop=0$'))
for name in ROLES:
    # Private profile entries for the existing EFI, SRAT and SLIT checkers.
    # Keep the supply equal at nodes 1 and 2 in the four-node comparison.
    inverted = name.endswith('inverted')
    if name.startswith('pair'):
        matrix = [[10, 37], [21, 10]] if inverted else [[10, 21], [37, 10]]
        ram, cpu_nodes = [256, 768], [0, 0, 1, 1]
    else:
        matrix = profiles.PROFILES['c16-four-inverted' if inverted else 'c16-four-slit']['distance']
        ram, cpu_nodes = [256]*4, [0, 1, 2, 3]
    profiles.PROFILES[name] = dict(cpus=CPUS, mib=MIB, memory=ram, cpu_nodes=cpu_nodes, distance=matrix)


def arguments(role):
    return [*profiles.arguments(role, CPUS, f'{MIB}M'),
            '-serial', 'file:console.log', '-qmp', 'unix:qmp,server=on,wait=off']


def symbol(root):
    output = subprocess.check_output(['nm', '-S', '--defined-only', root/'kernel.elf'], text=True)
    entries = [line.split() for line in output.splitlines() if line.endswith(' g_numa_probe')]
    require(len(entries) == 1 and entries[0][2] == 'b' and int(entries[0][1], 16) == SIZE, 'NUMA ABI')
    return int(entries[0][0], 16)


def exercise(folder, monitor, command, wait, text):
    wait(r'^\[NUMA\]\[END\] .* status=PASS crc=[0-9a-f]{8}$')
    if TIMING['rejected_reference'](text()):
        return
    TIMING['verify_clock'](text())
    INPUT['wait_for_retirement'](text, 0, ['usb-activation'])
    address = symbol(folder)
    fd = os.open(folder, os.O_DIRECTORY | os.O_RDONLY)
    try:
        client = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for word, marker in COMMANDS:
            for key in [*word, 'ret']:
                for down in (True, False):
                    client.input(HOST['qmp_key_events'](key, down), time.monotonic()+4)
                    time.sleep(.022)
            wait(marker)
    finally:
        client.close()
        TIMING['read_bytes'](monitor, address, SIZE, folder/'numa.raw')


def capture(args, role):
    args.accel, args.legacy_loader, args.timeout = 'kvm', None, 240
    guest = BOOT['run'](args, role, uart=lambda *_: arguments(role), exercise=exercise,
                        usb_only=True, cpu_topology=True, geometry=(1, 4, 1, MIB))
    (args.output/role/'guest.json').write_text(json.dumps(guest, indent=2)+'\n')


def check_usb(log, records):
    requests = [{'execute': 'qmp_capabilities'}]
    keys = len('mem\ncpu topology\n')
    for word, _ in COMMANDS:
        keys += len(word)+1
        requests.extend(dict(execute='input-send-event', arguments=dict(events=HOST['qmp_key_events'](k, down)))
                        for k in [*word, 'ret'] for down in (True, False))
    require(len(records) == 1+2*len(requests) and records[0]['direction'] == 'receive' and
            'QMP' in records[0]['message'], 'QMP trace')
    previous = records[0]['host_monotonic']
    for i, request in enumerate(requests, 1):
        sent, reply = records[2*i-1:2*i+1]
        tag = f'input-{i}'
        require(previous <= sent['host_monotonic'] <= reply['host_monotonic'] and
                sent['direction'] == 'send' and sent['message'] == dict(request, id=tag) and
                reply['direction'] == 'receive' and reply['message'] == {'id': tag, 'return': {}},
                'USB command order or acknowledgment')
        previous = reply['host_monotonic']
    INPUT['diagnostics']([s for s in log.splitlines() if '[TASKDIAG]' in s], keys, False)
    return keys


def digest(words):
    mask = (1 << 64)-1
    h = 14695981039346656037
    for i in words:
        value = ((i+1)*0x9e3779b97f4a7c15 & mask) ^ 0xd33db33fdea15247
        h = (h ^ value)*1099511628211 & mask
    return h


FULL_HASH = digest(range(PAGES*PAGE//8))
READ_HASH = digest((i*STRIDE % LINES)*(LINE//8) for i in range(LINES))


def series(data):
    ordered = sorted(data)
    n = len(data)
    require(n and ordered[0] > 0, 'empty measurement')
    return dict(samples=n, minimum=ordered[0], median=(ordered[(n-1)//2]+ordered[n//2])/2,
                p99=ordered[(99*n-1)//100], maximum=ordered[-1], total=sum(ordered))


def analyze(raw, role, topology):
    require(len(raw) == SIZE, 'NUMA readback size')
    words = struct.unpack(f'<{SIZE//8}Q', raw)
    spec = profiles.PROFILES[role]
    nodes = len(spec['memory'])
    require(words[:7] == (1, CPUS, nodes, PAGES, ROUNDS, PRIME, LINE) and words[7] in (1, 2) and
            words[8] == STRIDE and words[11:16] == (CPUS*nodes*ROUNDS, nodes*PAGES, CPUS, 0, 1),
            'workload geometry or completion')
    begin, end = words[9:11]
    require(0 < begin < end < begin+60*10**9, 'workload deadline')
    cpus = [r for k, r in topology if k == 'CPU']
    memory = [r for k, r in topology if k == 'NODE']
    ranges = [r for k, r in topology if k == 'RANGE']
    require(len(cpus) == CPUS and len(memory) == nodes, 'topology geometry')
    regions = []
    for n in range(4):
        offset = REGIONS+n*5
        base, before, after, checked_pages, returned = words[offset:offset+5]
        cuts = [list(words[i:i+4]) for i in (CENSUS+16*stage+4*n for stage in range(3))]
        if n >= nodes:
            require(not any(words[offset:offset+5]) and not any(map(any, cuts)), 'phantom node')
            continue
        for stage, (eligible, free, cache, owned) in enumerate(cuts):
            require(eligible == free+cache+owned and eligible*PAGE == memory[n]['managed_bytes'] and
                    owned == cuts[0][3]+(PAGES if stage == 1 else 0), 'node accounting')
        require(base > 0 and not base % PAGE and before == after == FULL_HASH and
                checked_pages == PAGES*2 and returned == PAGES, 'dataset contents or release')
        for p in range(base, base+PAGES*PAGE, PAGE):
            require([r['node'] for r in ranges if r['first'] <= p < p+PAGE <= r['end']] == [n],
                    'page outside node')
        regions.append(dict(base=base, pages=PAGES, node=n, census=cuts))
    clients, cells = [], []
    last, offset = begin, READINGS
    for slot, cpu in enumerate(cpus):
        start = CLIENTS+slot*12
        ident, apic, node, pid, gen, first, final, method, line, a, b, done = words[start:start+12]
        require(ident == slot == cpu['slot'] and (apic, node) == (cpu['apic'], cpu['node']) and
                pid and gen and first == final == 1 << slot and words[7] <= method <= 2 and
                line == LINE and last <= a < b <= end and done == 1, 'client identity or affinity')
        clients.append(dict(slot=slot, apic=apic, node=node, pid=pid, generation=gen, method=method))
        pairs = [[] for _ in range(nodes)]
        last = a
        for turn in range(ROUNDS):
            for index in range(nodes):
                target = (turn+slot+index) % nodes
                r = words[offset:offset+18]
                offset += 18
                distance = spec['distance'][node][target]
                require(r[:7] == (slot, apic, node, target, distance, turn, LINES) and
                        r[15:] == (slot, apic, 1), 'migration, cache coverage or wrong distance')
                require(r[9:12] == (READ_HASH,)*3 and r[14] == READ_HASH, 'read or warmup mismatch')
                t0, t1, t2, t3 = r[7], r[8], r[12], r[13]
                require(last <= t0 < t1 < t2 < t3 <= b, 'overlapping or missing pass')
                last = t3
                pairs[target].append((t1-t0, t3-t2))
        last = b
        for target, samples in enumerate(pairs):
            cells.append(dict(slot=slot, source=node, target=target,
                              distance=spec['distance'][node][target],
                              after_flush_ns=series([x for x, _ in samples]),
                              after_warmup_ns=series([y for _, y in samples])))
    require(not any(words[offset:]) and len({c['pid'] for c in clients}) == CPUS and
            len({c['generation'] for c in clients}) == CPUS, 'trailing readings or reused task')
    return dict(cache_method=words[7], cache_line=LINE, rounds=ROUNDS, stride=STRIDE,
                warmups=PRIME, bytes_per_node=PAGES*PAGE, loads_per_pass=LINES,
                bytes_read_per_pass=8*LINES, data_digest=FULL_HASH, read_digest=READ_HASH,
                elapsed_ns=end-begin, regions=regions, clients=clients, matrix=cells)


def readback_controls(raw, role, topology):
    # Mutate observations before any artifact hash checks.
    bad = [0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, CENSUS, CENSUS+19,
           CENSUS+35, REGIONS, REGIONS+1, REGIONS+2, REGIONS+3, REGIONS+4, REGIONS+5,
           CLIENTS, CLIENTS+1, CLIENTS+2, CLIENTS+3, CLIENTS+4, CLIENTS+5, CLIENTS+6,
           CLIENTS+7, CLIENTS+8, CLIENTS+9, CLIENTS+10, CLIENTS+11]
    bad += list(range(READINGS, READINGS+18))
    bad += [READINGS+18*CPUS*ROUNDS*len(profiles.PROFILES[role]['memory'])-1]
    if role.startswith('pair'):
        bad += [REGIONS+10, SIZE//8-1]
    for index in bad:
        changed = bytearray(raw)
        struct.pack_into('<Q', changed, 8*index, 0 if index in (CLIENTS+3, CLIENTS+4) else (1 << 64)-1)
        try:
            analyze(changed, role, topology)
        except RuntimeError:
            continue
        raise RuntimeError(f'accepted observation mutation {index}')
    return len(bad)


def retirements(log, fallback, report):
    workers = [('numa-allocator', r['task'], r['life']) for r in fallback['workers']]
    workers += [('numa-reader', c['pid'], c['generation']) for c in report['clients']]
    require(len({w[1] for w in workers}) == 6 and log.count(' name=numa-allocator ') == 2 and
            log.count(' name=numa-reader ') == 4, 'unexpected worker count')
    for name, task, generation in workers:
        birth = f'[TASK][CREATE] id={task} name={name} '
        death = f'[REAPER] FREE id={task} '
        lines = [s for s in log.splitlines() if '[STACK_GUARD][RETIRE]' in s and f' task={task} ' in s]
        require(log.count(birth) == log.count(death) == len(lines) == 1 and
                f' lifecycle={generation} ' in checked(lines[0]) and
                ' requested=f acknowledged=f status=COMPLETE' in lines[0], 'worker lifetime')
        limits = ('[NUMA_ALLOC][BEGIN]', '[NUMA_ALLOC][END]') if name == 'numa-allocator' else (
                  '[NUMA_ALLOC][END]', '[NUMA_PROBE] PASS')
        require(log.index(limits[0]) < log.index(birth) < log.index(death) < log.index(lines[0]) <
                log.index(limits[1]), 'retirement order')


def fallback_check(raw, role):
    # Validate the historical allocator's full CRC, ordered exhaustion,
    # first fallback, cross-CPU release and exact local reallocation.
    result = allocator.allocation(raw, role)
    rows = allocator.decode(raw)
    begin = rows[0][1]
    require(begin['primary'] == begin['local'] == 0, 'unexpected fallback origin')
    nodes = len(profiles.PROFILES[role]['memory'])
    supply = [r for k, r in rows if k == 'NODE' and r['stage'] == 1]
    require([r['node'] for r in supply] == list(range(nodes)) and
            all(r['global'] > 0 for r in supply[1:]), 'missing alternatives')
    if nodes == 4:
        require(supply[1]['eligible'] == supply[2]['eligible'], 'unequal alternative capacity')
    require(result['remote'] == (2 if role == 'quad-inverted' else 1), 'unexpected first fallback')
    result['alternative_pages'] = [r['global']+r['cached'] for r in supply[1:]]
    return result


def verify(root, role, image):
    guest = json.loads((root/'guest.json').read_text())
    launch = json.loads((root/'launch.json').read_text())
    argv = launch['command']
    require(guest['role'] == role and guest['qemu_exit'] == 0 and 0 < guest['elapsed_seconds'] <= 240 and
            guest['serial_sha256'] == sha(root/'console.log') and
            guest['launch_sha256'] == sha(root/'launch.json') and launch['inputs'] == guest['inputs'] and
            image == guest['inputs']['disk.img'] and argv[:9] == [
                'qemu-system-x86_64', '-machine', 'q35,accel=kvm,i8042=off', '-cpu', 'host',
                '-smp', profiles.geometry(role), '-m', f'{MIB}M'] and
            argv[argv.index('-object'):] == arguments(role) and 'usb-kbd,bus=xhci.0' in argv,
            'guest configuration')
    for name in ('disk.img', 'kernel.elf', 'BOOTX64.EFI'):
        require(sha(root/name) == guest['inputs'][name], 'changed '+name)
    require(guest['captures'] and {f.name:sha(f) for f in root.glob('*.bin')} == guest['captures'],
            'boot readback')
    symbol(root)
    raw = (root/'console.log').read_bytes()
    log = raw.decode('ascii', errors='replace').replace('\r', '')
    BOOT['verify_log'](role, log)
    TIMING['verify_clock'](log)
    require(not INPUT['FATAL'].search(log) and
            [s for s in log.splitlines() if '[NUMA_PROBE]' in s] == ['[NUMA_PROBE] PASS'],
            'failure or incomplete measurement')
    topology = firmware.verify(raw, role)
    require(topology['source'] == 2 and topology['distance_source'] == 1, 'missing SRAT or SLIT')
    inventory = firmware.inventory(raw)
    fallback = fallback_check(raw, role)
    data = (root/'numa.raw').read_bytes()
    readings = analyze(data, role, inventory)
    retirements(log, fallback, readings)
    records = [json.loads(line) for line in (root/'events.jsonl').read_text().splitlines()]
    usb = check_usb(log, records)
    refused = readback_controls(data, role, inventory)
    other = role.split('-')[0]+('-forward' if role.endswith('-inverted') else '-inverted')
    for check in (lambda: firmware.verify(raw, other),
                  lambda: fallback_check(raw.replace(b'[NUMA_ALLOC][OWNED]', b'[NUMA_ALLOC][UNOWNED]', 1), role),
                  lambda: check_usb(log, records[:-2]+records[-4:-2]),
                  lambda: retirements(log.replace(f" task={readings['clients'][0]['pid']} lifecycle=",
                                                               ' task=0 lifecycle=', 1), fallback, readings)):
        try:
            check()
        except (ValueError, RuntimeError):
            refused += 1
            continue
        raise RuntimeError('accepted transport or topology mutation')
    return dict(inputs=guest['inputs'], topology=topology, fallback=fallback, usb_events=usb,
                readings=readings, refused=refused,
                files={f.name:sha(f) for f in sorted(root.iterdir()) if f.is_file()})


def compare(trials):
    reference = trials[ROLES[0]]
    for t in trials.values():
        require(t['inputs'] == reference['inputs'] and
                t['readings']['cache_method'] == reference['readings']['cache_method'],
                'different binary, firmware or cache policy')
    results = {}
    for kind in ('pair', 'quad'):
        a, b = [trials[kind+'-'+s] for s in ('forward', 'inverted')]
        require(a['topology']['raw_tables']['SLIT'] != b['topology']['raw_tables']['SLIT'],
                'identical distance tables')
        first, second = [v['readings']['matrix'] for v in (a, b)]
        require([(r['slot'], r['source'], r['target']) for r in first] ==
                [(r['slot'], r['source'], r['target']) for r in second], 'changed CPU placement')
        results[kind] = dict(fallback=[a['fallback']['remote'], b['fallback']['remote']],
                             source=0, distances=[[c['distance'] for c in m if not c['slot']]
                                                  for m in (first, second)])
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--image', type=Path)
    parser.add_argument('--replay', type=Path)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    args = parser.parse_args()
    os.umask(0o077)
    sources = {s:sha(HERE/s) for s in SOURCES}
    root = args.replay or args.output
    if not root or (args.replay and (args.image or args.output)) or (not args.replay and not args.image):
        parser.error('provide --image and --output, or --replay')
    if args.replay:
        saved = json.loads((root/'receipt.json').read_text())
        image = saved['image']
        require(saved['sources'] == sources, 'different readers')
    else:
        image = sha(args.image)
        root.mkdir(parents=True, exist_ok=False)
        args.firmware = args.firmware.resolve(strict=True)
    trials, refusals = {}, {}
    for role in ROLES:
        # Retain a wide KVM preflight separately. Never rerun started work.
        for attempt in range(4):
            key = f'{role}-clock-refusal-{attempt+1}'
            if not args.replay:
                capture(args, role)
                require(sha(args.image) == image, 'image changed')
                if not TIMING['rejected_reference']((root/role/'console.log').read_text()):
                    break
                (root/role).rename(root/key)
            elif not (root/key).exists():
                break
            refusals[key] = TIMING['preflight'](root/key, image, role)
            print(key, 'REFUSED_HPET_BEFORE_TIMING', flush=True)
        else:
            raise RuntimeError('clock admission exhausted')
        trial = trials[role] = verify(root/role, role, image)
        print(role, 'fallback', trial['fallback']['remote'], 'refused', trial['refused'], flush=True)
    require(sources == {s:sha(HERE/s) for s in SOURCES}, 'reader changed during measurement')
    require({f.name for f in root.iterdir() if f.is_dir()} == set(trials) | set(refusals), 'extra guest')
    report = dict(status='PASS_NUMA_PROBE', image=image, sources=sources, trials=trials,
                  preflight_refusals=refusals, comparison=compare(trials))
    if args.replay:
        require(report == saved, 'different receipt')
    else:
        (root/'receipt.json').write_text(json.dumps(report, indent=2)+'\n')
    print(report['status'], sha(root/'receipt.json'))


if __name__ == '__main__':
    main()
