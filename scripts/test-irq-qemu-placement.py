#!/usr/bin/env python3
"""Offline tests for the diagnostic host placement reader. No host affinity changes."""
from copy import deepcopy
from pathlib import Path
import hashlib
import json
import sys
import irq_qemu_placement as place


def fixture():
    # Deliberately separate sibling numbers and place the single-threaded cores first.
    groups = [[i] for i in range(8)] + [[8+i, 16+i] for i in range(8)]
    rows = [dict(cpu=cpu, siblings=group, core=core, package=0)
            for core, group in enumerate(groups) for cpu in group]
    topo = dict(cpus=rows, allowed=list(range(24)))
    order = [i for group in groups[8:] + groups[:8] for i in group]
    uid = 'c4b3560f-215c-474d-88df-a5945df00b71'
    args = ('qemu-system-x86_64 -uuid '+uid+' -S -accel kvm -cpu host,migratable=off,+invtsc,-kvmclock '
            '-machine q35 -net none -m 2G -smp 24,sockets=2,cores=6,threads=2')
    cmd = ('\0'.join(args.split())+'\0').encode()
    reply = ''.join(f'CPU #{i}: thread_id={100+i} model=host\r\n' for i in range(24))
    initial = dict(method=place.METHOD, mark='prelaunch', n=24, pid=98, at=1, status='VM status: paused (prelaunch)',
                   vm_id=uid, topology=topo, cpus=order, reply=reply, cmdline_sha256=hashlib.sha256(cmd).hexdigest(),
                   tasks=[dict(tid=100+i, start=12, mask=topo['allowed'][:], last=2, migrations=1) for i in range(24)])
    series = [initial]
    sched = []
    for j, mark in enumerate(('bound', *place.MARKS)):
        t = 100*(j+1)
        if j >= 2:
            sched.append(dict(pid=98, label=mark, t0=t-50, t1=t-10, allowed=topo['allowed'],
                              threads=[dict(tid=100+i) for i in range(24)]))
        series.append(dict(pid=98, at=t, mark=mark,
                           tasks=[dict(tid=100+i, start=12, mask=[cpu], last=cpu, migrations=2)
                                  for i, cpu in enumerate(order)]))
    series.append(dict(pid=98, at=1100, mark='closed', reply=reply, topology=deepcopy(topo)))
    return series, cmd, 24, sched, dict(pid=98, reply=reply, t0=810, t1=820)


def test(records):
    series, cmd, n, sched, query = records
    good = place.verify_records(*records)
    assert len(good['cpus']) == n and good['timing_acceptance'] is False
    assert sum(r['paired_on_host'] for r in good['cpus']) == (16 if n == 24 else 4)
    assert all(r['migrations'] in (0, None) for r in good['cpus'])
    refused = []
    for label, path, value in [
        ('missing prelaunch', (0, 0, 'status'), 'running'),
        ('different UUID', (0, 0, 'vm_id'), '00e29d62-ef05-4cc6-89d3-9dd82990e345'),
        ('different process', (0, 2, 'pid'), 999999),
        ('missing thread', (0, 0, 'reply'), ''),
        ('duplicate HMP row', (0, -1, 'reply'), series[-1]['reply'] * 2),
        ('map changed', (0, 0, 'cpus'), list(reversed(series[0]['cpus']))),
        ('reused TID', (0, 4, 'tasks', 1, 'start'), 0),
        ('wrong CPU', (0, 3, 'tasks', 0, 'last'), -1),
        ('mask changed', (0, 4, 'tasks', 1, 'mask'), [0, 1]),
        ('migration', (0, 5, 'tasks', 1, 'migrations'), 99999),
        ('missing mark', (0, 4, 'mark'), 'unknown'),
        ('wrong order', (0, 5, 'at'), 0),
        ('topology changed', (0, -1, 'topology', 'cpus', 0, 'core'), 99999),
        ('inconsistent pair', (0, 0, 'topology', 'cpus', 0, 'siblings'), [99999]),
        ('missing schedstat', (3, 1, 'threads'), []),
        ('other QEMU', (4, 'pid'), -1),
        ('out of range query', (4, 't0'), -1),
        ('no launch pause', (1,), cmd.replace(b'\0-S\0', b'\0')),
    ]:
        case = list(deepcopy(records))
        obj = case
        for key in path[:-1]:
            obj = obj[key]
        obj[path[-1]] = value
        try:
            place.verify_records(*case)
        except ValueError:
            refused.append(label)
        else:
            raise AssertionError(label)
    print('PASS', n, 'placement checks and', len(refused), 'refusals')


if __name__ == '__main__':
    if not __debug__:
        raise RuntimeError('assertions required')
    assert place.cpu_list('1,3-5,9') == [1, 3, 4, 5, 9]
    test(fixture())
    if len(sys.argv) == 2:
        d = Path(sys.argv[1])
        live = [json.loads(x) for x in (d/'placement.jsonl').read_text().splitlines()]
        schedule = [json.loads(x) for x in (d/'schedstat.jsonl').read_text().splitlines()]
        test((live, (d/'cmdline.bin').read_bytes(), live[0]['n'], schedule,
              json.loads((d/'info-cpus.json').read_text())))
