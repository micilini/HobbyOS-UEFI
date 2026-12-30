#!/usr/bin/env python3
"""Exercise current timer/registry records and explicit legacy compatibility."""
import argparse
import base64
import copy
import hashlib
import json
from pathlib import Path
import re
import rcu_guests as registry
import timer_base_records as timers
from numa_verify import require


def capture(directory,command):
    raw=(directory/'qemu-serial.log').read_bytes()
    transcript=raw.decode('ascii')
    topology={int(slot):(int(apic),kind) for slot,apic,kind in re.findall(
        r'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)',transcript)}
    commands=directory/('commands.jsonl' if (directory/'launch.json').exists() else 'framed.jsonl')
    rows=[json.loads(line) for line in commands.read_text().splitlines()]
    found=[row for row in rows if row['payload']==command]
    require(len(found)==1 and found[0]['handler_status']==0,'INTEGRATED_RECORD_HANDLER')
    row=found[0]
    require(0<=row['start_byte_count']<row['end_byte_count']<=len(raw),'INTEGRATED_RECORD_RANGE')
    return raw[row['start_byte_count']:row['end_byte_count']].decode().splitlines(),topology


def retained(directory):
    raw=bytearray()
    for line in (directory/'serial-observations.jsonl').read_text().splitlines():
        row=json.loads(line);data=base64.b64decode(row['bytes_base64'],validate=True)
        require(row['offset']==len(raw) and row['length']==len(data),'RETAINED_SERIAL_RANGE')
        raw.extend(data)
    require(bytes(raw)==(directory/'qemu-serial.log').read_bytes() and
            len(raw)==json.loads((directory/'serial-completion.json').read_text())['bytes'],
            'RETAINED_SERIAL_BYTES')
    return hashlib.sha256(raw).hexdigest()


def run(directory):
    meta=json.loads((directory/'launch.json').read_text())
    require(meta['profile']=='c16-single-4' and not meta['production'] and meta['limit']==2048,
            'INTEGRATED_RECORD_PROFILE')
    body,topology=capture(directory,'taskdiag timer-bases');require(len(topology)==4,'INTEGRATED_RECORD_CPUS')
    role=dict(cpus=4,profile='normal')
    timers.decode(body,topology,role,capacity=2048,owner_bits=16)
    refusals=timers.controls(body,topology,role,capacity=2048,owner_bits=16)
    for capacity,bits,reason in ((32,8,'TIMER_BASE_SUBJECTS'),(2048,8,'TIMER_BASE_LAYOUT'),
                                 (32,16,'TIMER_BASE_LAYOUT')):
        try:timers.decode(body,topology,role,capacity=capacity,owner_bits=bits)
        except ValueError as exc:require(str(exc)==reason,'INTEGRATED_LAYOUT_CAUSE')
        else:raise ValueError('INTEGRATED_LAYOUT_ACCEPTED')
        refusals.append(dict(edit=f'layout={capacity}/{bits}',cause=reason))
    body,topology=capture(directory,'taskdiag registry-contention');rows=registry.decode(body)
    registry.validate('taskdiag registry-contention',rows,topology)
    registry.contention_retirement(body,rows,topology)
    for name,edit in (
        ('legacy-cpu-tag',lambda r:r[0].update(tag='[RCU][C3CPU]')),
        ('legacy-window-tag',lambda r:r[-1].update(tag='[RCU][C3]')),
        ('wrong-slot',lambda r:r[0].update(slot=1)),
        ('wrong-apic',lambda r:r[0].update(apic=2**32)),
        ('wrong-life',lambda r:r[0].update(life=0)),
        ('lost-operation',lambda r:r[0].update(done=0)),
        ('lost-child',lambda r:r[-2].update(child0=0)),
        ('incomplete-population',lambda r:r.pop()),
    ):
        changed=copy.deepcopy(rows);edit(changed)
        try:registry.validate('taskdiag registry-contention',changed,topology)
        except ValueError as exc:refusals.append(dict(edit=name,cause=str(exc)))
        else:raise ValueError('INTEGRATED_REGISTRY_ACCEPTED '+name)
    legacy=[]
    for name in ('emulated-1','uniprocessor-1'):
        old=directory.parent/'timer-reader01'/('legacy-'+name);digest=retained(old)
        body,topology=capture(old,'taskdiag timer-bases');role=dict(cpus=len(topology),profile='normal')
        timers.decode(body,topology,role)
        controls=timers.controls(body,topology,role)
        legacy.append(dict(kind='timers',cpus=len(topology),serial_sha256=digest,controls=controls))
    old=directory.parent/'runtime-naming01/legacy';digest=retained(old)
    body,topology=capture(old,'taskdiag registry-c3');rows=registry.decode(body)
    registry.validate('taskdiag registry-c3',rows,topology)
    registry.c3_retirement(body,rows,topology,False)
    try:registry.validate('taskdiag registry-contention',rows,topology)
    except ValueError as exc:refusals.append(dict(edit='new-command-with-old-records',cause=str(exc)))
    else:raise ValueError('INTEGRATED_REGISTRY_LEGACY_ALIAS')
    legacy.append(dict(kind='registry',cpus=len(topology),serial_sha256=digest))
    return dict(status='PASS_INTEGRATED_RECORD_CONTROLS',refusals=refusals,legacy=legacy,new_guest_boots=0)


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture',type=Path,required=True);parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();args.output.mkdir(parents=True,exist_ok=False)
    result=run(args.capture.resolve())
    (args.output/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(dict(status=result['status'],current_refusals=len(result['refusals']),
                         legacy_captures=len(result['legacy']),new_guest_boots=0)))
