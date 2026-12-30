"""One-to-one placement for a paused QEMU IRQ diagnostic. No guest timing credit."""
import hashlib
import json
import os
from pathlib import Path
import re
import time
import uuid

MARKS = ('ready', '[PHYSICAL_LATENCY][BEGIN]', '[IRQ_LATENCY][GROWTH]',
         '[IRQ_LATENCY][MAPPING]', '[IRQ_LATENCY][STRESS]', '[IRQ_LATENCY][SNAPSHOT_READY]',
         '[IRQ_LATENCY][SERVICE]', '[SERIAL_PROOF][BEGIN]', '[PHYSICAL_LATENCY][END]')
METHOD = 'qemu-linux-thread-placement-v1'


def require(test, why):
    if not test:
        raise ValueError(why)


def cpu_list(text):
    cpus = set()
    for piece in text.strip().split(','):
        bounds = piece.split('-')
        require(1 <= len(bounds) <= 2 and all(x.isdecimal() for x in bounds), 'CPU syntax')
        lo, hi = int(bounds[0]), int(bounds[-1])
        require(lo <= hi < 65536, 'CPU range')
        for i in range(lo, hi + 1):
            require(i not in cpus, 'duplicate CPU')
            cpus.add(i)
    return sorted(cpus)


def plan(topology, n):
    """Use only complete sibling groups. Never infer a pair from neighboring IDs."""
    rows = topology['cpus']
    by_id = {r['cpu']: r for r in rows}
    require(len(rows) == len(by_id) and sorted(by_id) == topology['allowed'], 'CPU inventory')
    require(n in (4, 24) and len(rows) >= n, 'population')
    groups = {}
    for cpu, row in by_id.items():
        ids = tuple(row['siblings'])
        require(1 <= len(ids) <= 2 and cpu in ids and sorted(set(ids)) == list(ids),
                'SMT membership')
        require(all(i in by_id and tuple(by_id[i]['siblings']) == ids for i in ids),
                'asymmetric SMT domain')
        core = row['package'], row['core']
        require(min(cpu, *core) >= 0 and groups.setdefault(core, ids) == ids, 'core alias')
    pairs = sorted(g for g in groups.values() if len(g) == 2)
    single = sorted(g[0] for g in groups.values() if len(g) == 1)
    order = [i for g in pairs for i in g] + single
    require(sorted(order) == sorted(by_id), 'duplicate physical processor')
    if n == 24:
        require(len(pairs) == len(single) == 8 and len({k[0] for k in groups}) == 1,
                'expected eight SMT and eight single-threaded cores')
    else:
        require(len(pairs) >= 2, 'two complete physical pairs required')
    return order[:n]


def topology():
    allowed = sorted(os.sched_getaffinity(0))
    rows = []
    for i in allowed:
        path = Path('/sys/devices/system/cpu') / f'cpu{i}' / 'topology'
        rows.append(dict(cpu=i, siblings=cpu_list((path/'thread_siblings_list').read_text()),
                         package=int((path/'physical_package_id').read_text()),
                         core=int((path/'core_id').read_text())))
    return dict(allowed=allowed, cpus=rows)


def threads(reply, n):
    items = re.findall(r'CPU #(\d+):\s+thread_id=(\d+)\b', reply)
    tids = {int(a): int(b) for a, b in items}
    require(len(items) == n and set(tids) == set(range(n)) and len(set(tids.values())) == n
            and min(tids.values()) > 0, 'incomplete or duplicate HMP thread map')
    return [tids[i] for i in range(n)]


def task(pid, tid):
    path = Path('/proc')/str(pid)/'task'/str(tid)
    require(path.stat().st_uid == os.getuid(), 'foreign task')
    fields = (path/'stat').read_text().rsplit(')', 1)[1].split()
    migrations = re.findall(r'^se\.nr_migrations\s*:\s*(\d+)\s*$', (path/'sched').read_text(), re.M)
    require(len(migrations) <= 1, 'migration counter format')
    return dict(tid=tid, start=int(fields[19]), last=int(fields[36]),
                mask=sorted(os.sched_getaffinity(tid)),
                migrations=int(migrations[0]) if migrations else None)


def check_launch(argv, vm_id, n):
    require(str(uuid.UUID(vm_id)) == vm_id, 'VM UUID')
    smp = f'{n},sockets=2,cores={n//4},threads=2'
    for key, value in [('-uuid', vm_id), ('-accel', 'kvm'), ('-machine', 'q35'),
                       ('-net', 'none'), ('-cpu', 'host,migratable=off,+invtsc,-kvmclock'),
                       ('-m', '2G'), ('-smp', smp)]:
        require(argv.count(key) == 1 and argv[argv.index(key)+1] == value, key)
    require(argv.count('-S') == 1, 'launch must be paused')


