#!/usr/bin/env python3
"""Replay equal work with independent vCPU, RAM and worker sweeps in KVM."""
import argparse
from collections import namedtuple
from functools import lru_cache
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import struct
import subprocess
import time

HERE = Path(__file__).resolve().parent
COST = runpy.run_path(str(HERE/'test-taskman-cost.py'))
INPUT, HOST, BOOT, require, sha, checked, describe = [
    COST[k] for k in ('INPUT', 'HOST', 'BOOT', 'require', 'sha', 'checked', 'describe')]
SOURCES = (Path(__file__).name, *COST['SOURCES'])
MAX_CPUS, JOBS, ITEMS, WORDS, GROUP = 2048, 48, 768, 512, 8
HEADER, JOB, META, CLASSES, LOCK, CPU = 18, 14, 5, 64, 16, 23
BEFORE = HEADER + JOB*JOBS
ROWS = META + LOCK*CLASSES
AFTER = BEFORE + ROWS + MAX_CPUS*CPU
EVENTS = AFTER + ROWS + MAX_CPUS*CPU
SIZE = 8*(EVENTS + ITEMS*4)
TEST_CLASS = 30
MIB = 2**20
LIMIT = 30_000_000_000
MASK = (1 << 64)-1
ROLES = {f'cpu{n}-jobs{w}-ram{m}': (n, w, m) for n,w,m in [
    (4,4,1024), (1,4,1024), (24,4,1024), (33,4,1024), (65,4,1024), (129,4,1024),
    (4,1,1024), (4,24,1024), (4,48,1024), (24,24,1024), (4,4,512), (4,4,2048)]}
Job = namedtuple('Job', 'pid generation actual life target first last posted start end digest items sleeps finished')
Row = namedtuple('Row', 'slot apic generation queued dequeued inbound outbound reserved committed cancelled '
                 'switched interactive normal open published local coalesced submitted received redundant '
                 'pre_timeout send_failed indeterminate')
CUMULATIVE = Row._fields[2:11]+Row._fields[14:]
Stat = namedtuple('Stat', 'attempts acquired released contended try_failed wait_total wait_max hold_max '
                  'wait_valid wait_invalid wait_unavailable hold_valid hold_invalid hold_unavailable pending owned')


def geometry(role):
    n, _, mib = ROLES[role]
    sockets = {33:3, 65:5, 129:3}.get(n, 1)
    return sockets, n//sockets, 1, mib


def admit(role):
    n, _, mib = ROLES[role]
    mem = int(re.search(r'^MemAvailable:\s+(\d+) kB$', Path('/proc/meminfo').read_text(), re.M)[1])*1024
    group = Path('/sys/fs/cgroup')
    cap = group/'memory.max'
    if cap.exists() and cap.read_text().strip() != 'max':
        mem = min(mem, int(cap.read_text())-int((group/'memory.current').read_text()))
    other = subprocess.run(['ps','-C','qemu-system-x86_64','-o','pid='], capture_output=True, text=True)
    require(not other.stderr and other.returncode in (0,1), 'QEMU inventory')
    return dict(geometry=list(geometry(role)), cpus=n, ram=mem, logical=os.cpu_count(),
                allowed=sorted(os.sched_getaffinity(0)), load=list(os.getloadavg()),
                others=other.stdout.split(), kvm=os.access('/dev/kvm', os.R_OK | os.W_OK),
                timestamp=time.time_ns(), reserve=(mib+4096)*MIB)


def admission(a, role):
    n, _, mib = ROLES[role]
    require(a['geometry'] == list(geometry(role)) and a['cpus'] == n and
            a['ram'] >= a['reserve'] == (mib+4096)*MIB and a['disk'] >= (4096+150)*MIB and
            a['kvm'] and a['logical'] >= len(a['allowed']) > 0 and a['others'] == [] and
            a['timestamp'] > 0, 'insufficient host resources or concurrent VM')


