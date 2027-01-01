#!/usr/bin/env python3
"""Verify scheduler idle recovery, paired work and bidirectional dispatch."""
import argparse
from collections import Counter
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess
import time
import zlib

HERE = Path(__file__).resolve().parent
BASE = runpy.run_path(str(HERE/'test-taskman-cost.py'))
BOOT, INPUT, HOST, require, sha, checked, describe = (
    BASE[key] for key in ('BOOT','INPUT','HOST','require','sha','checked','describe'))
SOURCES = (Path(__file__).name, *BASE['SOURCES'])
PAIRS = {'siblings': (2, 3), 'cores': (1, 2)}
GEOMETRY = (1, 2, 2, 1024)
SAMPLES, HOPS = 10, 8
SHORT, LONG, WARM = 16384, 524288, 4096
GROUP = 18+26*SAMPLES
GATES = 52+4*GROUP
FIRST_HOP = GATES+(HOPS+1)*10
SIZE = (FIRST_HOP+16*HOPS)*8
LABELS = ('unclassified', 'P', 'E')
RELATIONS = ('unclassified', 'siblings', 'cores')


def reference(rounds):
    """Independent affine exponentiation over uint64_t, starting at one."""
    a, b, value = 1664525, 1013904223, 1
    mask = (1 << 64)-1
    while rounds:
        if rounds & 1:
            value = (a*value+b) & mask
        a, b = a*a & mask, (a+1)*b & mask
        rounds >>= 1
    return value