class Placement:
    def __init__(self, vm, out, n, vm_id, hmp):
        self.vm, self.out, self.n = vm, out, n
        self.pid = int((vm/'qemu.pid').read_text())
        self.proc = Path('/proc')/str(self.pid)
        self.cmd = (out/'cmdline.bin').read_bytes()
        argv = self.cmd.decode().rstrip('\0').split('\0')
        check_launch(argv, vm_id, n)
        require(argv[argv.index('-pidfile')+1] == str(vm/'qemu.pid')
                and argv[argv.index('-monitor')+1] == f'unix:{vm}/hmp.sock,server=on,wait=off',
                'wrong VM directory')
        require(os.getuid() != 0 and self.proc.stat().st_uid == os.getuid(), 'QEMU owner')
        self.topo = topology()
        self.cpus = plan(self.topo, n)
        self.hmp = hmp
        status = hmp('info status')
        require('VM status: paused (prelaunch)' in status, 'VM already started')
        reply = hmp('info cpus')
        self.tids = threads(reply, n)
        require(self.pid not in self.tids, 'QEMU main thread')
        self.identity()
        before = [task(self.pid, t) for t in self.tids]
        self.starts = [b['start'] for b in before]
        require(all(b['mask'] == self.topo['allowed'] for b in before), 'initial affinity')
        self.record('prelaunch', method=METHOD, n=n, vm_id=vm_id, status=status,
                    reply=reply, topology=self.topo, tasks=before, cpus=self.cpus,
                    cmdline_sha256=hashlib.sha256(self.cmd).hexdigest())
        # Only threads of this invocation, while firmware is still stopped.
        for t, cpu, start in zip(self.tids, self.cpus, self.starts):
            self.identity()
            require(task(self.pid, t)['start'] == start, 'vCPU identity changed')
            os.sched_setaffinity(t, {cpu})
        self.sample('bound')
        require('VM status: paused (prelaunch)' in hmp('info status'), 'late placement')
        hmp('cont')

    def identity(self):
        require(self.cmd == (self.proc/'cmdline').read_bytes()
                and self.pid == int((self.vm/'qemu.pid').read_text()), 'process changed')

    def record(self, mark, **fields):
        mode = 'x' if mark == 'prelaunch' else 'a'
        with (self.out/'placement.jsonl').open(mode) as f:
            print(json.dumps(dict(mark=mark, pid=self.pid, at=time.monotonic_ns(), **fields)), file=f)

    def sample(self, mark):
        self.identity()
        rows = [task(self.pid, t) for t in self.tids]
        self.record(mark, tasks=rows)
        require([r['start'] for r in rows] == self.starts and
                [r['mask'] for r in rows] == [[c] for c in self.cpus], 'changed affinity')
        if mark == MARKS[-1]:
            self.record('closed', reply=self.hmp('info cpus'), topology=topology())


def verify_records(series, cmd, n, sched, query):
    """Check markers against a separate scheduler log and HMP query from the frozen guest."""
    require([s['mark'] for s in series] == ['prelaunch', 'bound', *MARKS, 'closed'],
            'placement ledger')
    first, last = series[0], series[-1]
    require(first['method'] == METHOD and first['n'] == n and
            'VM status: paused (prelaunch)' in first['status'], 'prelaunch')
    check_launch(cmd.decode().rstrip('\0').split('\0'), first['vm_id'], n)
    require(hashlib.sha256(cmd).hexdigest() == first['cmdline_sha256'], 'launch changed')
    topo = first['topology']
    cpus = plan(topo, n)
    require(cpus == first['cpus'] and topo == last['topology'], 'topology changed')
    tids = threads(first['reply'], n)
    pid = first['pid']
    require(pid > 0 and pid not in tids and pid == query['pid'] and
            tids == threads(last['reply'], n) == threads(query['reply'], n), 'HMP identity')
    require(all(a['at'] < b['at'] and a['pid'] == b['pid'] for a, b in zip(series, series[1:])),
            'placement order')
    require([s['label'] for s in sched] == list(MARKS[1:]), 'scheduler marks')
    for i, s in enumerate(sched):
        require(s['pid'] == pid and s['allowed'] == topo['allowed']
                and series[i+2]['at'] < s['t0'] <= s['t1'] <= series[i+3]['at']
                and not s.get('error'), 'scheduler identity')
        seen = [row['tid'] for row in s['threads']]
        require(all(seen.count(tid) == 1 for tid in tids), 'scheduler coverage')
    require(sched[5]['t0'] <= query['t0'] <= query['t1'] < sched[-1]['t0'], 'frozen query')
    starts = [t['start'] for t in first['tasks']]
    require(all(x > 0 for x in starts), 'thread birth')
    for i, s in enumerate(series[:-1]):
        tasks = s['tasks']
        require([t['tid'] for t in tasks] == tids and [t['start'] for t in tasks] == starts,
                'vCPU lifetime')
        for cpu, t in zip(cpus, tasks):
            require(t['mask'] == ([cpu] if i else topo['allowed']), 'vCPU affinity')
            if i >= 2:
                require(t['last'] == cpu, 'vCPU execution location')
    migrations = [t['migrations'] for t in series[2]['tasks']]
    require(all(v is None or v >= 0 for v in migrations), 'migration counter')
    for s in series[3:-1]:
        require([t['migrations'] for t in s['tasks']] == migrations, 'migration between markers')
    groups = {row['cpu']: row['siblings'] for row in topo['cpus']}
    return dict(method=METHOD, vm_id=first['vm_id'], pid=pid, marks=len(MARKS),
                timing_acceptance=False, cpus=[
                    dict(vcpu=i, host_cpu=c, tid=tids[i], start=starts[i],
                         paired_on_host=cpus[i ^ 1] in groups[c],
                         migrations=0 if migrations[i] is not None else None)
                    for i, c in enumerate(cpus)])


def verify(folder, n):
    def read_rows(name):
        return [json.loads(line) for line in (folder/name).read_text().splitlines()]
    require('START_PAUSED=1' in (folder/'launch.env').read_text().splitlines(), 'start role')
    return verify_records(read_rows('placement.jsonl'), (folder/'cmdline.bin').read_bytes(), n,
                          read_rows('schedstat.jsonl'), json.loads((folder/'info-cpus.json').read_text()))