def symbol(folder, symbol_name="g_scaling_probe", size=SIZE):
    lines = subprocess.check_output(['nm', '-S', '--defined-only', folder/'kernel.elf'], text=True)
    found = [x.split() for x in lines.splitlines() if x.endswith(' '+symbol_name)]
    require(len(found) == 1 and found[0][2] == 'b' and int(found[0][1],16) == size, 'scaling ABI')
    return int(found[0][0],16)


def channels(*_):
    return ['-serial','file:console.log','-qmp','unix:qmp,server=on,wait=off']


def keys(role):
    return [*f'taskmantest scale {ROLES[role][1]}', 'ret']


def save(folder, monitor, address, size, name):
    monitor.sendall(f'memsave {address:#x} {size} {name}\n'.encode())
    end = time.monotonic()+6
    raw = folder/name
    while not raw.exists() or raw.stat().st_size != size:
        require(time.monotonic() < end, 'readback '+name)
        time.sleep(.025)
    return raw.read_bytes()


def exercise(folder, monitor, command, wait, text):
    role = folder.name
    INPUT['wait_for_retirement'](text, 0, ['usb-activation'])
    address = symbol(folder)
    origin = len(text())
    fd = os.open(folder, os.O_DIRECTORY | os.O_RDONLY)
    try:
        client = HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp', folder/'events.jsonl', time.monotonic()+5)
    finally:
        os.close(fd)
    try:
        for key in keys(role):
            for down in (True, False):
                client.input(HOST['qmp_key_events'](key, down), time.monotonic()+5)
                time.sleep(.06)
        wait(r'^\[SCALING\] (?:PASS|FAIL) .* reason=\d+$')
        require('[SCALING] PASS' in text()[origin:], 'workload refused')
        n,w,_ = ROLES[role]
        INPUT['wait_for_retirement'](text, origin, ['scale-job']*w)
        end = time.monotonic()+3
        while len(re.findall(r'^\[STACK_REQUEST\]\[RETIRE\] [^\n]+ crc=[0-9a-f]{8}\n',
                             text()[origin:],re.M)) < w:
            require(time.monotonic() < end, 'incomplete retirement proof')
            time.sleep(.03)
        done = symbol(folder, 'g_audit_completed', 8)
        addr = symbol(folder, 'g_timing_audit', 262144*160)
        count, = struct.unpack('<Q',save(folder,monitor,done,8,'completed.raw'))
        require(2*w <= count <= 8192 and count*n <= 262144, 'request record range')
        save(folder,monitor,addr,count*n*160,'requests.raw')
        details = symbol(folder, 'g_audit', 8192*160)
        save(folder,monitor,details,count*160,'operations.raw')
    finally:
        client.close()
        save(folder, monitor, address, SIZE, 'scaling.raw')


def capture(args, roles):
    args.accel, args.legacy_loader, args.timeout = 'kvm', None, 240
    args.output.mkdir(parents=True, exist_ok=False)
    image = sha(args.image)
    for role in roles:
        pre = admit(role)
        pre['disk'] = shutil.disk_usage(args.output).free
        (args.output/(role+'.json')).write_text(json.dumps(pre, indent=2)+'\n')
        admission(pre, role)
        row = BOOT['run'](args, role, uart=channels, exercise=exercise, usb_only=True, geometry=geometry(role))
        require(sha(args.image) == image == row['inputs']['disk.img'], 'image changed')
        (args.output/role/'guest.json').write_text(json.dumps(row, indent=2)+'\n')


@lru_cache(None)
def oracle(count):
    sums = [0]*count
    for i in range(ITEMS):
        h = 14695981039346656037 ^ i
        for k in range(WORDS):
            h = ((h ^ (i << 32 | k))*1099511628211) & MASK
        sums[i%count] = (sums[i%count]+h) & MASK
    return sums