def serial(log):
    lines = [line for line in log.splitlines() if '[MIGRATION]' in line]
    require(len(lines) == 2+(SIZE+63)//64 and lines[0] == '[MIGRATION] BEGIN', 'serial framing')
    data = bytearray()
    for line in lines[1:-1]:
        header = f'[MIGRATION][RAW] offset={len(data)} data='
        require(line.startswith(header), 'serial offset')
        chunk = line[len(header):]
        require(re.fullmatch('[0-9a-f]+',chunk) and len(chunk) == 2*min(64,SIZE-len(data)),
                'serial payload')
        data.extend(bytes.fromhex(chunk))
    require(lines[-1] == f'[MIGRATION] COMPLETE bytes={SIZE} crc={zlib.crc32(data):x}', 'serial CRC')
    return bytes(data)


def decode(data, pair):
    require(len(data) == SIZE, 'probe ABI')
    values = struct.unpack(f'<{SIZE//8}Q', data)
    (version, size, cpus, clock, epoch, period, ticks0, ticks1, begin, end, observer, relation,
     short, long, warm, samples, hops, sealed) = values[:18]
    require((version,size,short,long,warm,samples,hops,sealed) ==
            (1,SIZE,SHORT,LONG,WARM,SAMPLES,HOPS,1), 'profile')
    require(3 <= cpus <= 2048 and len(set((*pair,observer))) == 3 and
            max(*pair,observer) < cpus and observer == next(i for i in range(cpus) if i not in pair),
            'observer slot')
    require(clock in (1,2,4) and epoch == clock and period == 1000 and 0 < ticks0 < ticks1 and
            0 < begin < end < begin+30_000_000_000, 'unstable clock or timer')
    endpoints = []
    for i, expected in enumerate(pair):
        (slot,apic,source,reason,package,core,thread,shift,hybrid,known,raw,model,kind) = (
            values[18+i*13:31+i*13])
        require(slot == expected and source in (0,1,2) and bool(reason) != bool(source) and
                hybrid in (0,1) and known in (0,1) and 0 <= raw <= 255 and model < 1<<24 and
                (not known or raw in (0x20,0x40)), 'CPUID record')
        require((shift < 32 and core == apic >> shift and thread == apic % (1 << shift)) if source
                else core == slot and not (package or shift or thread), 'topology key')
        expected_kind = {0x40:1, 0x20:2}.get(raw, 0) if source and hybrid and known else 0
        require(kind == expected_kind, 'unsupported core classification')
        endpoints.append(dict(slot=slot,apic=apic,source=source,reason=reason,package_key=package,
                              core_key=core,thread_id=thread,smt_shift=shift,hybrid=hybrid,
                              core_type_known=known,core_type=raw,native_model=model,kind=LABELS[kind]))
    a,b = endpoints
    trusted = a['source'] and b['source']
    require(a['apic'] != b['apic'] and relation == (
            0 if not trusted else 1 if a['core_key']==b['core_key'] else 2), 'SMT relation')
    tasks = []

    def register(key, name):
        require(all(key) and not any(t['id'] == key[0] or t['lifecycle'] == key[1] for t in tasks),
                'duplicate worker')
        tasks.append(dict(id=key[0], lifecycle=key[1], name='probe-'+name))

    def stamp(row, task, slot):
        require(row[:2] == task and row[2] == slot and begin <= row[3] <= end and
                0 < row[4] <= row[3], 'stamp identity')
        return row[3],row[4]

    supervisor, migrant, gates = values[44:46], values[46:48], [values[48:50], values[50:52]]
    register(supervisor, 'supervisor')
    register(migrant, 'migrant')
    for gate in gates:
        register(gate, 'occupant')
    groups = []
    prior = begin
    for g in range(4):
        pos = 52+GROUP*g
        side, busy = g//2, g%2
        target, peer = pair[side], pair[1-side]
        runner, neighbor = values[pos+2:pos+4], values[pos+4:pos+6]
        register(runner, 'runner')
        require(values[pos:pos+2] == (target,busy), 'target configuration')
        entered, exited, batches = prior, end, 0
        if busy:
            register(neighbor, 'neighbor')
            entered, cpu0 = stamp(values[pos+6:pos+11],neighbor,peer)
            exited, cpu1 = stamp(values[pos+11:pos+16],neighbor,peer)
            batches, checksum = values[pos+16:pos+18]
            require(0 < cpu1-cpu0 <= exited-entered and entered >= prior and batches and
                    checksum == reference(256*batches), 'neighbor lifetime or work')
        else:
            require(not any(values[pos+4:pos+18]), 'peer in quiet group')
        series = {SHORT:[], LONG:[]}
        last_generation = last_cpu = progress = 0
        for i in range(SAMPLES):
            base = pos+18+i*26
            row = values[base:base+26]
            generation,idle0,idle1,h0,h1,issue,delivered,rounds,result,p0,p1 = row[:11]
            resumed,cpu = stamp(row[11:16],runner,target)
            start,cpu0 = stamp(row[16:21],runner,target)
            stop,cpu1 = stamp(row[21:26],runner,target)
            require(generation > last_generation and entered <= idle0 and prior <= idle0 and
                    idle0+1_000_000 <= idle1 <= issue <= resumed <= start < stop <= exited and
                    issue <= delivered <= end and h0 == h1 and h0, 'idle witness or resume chronology')
            require(last_cpu <= cpu <= cpu0 and 0 < cpu1-cpu0 <= stop-start and
                    rounds == (LONG if (i^g)&1 else SHORT) and result == reference(WARM+rounds),
                    'runtime or work')
            require(progress <= p0 <= p1 <= batches and busy == bool(p0), 'peer progress')
            prior, last_generation, last_cpu, progress = stop,generation,cpu1,p1
            series[rounds].append(dict(idle=idle1-idle0, resume=resumed-issue, signal=delivered-issue,
                                       wall=stop-start, cpu=cpu1-cpu0, progress=p1-p0))
        for rounds,rows in series.items():
            advanced = sum(r['progress'] > 0 for r in rows)
            require(len(rows) == SAMPLES//2 and bool(advanced) == bool(busy), 'busy overlap')
            groups.append(dict(slot=target,peer=peer,busy=busy,rounds=rounds,advanced=advanced,
                               metrics={key:describe([r[key] for r in rows]) for key in rows[0]}))
        if busy:
            prior = exited

    holds = []
    for i in range(HOPS+1):
        offset, side = GATES+i*10, 1-i%2
        t,cpu0 = stamp(values[offset:offset+5], gates[side],pair[side])
        u,cpu1 = stamp(values[offset+5:offset+10], gates[side],pair[side])
        require(prior <= t and 0 < cpu1-cpu0 <= u-t < 250_000_000, 'pressure bound')
        holds.append((t,u))
    transfers = []
    cpu = 0
    for i in range(HOPS):
        row = values[FIRST_HOP+16*i:FIRST_HOP+16*(i+1)]
        origin, destination = pair[i%2], pair[1-i%2]
        pre,c0 = stamp(row[:5],migrant,origin)
        resume,c1 = stamp(row[5:10],migrant,destination)
        post,c2 = stamp(row[10:15],migrant,destination)
        taken, released = holds[i+1][0], holds[i][1]
        require(prior <= pre and holds[i][0] <= pre <= taken <= released <= resume < post <= holds[i+1][1]
                and cpu <= c0 <= c1 < c2 and c2-c1 <= post-resume and c1-c0 <= resume-pre and
                row[15] == reference(WARM+SHORT), 'migration handoff')
        prior,cpu = post,c2
        transfers.append(dict(origin=origin,destination=destination,request_ns=pre,
                              source_held_ns=taken,destination_released_ns=released,
                              resumed_ns=resume,first_work_end_ns=post))
    direction = []
    for origin in pair:
        rows = [r for r in transfers if r['origin'] == origin]
        direction.append(dict(origin=origin,destination=rows[0]['destination'],
                              handoff=describe([r['resumed_ns']-r['request_ns'] for r in rows]),
                              release=describe([r['resumed_ns']-r['destination_released_ns'] for r in rows]),
                              work=describe([r['first_work_end_ns']-r['resumed_ns'] for r in rows])))
    return dict(cpus=cpus,source=clock,epoch=epoch,period_us=period,ticks=ticks1-ticks0,
                observer=observer,relation=RELATIONS[relation],endpoints=endpoints,tasks=tasks,
                groups=groups,transfers=transfers,directions=direction)


def challenge(data, pair):
    changes = [(0,9),(1,0),(3,3),(4,3),(5,500),(7,0),(9,0),(10,pair[0]),(11,9),(12,0),
               (17,0),(18,pair[1]),(30,9),(44,0),(46,0),(49,0),(52,2048),(53,1),(56,1),
               (70,0),(72,0),(74,0),(75,0),(77,1),(78,0),(79,1),(81,0),(83,pair[1]),
               (86,0),(94,0),(52+GROUP+16,0),(52+GROUP+17,0),(GATES,0),(GATES+2,pair[0]),
               (GATES+8,0),(FIRST_HOP+2,pair[1]),(FIRST_HOP+6,0),(FIRST_HOP+7,pair[0]),
               (FIRST_HOP+8,0),(FIRST_HOP+15,0)]
    for index,value in changes:
        raw = bytearray(data)
        struct.pack_into('<Q',raw,8*index,value)
        try:
            decode(raw,pair)
        except RuntimeError:
            continue
        raise RuntimeError(f'accepted invalid field {index}')
    return len(changes)


def environment(log, data, result, required=True):
    """Read separate pinned-CPU observations. They never change the probe clock."""
    lines = [s for s in log.splitlines() if '[CPU_ENV]' in s]
    if not lines and not required:
        return dict(status='unavailable', reason='not_recorded', windows=[])
    require(len(lines) == 12 and log.index('[MIGRATION] BEGIN') < log.index(lines[0]) and
            log.index(lines[-1]) < log.index('[MIGRATION][RAW]'), 'environment framing')
    values = struct.unpack(f'<{SIZE//8}Q',data)
    actors = result['endpoints']
    skip = ('virtual' if result['source']==2 else
            'unclassified' if any(e['kind']=='unclassified' for e in actors) else None)
    names = 'probe window end slot apic reason sig base advertised read first last target core package aperf mperf'
    hex_fields = {'probe','sig','advertised','read','target','core','package','aperf','mperf'}
    meters = ('target','core','package','aperf','mperf')
    check = zlib.crc32(data)
    rows = []
    for i,line in enumerate(lines):
        prefix,_,crc = line.rpartition(' crc=')
        require(crc == f'{zlib.crc32(prefix.encode()):x}', 'environment CRC')
        fields = prefix.split(' ')
        require(fields[:2] == ['[CPU_ENV]','v=1'] and len(fields)==19, 'environment schema')
        row = {}
        for key,field in zip(names.split(),fields[2:]):
            name,_,raw = field.partition('=')
            require(name==key, 'environment field')
            if name == 'reason':
                row[name] = raw
            else:
                base = 16 if name in hex_fields else 10
                require(re.fullmatch('[0-9a-f]{1,16}' if base==16 else '[0-9]{1,20}',raw) and
                        int(raw,base) < 1<<64, 'environment number')
                row[name] = int(raw,base)
        w = i//2
        endpoint = actors[w//2 if w<4 else w-4]
        require((row['probe'],row['window'],row['end'],row['slot']) ==
                (check,w,i%2,endpoint['slot']), 'environment binding')
        why = row['reason']
        advertised, read = row['advertised'],row['read']
        require(why in ('virtual','unclassified','identity','vendor','leaf1','hypervisor','no_msr',
                        'model','core_type','leaf6','no_meters','observed','msr_unavailable') and
                row['sig'] < 1<<32 and row['base'] < 1<<16 and row['apic'] < 1<<32 and
                advertised in (0,3,5,7,24,27,29,31) and not read & ~advertised,
                'environment flags')
        if skip:
            require(why==skip and not (row['first'] or row['last'] or row['sig'] or row['apic']),
                    'unexpected virtual or unclassified observation')
        else:
            require(why not in ('virtual','unclassified') and
                    (why=='identity' or row['apic']==endpoint['apic']) and
                    values[8] <= row['first'] <= row['last'] <= values[9],
                    'environment identity or clock')
        if advertised:
            require((row['sig'] & ~15)==0x90670 and
                    why==('observed' if read==advertised else 'msr_unavailable'),
                    'environment processor or read status')
        else:
            require(why not in ('observed','msr_unavailable'), 'meters missing')
        require((not row['base'] or advertised & 24) and
                all(read & (1<<bit) or not row[key] for bit,key in enumerate(meters)),
                'unread meter has data')
        for bit,key in ((1,'core'),(2,'package')):
            target = (row['target']>>16) & 255
            delta = (row[key]>>16) & 255
            valid = (read & (1<<bit) and read & 1 and row[key] & (1<<31)
                     and 0 < target < 255 and delta <= target and row[key] != (1<<64)-1)
            row[key+'_c'] = target-delta if valid else None
        rows.append(row)

    windows = []
    prior = values[8]
    for w in range(6):
        left,right = rows[2*w:2*w+2]
        if w < 4:
            pos = 52 + GROUP*w
            start = values[pos+9] if w%2 else values[pos+19]
            stop = values[pos+14] if w%2 else values[pos+18+(SAMPLES-1)*26+24]
        else:
            start,stop = values[GATES+3],values[GATES+HOPS*10+8]
        if not skip:
            require(prior <= left['first'] <= left['last'] <= start <= stop <= right['first'],
                    'environment overlaps timed work')
            if w < 4:
                prior = right['last']
        nominal = left['base']
        da = right['aperf'] - left['aperf']
        dm = right['mperf'] - left['mperf']
        frequency = None
        if (left['read'] & right['read'] & 24 == 24 and 0 < nominal < 65535 and
                nominal == right['base'] and da > 0 and dm > 0 and
                max(right['aperf'],right['mperf']) < (1<<64)-1):
            frequency = nominal * 1000 * da // dm
        readings = [r[k] for r in (left,right) for k in ('core_c','package_c')] + [frequency]
        status = ('available' if all(x is not None for x in readings) else
                  'partial' if any(x is not None for x in readings) else 'unavailable')
        windows.append(dict(window=w,slot=left['slot'],scope='capacity' if w<4 else 'migration',
                            busy=bool(w%2) if w<4 else None,status=status,
                            active_khz_estimate=frequency,opening=left,closing=right))
    statuses = {w['status'] for w in windows}
    return dict(status=next(iter(statuses)) if len(statuses)==1 else 'partial',
                reference='CPUID.16H nominal MHz times delta APERF / delta MPERF',
                scope='Logical CPU across the entire group or all hops, including other activity',
                temperature='Endpoint observations in degrees C, not peaks',windows=windows)


def validate_log(log, pair, require_environment=False):
    data = serial(log)
    result = decode(data,pair)
    require(not re.search(r'PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b|\] ERROR[: ]|\[MIGRATION\] REFUSED',log),
            'runtime failure')
    clocks = re.findall(r'^\[CLOCKSOURCE\] version=\d+ source=(\d+) epoch=(\d+) cpus=(\d+) ', log,re.M)
    require(clocks == [(str(result['source']),str(result['epoch']),str(result['cpus']))],
            'boot clock mismatch')
    cpus = [dict(item.split('=',1) for item in row.split()) for row in
            re.findall(r'^\[CPU_TOPOLOGY\]\[CPU\] (.*)$',log,re.M)]
    require([int(c['slot']) for c in cpus] == list(range(result['cpus'])), 'CPU inventory')
    for endpoint in result['endpoints']:
        c = cpus[endpoint['slot']]
        require(all(int(c[key]) == value for key,value in endpoint.items() if key != 'kind'),
                'boot and probe topology disagree')
    window = log.split('[MIGRATION] BEGIN\n',1)[1]
    created = Counter(re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name=(probe-[^ ]+) ',window,re.M))
    require(created == Counter((str(t['id']),t['name']) for t in result['tasks']), 'worker inventory')
    for task in result['tasks']:
        tid = task['id']
        birth = f"[TASK][CREATE] id={tid} name={task['name']} "
        free = f"[REAPER] FREE id={tid} "
        retired = [row for row in window.splitlines() if row.startswith('[STACK_GUARD][RETIRE] ')
                   and f" task={tid} lifecycle={task['lifecycle']} " in row]
        require(window.count(free) == 1 and len(retired) == 1 and
                'status=COMPLETE' in checked(retired[0]) and
                window.index(birth) < window.index(free) < window.index(retired[0]), 'worker retirement')
    result['refusals'] = challenge(data,pair)
    result['environment'] = environment(log,data,result,require_environment)
    return result


def symbol(folder):
    symbols = subprocess.check_output(['nm','-S','--defined-only',folder/'kernel.elf'], text=True)
    row = [line.split() for line in symbols.splitlines() if line.endswith(' g_migration_probe')]
    require(len(row) == 1 and row[0][2] == 'b' and int(row[0][1],16) == SIZE, 'missing probe symbol')
    return int(row[0][0],16)


def events(pair):
    return INPUT['keys'](f'taskmantest migration {pair[0]} {pair[1]}')


def verify_qmp(records, pair):
    expected = [{'execute':'qmp_capabilities'}]
    expected.extend({'execute':'input-send-event','arguments':dict(events=e)} for e in events(pair))
    require(len(records) == 1+2*len(expected) and records[0]['direction'] == 'receive' and
            'QMP' in records[0]['message'], 'QMP framing')
    last = records[0]['host_monotonic']
    for i,expected_request in enumerate(expected,1):
        send,reply = records[i*2-1:i*2+1]
        tag = f'input-{i}'
        require(last <= send['host_monotonic'] <= reply['host_monotonic'] and
                send['direction'] == 'send' and send['message'] == dict(expected_request,id=tag) and
                reply['direction'] == 'receive' and reply['message'] == {'id':tag,'return':{}}, 'QMP request')
        last = reply['host_monotonic']


def exercise(folder, monitor, command, wait, text):
    del command
    INPUT['wait_for_retirement'](text,0,['usb-activation'])
    address = symbol(folder)
    origin = len(text())
    fd = os.open(folder,os.O_DIRECTORY|os.O_RDONLY)
    try:
        client = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for e in events(PAIRS[folder.name]):
            client.input(e,time.monotonic()+4)
            time.sleep(.026)
        wait(r'^\[MIGRATION\] (COMPLETE|REFUSED) ')
        if '[MIGRATION] COMPLETE' in text():
            INPUT['wait_for_retirement'](text,origin,['probe-supervisor','probe-migrant']+
                ['probe-runner']*4+['probe-neighbor']*2+['probe-occupant']*2)
    finally:
        client.close()
        monitor.sendall(f'memsave {address:#x} {SIZE} migration.raw\n'.encode())
        raw = folder/'migration.raw'
        deadline = time.monotonic()+5
        while not raw.exists() or raw.stat().st_size != SIZE:
            require(time.monotonic() < deadline,'QEMU readback')
            time.sleep(.025)


def verify(folder, image):
    role = folder.name
    log = (folder/'console.log').read_text(encoding='ascii')
    BOOT['verify_log'](role,log.split('[MIGRATION] BEGIN')[0],cpus=4)
    guest = json.loads((folder/'guest.json').read_text())
    launch = json.loads((folder/'launch.json').read_text())
    argv = launch['command']
    require(guest['role'] == role and guest['qemu_exit'] == 0 and guest['elapsed_seconds'] <= 90 and
            guest['inputs'] == launch['inputs'] and guest['inputs']['disk.img'] == image and
            guest['serial_sha256'] == sha(folder/'console.log') and
            guest['launch_sha256'] == sha(folder/'launch.json') and
            guest['captures'] == {p.name:sha(p) for p in folder.glob('*.bin')}, 'capture receipt')
    for key,value in (('-machine','q35,accel=kvm,i8042=off'),('-smp','4,sockets=1,cores=2,threads=2'),
                      ('-cpu','host'),('-m','1024M'),('-serial','file:console.log')):
        require(argv.count(key)==1 and argv[argv.index(key)+1] == value, 'guest '+key)
    require([argv[i+1] for i,k in enumerate(argv) if k == '-device'] ==
            ['qemu-xhci,id=xhci','usb-kbd,bus=xhci.0'], 'guest devices')
    for name in ('disk.img','kernel.elf','BOOTX64.EFI'):
        require(guest['inputs'][name] == sha(folder/name), 'changed '+name)
    symbol(folder)
    verify_qmp([json.loads(line) for line in (folder/'events.jsonl').read_text().splitlines()],PAIRS[role])
    data = (folder/'migration.raw').read_bytes()
    require(serial(log) == data, 'serial and memory evidence disagree')
    result = validate_log(log,PAIRS[role],require_environment=True)
    require(result['cpus'] == 4 and result['relation'] == role, 'CPU pair not available')
    result['files'] = {p.name:sha(p) for p in sorted(folder.iterdir()) if p.is_file()}
    return result


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False,description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--output', type=Path)
    action.add_argument('--replay', type=Path)
    action.add_argument('--serial', type=Path)
    parser.add_argument('--pair', nargs=2, type=int)
    parser.add_argument('--require-environment', action='store_true',
                        help='require separate meter evidence, including explicit unavailability')
    parser.add_argument('--image',type=Path)
    parser.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    args = parser.parse_args()
    os.umask(0o077)
    if args.serial:
        require(args.pair and not args.image, 'serial requires --pair A B')
        print(json.dumps(validate_log(args.serial.read_text(encoding='ascii'),args.pair,
                                      args.require_environment),indent=2))
        return
    require(not args.require_environment, '--require-environment is for serial replay')
    require(not args.pair and bool(args.image) == bool(args.output), 'choose image or replay')
    folder = args.output or args.replay
    sources = {name:sha(HERE/name) for name in SOURCES}
    if args.output:
        folder.mkdir(parents=True,exist_ok=False)
        args.accel,args.legacy_loader,args.timeout = 'kvm',None,90
        image = sha(args.image)
    else:
        saved = json.loads((folder/'receipt.json').read_text())
        require(saved['sources'] == sources, 'different reader')
        image = saved['image']
    results = {}
    for role in PAIRS:
        if args.output:
            def uart(*unused):
                return ['-serial','file:console.log','-qmp','unix:qmp,server=on,wait=off']
            row = BOOT['run'](args,role,uart=uart,exercise=exercise,usb_only=True,geometry=GEOMETRY)
            require(sha(args.image)==image, 'image drift')
            (folder/role/'guest.json').write_text(json.dumps(row,indent=2)+'\n')
        results[role] = verify(folder/role,image)
        print(role,'PASS',len(results[role]['transfers']),'transfers',results[role]['refusals'],'refusals',
              flush=True)
    require({d.name for d in folder.iterdir() if d.is_dir()} == set(PAIRS) and
            sources == {k:sha(HERE/k) for k in SOURCES}, 'campaign drift')
    receipt = dict(status='PASS_MIGRATION_SOFTWARE',image=image,sources=sources,roles=results)
    if args.output:
        (folder/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    else:
        require(receipt == saved, 'evidence mismatch')
    print(receipt['status'])


if __name__ == '__main__':
    main()
