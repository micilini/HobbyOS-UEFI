#!/usr/bin/env python3
"""Run the original graph C with concurrent destruction and snapshot consumers."""
import json
from pathlib import Path
import subprocess
import memory_evidence as E

EXPECTED='PASS concurrent lifetime: pending=REJECTED held=REJECTED snapshots=COHERENT acquisitions=4000\n'
INPUTS=('scripts/lock-lifetime-host.c','kernel/src/core/lock_graph.c',
        'kernel/src/core/lock_graph.h','kernel/src/smp/cpu_limits.h')


def run(directory):
    directory=Path(directory);directory.mkdir(parents=True,exist_ok=False)
    inputs={p:E.sha(E.ROOT/p) for p in INPUTS};rows=[]
    for role,flags in [('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),
                       ('asan',['-fsanitize=address','-fno-omit-frame-pointer'])]:
        binary=directory/role
        compile=['cc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie',
                 *flags,str(E.ROOT/INPUTS[0]),str(E.ROOT/INPUTS[1]),'-o',str(binary)]
        for operation,argv in [('compile',compile),('execute',[str(binary)])]:
            result=subprocess.run(argv,capture_output=True,text=True,timeout=180)
            path=directory/(role+'-'+operation+'.log');path.write_text(result.stdout+result.stderr)
            rows.append({'role':role,'operation':operation,'argv':argv,'exit':result.returncode,
                         'log':path.name,'sha256':E.sha(path)})
            E.write(directory/(role+'-'+operation+'.json'),rows[-1])
            E.require(result.returncode==0 and (operation!='execute' or result.stdout==EXPECTED),
                      'LOCK_CONCURRENT_LIFETIME_EXECUTION: '+role+' '+operation)
    E.write(directory/'commands.json',rows)
    receipt={'status':'PASS_ACTUAL_C','executions':3,'inputs':inputs,'commands':rows,
             'scope':'Real graph with concurrent pending/held retirement and in-flight snapshots; no guest boot credit.'}
    E.write(directory/'result.json',receipt);return verify(directory)


def verify(directory):
    directory=Path(directory);r=json.loads((directory/'result.json').read_text())
    E.require(r['inputs']=={p:E.sha(E.ROOT/p) for p in INPUTS} and r['executions']==3,
              'LOCK_CONCURRENT_LIFETIME_SOURCE')
    E.require([(row['role'],row['operation']) for row in r['commands']]==
              [(role,operation) for role in ('normal','ubsan','asan') for operation in ('compile','execute')],
              'LOCK_CONCURRENT_LIFETIME_COVERAGE')
    for row in r['commands']:
        path=directory/row['log']
        E.require(row['exit']==0 and E.sha(path)==row['sha256'] and
                  (row['operation']!='execute' or path.read_text()==EXPECTED),
                  'LOCK_CONCURRENT_LIFETIME_REPLAY')
    return r