def destinations(role):
    n, w, _ = ROLES[role]
    return [i*(n-1)//(w-1) if 1 < w <= n else i%n for i in range(w)]


def apics(role):
    sockets, cores, _, _ = geometry(role)
    return [(socket << (cores-1).bit_length()) + cpu for socket in range(sockets) for cpu in range(cores)]


def analyze(raw, role):
    n, w, _ = ROLES[role]
    require(len(raw) == SIZE, 'report length')
    def read(pos, size):
        return struct.unpack_from(f'<{size}Q', raw, pos*8)
    (v, state, cpus, workers, items, words, group, epoch, source, begin, end, digest,
     commits, generation, classes, error, prepare, ready) = read(0, HEADER)
    require((v,state,cpus,workers,items,words,group,commits,generation,classes,error) ==
            (2,2,n,w,ITEMS,WORDS,GROUP,ITEMS,1,44,0) and
            source == epoch in (1,2) and digest == sum(oracle(w)) & MASK and
            0 < prepare < ready <= begin < end and ready-prepare <= LIMIT and end-begin <= LIMIT,
            'wrong state, geometry, checksum, clock or deadline')
    jobs = [Job(*read(HEADER+i*JOB,JOB)) for i in range(w)]
    require(len({j.pid for j in jobs}) == w and len({j.generation for j in jobs}) == w and
            not any(read(HEADER+w*JOB, (JOBS-w)*JOB)), 'duplicate or unplanned task')
    for i,j in enumerate(jobs):
        require(j.pid == j.actual > 0 and j.generation == j.life > 0 and
                j.first == j.target == j.last == destinations(role)[i] and
                begin <= j.posted <= j.start < j.end <= end and
                (not i or jobs[i-1].posted <= j.posted) and j.finished == 1 and
                (j.items, j.sleeps, j.digest) == (ITEMS//w, ITEMS//w//GROUP, oracle(w)[i]), 'worker proof')

    acquisitions, last, order = [], [j.start for j in jobs], [0]*w
    for i in range(ITEMS):
        a,b,c,t = read(EVENTS+i*4,4)
        k = i%w
        require(last[k] <= a <= b <= c <= jobs[k].end and order[k] < t <= ITEMS, 'local lock interval')
        last[k], order[k] = c,t
        acquisitions.append((t,a,b,c))
    require(any(a < b for _,a,b,_ in acquisitions) and any(b < c for _,_,b,c in acquisitions),
            'no progress in acquisition or critical section clock')
    acquisitions.sort()
    require([e[0] for e in acquisitions] == list(range(1,ITEMS+1)) and
            all(prev[3] <= cur[2] for prev,cur in zip(acquisitions,acquisitions[1:])),
            'duplicate or overlapping critical section')

    def cut(pos):
        start, finish, seq, pending, owned = read(pos,META)
        stats = [Stat(*read(pos+META+i*LOCK,LOCK)) for i in range(CLASSES)]
        require(start <= finish and seq and sum(x.pending for x in stats) == pending and
                sum(x.owned for x in stats) == owned and not any(any(x) for x in stats[classes:]),
                'lock census')
        for s in stats:
            require(s.acquired+s.try_failed+s.pending == s.attempts and s.acquired == s.owned+s.released and
                    s.contended <= s.acquired and s.wait_unavailable == s.acquired and
                    s.hold_unavailable == s.released and
                    not any((s.wait_valid,s.wait_invalid,s.hold_valid,s.hold_invalid,
                             s.wait_total,s.wait_max,s.hold_max)), 'lock accounting')
        rows = [Row(*read(pos+ROWS+i*CPU,CPU)) for i in range(n)]
        require([r.apic for r in rows] == apics(role) and
                not any(raw[(pos+ROWS+n*CPU)*8:(pos+ROWS+MAX_CPUS*CPU)*8]), 'APIC mapping or inactive slot')
        for i,r in enumerate(rows):
            require(r.slot == i and r.generation == 1+r.queued+r.dequeued+r.reserved+r.committed+r.cancelled and
                    r.inbound <= r.queued and r.outbound <= r.dequeued and
                    r.queued-r.dequeued == r.interactive+r.normal and
                    r.reserved-r.committed-r.cancelled == r.open and
                    not (r.pre_timeout or r.send_failed or r.indeterminate), 'queue identities or IPI failure')
        return start,finish,seq,stats,rows

    a,b,seq,s,left = cut(BEFORE)
    c,d,seq2,t,right = cut(AFTER)
    require(ready <= a <= b <= begin < end <= c <= d and seq2 == seq+1 and
            all(u <= v for x,y in zip(s,t) for u,v in zip(x[:14],y[:14])), 'counter regression')
    r = t[TEST_CLASS]
    require(not any(s[TEST_CLASS]) and
            r.attempts == r.acquired == r.released == r.wait_unavailable == r.hold_unavailable == ITEMS,
            'synthetic lock population')
    delta = {}
    for key in CUMULATIVE:
        changes = [getattr(y,key)-getattr(x,key) for x,y in zip(left,right)]
        require(min(changes) >= 0, key+' regression')
        if key in ('queued','dequeued','switched'):
            targets = destinations(role)
            require(all(changes[i] >= targets.count(i) for i in set(targets)), key+' inactive worker')
        delta[key] = sum(changes)
    require(delta['published'] > 0 and
            (n == 1 or w == 1 or (delta['submitted'] > 0 and delta['received'] > 0)), 'missing notices')
    require(n > 1 or delta['submitted'] == delta['received'] == 0, 'IPI to another CPU on UP')
    locks = {name:sum(getattr(y,name)-getattr(x,name) for x,y in zip(s,t))
             for name in ('attempts','acquired','released','contended','try_failed')}
    require(locks['acquired'] > ITEMS, 'missing system locks')
    return dict(source=source, prepare_ns=ready-prepare, run_ns=end-begin,
                snapshots_ns=[b-a,d-c], digest=digest, targets=destinations(role),
                dispatch_ns=describe([j.start-j.posted for j in jobs]),
                acquire_ns=describe([b-a for _,a,b,_ in acquisitions]),
                body_ns=describe([c-b for _,a,b,c in acquisitions]),
                equal_acquire=sum(a == b for _,a,b,_ in acquisitions),
                equal_body=sum(b == c for _,_,b,c in acquisitions),
                contention=r.contended, locks=locks, queues=delta), jobs


def clocks(log, n, source):
    require(re.findall(r'^\[CLOCKSOURCE\] version=3 source=(\d+) epoch=(\d+) cpus=(\d+) ', log, re.M)
            == [(str(source),str(source),str(n))], 'clock selection')
    states = re.findall(r'^\[CLOCKSOURCE_CPU\] version=3 cpu=(\d+) status=(\d+) reason=(\d+) .*? '
                        r'registered=(\d+) points=(\d+) lower=(-?\d+) upper=(-?\d+)$',log,re.M)
    points = re.findall(r'^\[CLOCKSOURCE_POINT\] version=3 cpu=(\d+) index=(\d+) .*? ns0=(\d+) .*? '
                        r'ns1=(\d+) .* valid=(\d+)$',log,re.M)
    require([int(row[0]) for row in states] == list(range(n)), 'clock status rows')
    cursor = rejects = 0
    low, high = -(1<<63), (1<<63)-1
    for row in states:
        cpu,status,reason,registered,count,lo,hi = map(int,row)
        require(1 <= count <= 4 and cursor+count <= len(points), 'point count')
        for k in range(count):
            i,j,a,b,valid = map(int,points[cursor])
            cursor += 1
            require((i,j) == (cpu,k), 'missing clock bracket')
            if status == 3 or k+1 < count:
                require(valid and 0 <= b-a <= 100000, 'unqualified reference')
        if status == 3:
            require((registered,reason,count) == (1,0,4) and lo <= hi, 'KVM reference')
            low, high = max(low,lo), min(high,hi)
        else:
            require(status == 4 and not registered and reason in (6,7,8), 'unexpected clock refusal')
            rejects += 1
    require(cursor == len(points) and (source == 2) == (not rejects and low <= high), 'clock admission')
    return rejects


def verify_targets(audit, generation, ids, roots):
    remote = sent = 0
    for slot,apic in enumerate(ids):
        at = ((generation-1)*len(ids)+slot)*160
        t = struct.unpack_from('<10Q3I4x6Q3I4x',audit,at)
        roots.add(t[5])
        require(t[4] == generation and t[5] and not t[5]%4096 and t[6:10] == (0,0,0,0) and
                t[10:12] == (slot,apic) and t[15:19] == (0,0,0,0) and
                t[19] < len(ids) and t[20] == ids[t[19]], 'wrong CPU or stale generation')
        require(t[12] == t[21] == 1 and 0 < t[0] < t[1] < t[2] < t[3] and
                0 < t[13] < t[14], 'unordered local CPU proof')
        if t[19] != slot:
            remote += 1
            if slot < 32:
                sent |= 1 << slot
    return remote, sent


def check_operation(details, key, base, root, n, proof, sent):
    at = (key-1)*160
    low = (1<<min(n,32))-1
    generation,cr3,first,last,pages,mode,mask,count,table,op = struct.unpack_from('<5QI4xIIQI4x',details,at)
    require((generation,cr3,first,last,pages,mode,mask,count,op) ==
            (key,root,base,base+3*4096,4,1,low,n,1) and table and details[at+152] == 1,
            'request covered the wrong mapping')
    s = struct.unpack_from('<14I3Q',details,at+72)
    require(s == (0,low,low,0,0,sent,0,int(proof[6]),int(proof[5]),n,n,0,0,0,
                  key,int(proof[7]),1), 'inconsistent completion receipt')


def validate_stacks(log, jobs, role, completed, audit):
    n,w,_ = ROLES[role]
    ids = apics(role)
    timings,details = audit
    active = re.findall(r'^\[RAM_MAP\] ACTIVE root=([a-f0-9]{16}) ',log,re.M)
    require(len(active) == 1 and len(details) == completed*160, 'active page tables')
    root = int(active[0],16)
    first = log.find(f'[TASK][CREATE] id={jobs[0].pid} name=scale-job ')
    start = log.rfind('[STACK_GUARD][ALLOC]', 0, first)
    require(0 <= start < first and log.count(' name=scale-job ') == w and
            2*w <= completed <= 8192 and completed*n <= 262144 and len(timings) == completed*n*160,
            'stack origin or request count')
    rows = log[start:].splitlines()
    groups = {tag:[i for i,line in enumerate(rows) if tag in line] for tag in
              ('[STACK_GUARD][ALLOC]', '[STACK_GUARD][RETIRE]', '[REAPER] FREE', ' name=scale-job ')}
    require(all(len(g) == w for g in groups.values()), 'stack population')
    tokens, addresses, pages, requests, roots = set(), set(), set(), set(), set()
    low = f'{(1<<min(n,32))-1:x}'
    prefix = r'slot=(\d+) generation=([1-9]\d*) '
    tail = (r'base=([a-f0-9]{16}) physical=([a-f0-9]{16}) bytes=16384 request=([1-9]\d*) '
            f'requested={low} acknowledged={low} status=COMPLETE')
    proofs = {}
    for ix,line in enumerate(rows):
        if '[STACK_REQUEST]' not in line:
            continue
        match = re.fullmatch(r'\[STACK_REQUEST\]\[(ALLOC|RETIRE)\] '+prefix+
                             rf'request=([1-9]\d*) cpus={n} targets={n} ack={n} missing=0 failed=0 send_failed=0 '
                             r'notifications=(\d+) spins=(\d+) elapsed_ns=(\d+) limit_ns=1000000000 status=0',
                             checked(line))
        require(match and match[4] not in proofs and 0 < int(match[7]) < 10**9,
                'invalid stack CPU completion')
        proofs[match[4]] = (ix,match)

    for idx,j in enumerate(jobs):
        creation = (f'[TASK][CREATE] id={j.pid} name=scale-job flags=0x000000000000000A '
                    'class=NORMAL source=kthread')
        free = [i for i in groups['[REAPER] FREE'] if re.fullmatch(
            rf'\[REAPER\] FREE id={j.pid} generation=[1-9]\d* reason=NORMAL stack_bytes=16384',rows[i])]
        retire = [i for i in groups['[STACK_GUARD][RETIRE]'] if f' task={j.pid} ' in rows[i]]
        pos = groups['[STACK_GUARD][ALLOC]'][idx]
        require(rows.count(creation) == len(free) == len(retire) == 1 and
                pos < rows.index(creation) < free[0] < retire[0], 'task order')
        a = re.fullmatch(r'\[STACK_GUARD\]\[ALLOC\] '+prefix+tail,checked(rows[pos]))
        b = re.fullmatch(r'\[STACK_GUARD\]\[RETIRE\] '+prefix+
                         f'task={j.pid} lifecycle={j.generation} '+tail,checked(rows[retire[0]]))
        require(a and b and a.groups()[:4] == b.groups()[:4] and int(a[5]) < int(b[5]), 'retired wrong stack')
        slot = int(a[1])
        require(4*MAX_CPUS <= slot < 4*MAX_CPUS+1536 and
                int(a[3],16) == 0xffffe00000000000+slot*65536+4096, 'wrong stack slot')
        tokens.add(slot)
        for seen,field in ((addresses,a[3]),(pages,a[4])):
            base = int(field,16)
            require(base > 0 and base%4096 == 0, 'stack alignment')
            seen.update(range(base,base+16384,4096))
        for phase,offset,guard in (('ALLOC',pos,a),('RETIRE',retire[0],b)):
            key = guard[5]
            require(key in proofs and key not in requests and int(key) <= completed, 'unknown stack request')
            requests.add(key)
            ix,proof = proofs[key]
            require(offset < ix and proof.groups()[:3] == (phase,guard[1],guard[2]), 'stack request identity')
            remote, sent = verify_targets(timings,int(key),ids,roots)
            check_operation(details,int(key),int(a[3],16),root,n,proof,sent)
            require(remote == int(proof[5]), 'notification count')
    require(len(tokens) == w and len(pages) == len(addresses) == 4*w and roots == {root} and
            len(proofs) == len(requests) == 2*w, 'stack alias or unrelated completion')
    return dict(acknowledgements=len(requests)*n,
                request_ns=describe([int(m[7]) for ix,m in proofs.values()]))


def console(log, jobs, role, source, count, audit):
    n,w,mib = ROLES[role]
    BOOT['verify_log'](role,log,cpus=n)
    require([s for s in log.splitlines() if '[SCALING]' in s] ==
            [f'[SCALING] PASS cpus={n} workers={w} reason=0'], 'wrong completion')
    ids = list(enumerate(apics(role)))
    for pattern in (r'^\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(?:AP|BSP)$',
                    r'^\[IRQ\]\[CPU_READY\] PASS slot=(\d+) apic=(\d+) timer_us=1000 handoff=1 preempt=1 stage=READY$',
                    r'^\[CPU_TOPOLOGY\]\[CPU\] schema=1 generation=1 slot=(\d+) apic=(\d+) '):
        require(sorted((int(i),int(j)) for i,j in re.findall(pattern,log,re.M)) == ids, 'CPU identity')
    require(log.count(f'[IRQ][CPU_READY_SUMMARY] expected={n} ready={n} failed=0 waiting=0 '
                      'deadline_us=10000000 abort=0') == 1, 'IRQ coverage')
    mem = re.search(r'^\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) pmm_used=(\d+) ',log,re.M)
    require(mem and (mib-16)*MIB <= int(mem[1]) == int(mem[2])+int(mem[3]) <= mib*MIB, 'RAM geometry')
    return dict(pmm_used=int(mem[3]), rejected_clocks=clocks(log,n,source),
                **validate_stacks(log,jobs,role,count,audit))


def usb(records, role):
    expected = [{'execute':'qmp_capabilities'}]
    expected.extend(dict(execute='input-send-event', arguments=dict(events=HOST['qmp_key_events'](k,down)))
                    for k in keys(role) for down in (True,False))
    require(len(records) == 1+2*len(expected) and 'QMP' in records[0]['message'], 'input length')
    last = records[0]['host_monotonic']
    for i,request in enumerate(expected,1):
        sent, reply = records[2*i-1:2*i+1]
        tag = f'input-{i}'
        require(last <= sent['host_monotonic'] <= reply['host_monotonic'] and
                sent['direction'] == 'send' and sent['message'] == dict(request,id=tag) and
                reply['direction'] == 'receive' and reply['message'] == {'id':tag,'return':{}}, 'USB command')
        last = reply['host_monotonic']


def reject(function,*args):
    try:
        function(*args)
    except RuntimeError:
        return 1
    raise RuntimeError('accepted mutation in '+function.__name__)


def controls(raw, role, jobs, log, source, count, audit, records):
    n,w,_ = ROLES[role]
    row = AFTER+ROWS+(n-1)*CPU
    mutations = [(0,0),(1,3),(2,0),(3,0),(4,0),(5,0),(6,0),(7,0),(8,0),(9,0),(10,0),(11,0),(12,0),
                 (13,0),(14,0),(15,1),(16,0),(17,0),(BEFORE+2,0),(AFTER+2,0),(AFTER+4,MASK),
                 (AFTER+META+TEST_CLASS*LOCK,0),(row,MAX_CPUS),(row+1,MASK),(row+2,0),(row+3,0),
                 (row+13,MASK),(row+20,1),(row+21,1),(row+22,1),
                 (EVENTS,0),(EVENTS+1,0),(EVENTS+2,0),(EVENTS+3,0),(SIZE//8-1,0)]
    mutations += [(HEADER+i,MASK) for i in range(JOB)]
    refused = 0
    for pos,value in mutations:
        changed = bytearray(raw)
        struct.pack_into('<Q',changed,pos*8,value)
        refused += reject(analyze,changed,role)
    for field in (1,2):
        changed = bytearray(raw)
        for i in range(ITEMS):
            pos = 8*(EVENTS+4*i+field)
            changed[pos:pos+8] = changed[pos-8:pos]
        refused += reject(analyze,changed,role)
    changed = bytearray(raw)
    for at in (BEFORE,AFTER):
        for i in range(n):
            pos = 8*(at+ROWS+i*CPU+14)
            changed[pos:pos+48] = bytes(48)
    refused += reject(analyze,changed,role)
    for word in ('[SCALING] PASS','[IRQ][CPU_READY] PASS','[CLOCKSOURCE_CPU]', 'timer_us=1000 handoff=1',
                 f'task={jobs[-1].pid} lifecycle=',f'[TASK][CREATE] id={jobs[0].pid} name=scale-job '):
        refused += reject(console,log.replace(word,'',1),jobs,role,source,count,audit)
    key = int(re.findall(r'^\[STACK_REQUEST\]\[RETIRE\] .*? request=(\d+) ',log,re.M)[-1])
    for offset in (32,80,88,144,152):
        changed = bytearray(audit[0])
        struct.pack_into('<I',changed,(key*n-1)*160+offset,0xffffffff)
        refused += reject(console,log,jobs,role,source,count,(changed,audit[1]))
    for offset in (16,92,100):
        changed = bytearray(audit[1])
        changed[(key-1)*160+offset] ^= 1
        refused += reject(console,log,jobs,role,source,count,(audit[0],changed))
    return refused+reject(usb,records[:-2]+records[-4:-2],role)


def replay(folder, role):
    root = folder/role
    pre = json.loads((folder/(role+'.json')).read_text())
    admission(pre,role)
    row = json.loads((root/'guest.json').read_text())
    launch = json.loads((root/'launch.json').read_text())
    command = launch['command']
    sockets,cores,threads,mib = geometry(role)
    smp = f'{sockets*cores},sockets={sockets},cores={cores},threads={threads}'
    require(row['role'] == role and row['qemu_exit'] == 0 and 0 < row['elapsed_seconds'] <= 240 and
            launch['inputs'] == row['inputs'] and sha(root/'launch.json') == row['launch_sha256'] and
            sha(root/'console.log') == row['serial_sha256'] and
            command[:10] == ['qemu-system-x86_64','-machine','q35,accel=kvm,i8042=off','-cpu','host',
                             '-smp',smp,'-m',f'{mib}M','-drive'] and
            command[10].startswith('if=pflash,format=raw,unit=0,readonly=on,file=') and
            command[10].endswith('/OVMF_CODE_4M.fd') and
            command[11:] == ['-drive','if=pflash,format=raw,unit=1,file=vars.fd','-drive','format=raw,file=disk.img',
                             '-display','none','-net','none','-monitor','unix:monitor,server=on,wait=off',
                             '-no-reboot','-no-shutdown','-device','qemu-xhci,id=xhci',
                             '-device','usb-kbd,bus=xhci.0',*channels()], 'guest launch')
    for name in ('kernel.elf','BOOTX64.EFI','disk.img'):
        require(sha(root/name) == row['inputs'][name], 'changed '+name)
    require(row['captures'] and {f.name:sha(f) for f in root.glob('*.bin')} == row['captures'], 'boot readback')
    symbol(root)
    records = [json.loads(x) for x in (root/'events.jsonl').read_text().splitlines()]
    usb(records,role)
    raw = (root/'scaling.raw').read_bytes()
    log = (root/'console.log').read_text(encoding='ascii',errors='replace')
    count, = struct.unpack('<Q',(root/'completed.raw').read_bytes())
    audit = (root/'requests.raw').read_bytes(), (root/'operations.raw').read_bytes()
    metrics,jobs = analyze(raw,role)
    metrics.update(console(log,jobs,role,metrics['source'],count,audit))
    refused = controls(raw,role,jobs,log,metrics['source'],count,audit,records)
    return dict(inputs=row['inputs'],metrics=metrics,refused=refused,admission=pre,
                files={f.name:sha(f) for f in sorted(root.iterdir()) if f.is_file()})


def main():
    p = argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    action = p.add_mutually_exclusive_group(required=True)
    action.add_argument('--output',type=Path)
    action.add_argument('--replay',type=Path)
    p.add_argument('--image',type=Path)
    p.add_argument('--only',choices=ROLES,nargs='+')
    p.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    args = p.parse_args()
    os.umask(0o077)
    if bool(args.output) != bool(args.image) or (args.replay and args.only):
        p.error('use --image with --output, or --replay alone')
    folder = args.replay or args.output
    receipt = folder/'receipt.json'
    sources = {s:sha(HERE/s) for s in SOURCES}
    if args.replay:
        saved = json.loads(receipt.read_text())
        roles = saved['order']
        require(saved['sources'] == sources and roles and all(r in ROLES for r in roles), 'reader or roles')
    else:
        args.firmware = args.firmware.resolve(strict=True)
        roles = args.only or list(ROLES)
        require(len(roles) == len(set(roles)), 'duplicate guest')
        capture(args,roles)
    trials = {}
    for role in roles:
        trials[role] = replay(folder,role)
        require(trials[role]['inputs'] == trials[roles[0]]['inputs'], 'different candidates')
        m = trials[role]['metrics']
        print(role,'source',m['source'],'ns',m['run_ns'],'refusals',trials[role]['refused'],flush=True)
    result = dict(order=roles,complete=roles == list(ROLES),sources=sources,trials=trials)
    if args.replay:
        require(saved == result,'scaling replay changed')
    else:
        receipt.write_text(json.dumps(result,indent=2)+'\n')
    print('PASS_CPU_SCALING' if result['complete'] else 'PARTIAL_CPU_SCALING',sha(receipt))


if __name__ == '__main__':
    main()
