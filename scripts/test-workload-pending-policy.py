#!/usr/bin/env python3
"""Arithmetic, inventory and source-binding controls for the explicit policy."""
import argparse
import copy
import json
from pathlib import Path
import shutil
import tempfile
import bare_metal_v2 as V
from workload_pending_policy import qualify


def fixture(late=1, held=0, queues=0, name='task-state', identity=40):
    first = dict(snapshot=dict(sequence=1, collection=1, timing='disabled'), classes=[])
    last = dict(snapshot=dict(sequence=4, collection=3, timing='disabled'), classes=[])
    rows = []
    for i, cls, extra, owned in [(identity, name, late, held), (41, 'cpu-runqueue', queues, 0)]:
        count = 2+owned
        row = dict(collection=2, id=i, acquired=count, released=2, contended=1,
                   waits=count, wait_ns=10*count, wait_peak_ns=10, wait_unavailable=0, wait_invalid=0,
                   holds=2, hold_ns=24, hold_peak_ns=20, hold_unavailable=0, hold_invalid=0)
        end = dict(id=i, name=cls, acquired=count+1+extra, released=3+extra, contended=1,
                   wait_valid=count+extra, wait_total=10*count+extra*5, wait_max=10,
                   wait_unavailable=1, wait_invalid=0, hold_valid=2, hold_max=20,
                   hold_unavailable=1+extra, hold_invalid=0)
        start = {k:0 for k in end}; start.update(id=i, name=cls)
        first['classes'].append(start); last['classes'].append(end); rows.append(row)
    return first, last, rows


def window(case, bound=768):
    first, last, rows = copy.deepcopy(case)
    lines = ['[WINDOW][TIMING] collection=2 source=4 divisor=1 unit=ns validation=continuous']
    lines += ['[WINDOW][LOCK] '+' '.join(f'{k}={v}' for k,v in r.items()) for r in rows]
    return V.window(lines, 1, 4, first, last, [], task_state_bound=bound)


def run(bundle, output):
    output.mkdir(parents=True, exist_ok=False)
    refusals = []
    def refuses(label, fn, reason):
        try: fn()
        except ValueError as e:
            assert reason in str(e), (label,str(e),reason)
            refusals.append(dict(case=label, reason=str(e)))
        else: raise AssertionError('accepted '+label)
    exact = window(fixture(0))
    observed = window(fixture())
    assert observed.pop('outside_waits') == [dict(id=40,name='task-state',samples=1,wait_ns=5)]
    assert observed == exact
    assert window(fixture(23))['outside_waits'][0]['samples'] == 23
    assert window(fixture(23, held=745))['outside_waits'][0]['samples'] == 23
    refuses('legacy still refuses task-state', lambda:window(fixture(),0), 'available instances')
    refuses('wrong class ID', lambda:window(fixture(identity=39)), 'class identity')
    refuses('unqualified class', lambda:window(fixture(name='semaphore')), 'available instances')
    refuses('CPU publisher boundary', lambda:window(fixture(24)), 'CPU count')
    refuses('cross-class publishers', lambda:window(fixture(23,queues=1)), 'CPU count')
    refuses('task-state capacity', lambda:window(fixture(23,held=746)), 'available instances')
    refuses('arbitrary bound', lambda:window(fixture(),769), 'bound policy')
    mutations = [('late-valid-hold','hold_valid',3,'duration count'),
        ('invalid-wait','wait_invalid',1,'duration count'),
        ('invalid-hold','hold_invalid',1,'duration count'),
        ('lost-wait','wait_valid',1,'outside window population'),
        ('no-valid-extra','wait_valid',2,'outside window population'),
        ('wrong-unavailable','wait_unavailable',2,'outside window population'),
        ('wrong-release','released',5,'outside window population'),
        ('wrong-contention','contended',5,'outside window population'),
        ('lost-duration','wait_total',19,'wait sum'),
        ('excess-duration','wait_total',31,'wait sum'),
        ('unexplained-maximum','wait_max',11,'wait sum'),
        ('changed-hold-maximum','hold_max',21,'hold peak')]
    for label, field, value, reason in mutations:
        case = fixture(); case[1]['classes'][0][field] = value
        refuses(label,lambda case=case:window(case),reason)
    zero = fixture(); zero[1]['classes'][0]['wait_total']=20
    assert window(zero)['outside_waits'][0]['wait_ns']==0
    qualification=[]
    for role, rel, sid in [('current','current','2f8250f144642c1a'),
        ('prebalance','references/c9ad7dbb','eb230ce3b76bfce2'),
        ('postbalance','references/3e7f87cf','cb70096e2ef0a5a0')]:
        q=qualify(bundle/rel/'source',sid);qualification.append(dict(role=role,**q))
    source=bundle/'current/source';sid='2f8250f144642c1a'
    refuses('wrong source ID',lambda:qualify(source,'eb230ce3b76bfce2'),'SOURCE_IDENTITY')
    refuses('unknown source',lambda:qualify(source,'0'*16),'SOURCE_OR_POPULATION')
    refuses('wrong CPU count',lambda:qualify(source,sid,23),'SOURCE_OR_POPULATION')
    with tempfile.TemporaryDirectory(prefix='hobbyos-pending-policy-') as d:
        copied=Path(d)/'source';copied.mkdir()
        for directory in ('kernel','shared','bootloader'):
            for p in (source/directory).rglob('*'):
                if p.suffix in ('.c','.h','.S','.ld') and p.is_file():
                    target=copied/p.relative_to(source);target.parent.mkdir(parents=True,exist_ok=True)
                    shutil.copyfile(p,target)
        for name in ('makefile','scripts/serial-build-id.py'):
            target=copied/name;target.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(source/name,target)
        assert qualify(copied,sid)==qualify(source,sid)
        graph=copied/'kernel/src/core/lock_graph.c'; original=graph.read_bytes()
        graph.write_bytes(original+b'\n/* changed source */\n')
        refuses('changed source bytes',lambda:qualify(copied,sid),'SOURCE_IDENTITY')
        graph.write_bytes(original)
        extra=copied/'kernel/undeclared.c';extra.write_text('int changed;\n')
        refuses('extra source',lambda:qualify(copied,sid),'SOURCE_IDENTITY');extra.unlink()
        graph.unlink()
        refuses('missing source',lambda:qualify(copied,sid),'SOURCE_IDENTITY')
        graph.symlink_to(source/'kernel/src/core/lock_graph.c')
        refuses('symlink source',lambda:qualify(copied,sid),'SOURCE_SYMLINK')
    (output/'receipt.json').write_text(json.dumps(dict(status='PASS_PENDING_POLICY_AND_REFUSALS',
        qualification=qualification,refusals=refusals,
        original_inner_measurements_preserved=True,legacy_task_state_refusal_preserved=True),indent=2)+'\n')
    print('PASS pending policy',len(refusals),'refusals')


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bundle',required=True,type=Path);p.add_argument('--output',required=True,type=Path)
    a=p.parse_args();run(a.bundle.resolve(),a.output.resolve())
