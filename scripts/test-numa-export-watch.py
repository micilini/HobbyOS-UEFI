#!/usr/bin/env python3
"""Check the explicit wide-export budget, real process cleanup and refusal rules."""
import argparse
import copy
import json
import os
from pathlib import Path
import sys
import numa_export_watch as watch
from numa_verify import require

def run(out):
    out.mkdir(parents=True,exist_ok=False);refusals=[]
    def reject(name,call,cause):
        try:call()
        except ValueError as exc:require(str(exc)==cause,'WATCH_CONTROL_CAUSE '+name+': '+str(exc))
        else:raise ValueError('WATCH_CONTROL_ACCEPTED '+name)
        refusals.append(dict(name=name,cause=cause))
    legacy=dict(profile='c16-wide-129',production=False,cpus=129)
    selected=dict(legacy,topology_export_profile=watch.PROFILE)
    require(watch.command_seconds(legacy,'cpu topology')==180 and
            watch.command_seconds(selected,'cpu topology')==900 and
            all(watch.command_seconds(selected,p)==180 for p in ('mem','tlbtest capacity','irq boot','cpu')),'WATCH_POLICY')
    for name,patch,cause in [('unknown',dict(topology_export_profile='other'),'INTEGRATION_EXPORT_PROFILE'),
                             ('production',dict(production=True),'INTEGRATION_EXPORT_ROLE'),
                             ('other-role',dict(profile='c16-wide-65'),'INTEGRATION_EXPORT_ROLE'),
                             ('other-count',dict(cpus=65),'INTEGRATION_EXPORT_ROLE')]:
        reject(name,lambda patch=patch:watch.command_seconds(dict(selected,**patch),'cpu topology'),cause)
    rows=[dict(ns=10**9,bytes=10),dict(ns=2*10**9,bytes=20),dict(ns=3*10**9,bytes=30)]
    def verify(data):watch.verify_samples(data,10**9,data[-1]['ns'],10,900,15,4*1024**2,10**9)
    verify(rows)
    for name,index,patch,cause in [
        ('no-clock-progress',1,dict(ns=10**9),'EXPORT_OBSERVATION_ORDER'),
        ('shrinking-file',1,dict(bytes=9),'EXPORT_OBSERVATION_ORDER'),
        ('byte-overflow',1,dict(bytes=4*1024**2+11),'EXPORT_OBSERVATION_ORDER'),
        ('total-time',2,dict(ns=901*10**9),'EXPORT_TOTAL_DEADLINE'),
        ('stalled-stream',2,dict(ns=17*10**9),'EXPORT_STALLED')]:
        damaged=copy.deepcopy(rows);damaged[index].update(patch)
        reject(name,lambda d=damaged:verify(d),cause)
    process_cases=[
        ('flow',"import pathlib,sys,time\np=pathlib.Path(sys.argv[1])\nfor i in range(5):\n with p.open('ab') as f:f.write(b'x')\n time.sleep(.02)\n",None),
        ('stall',"import time\ntime.sleep(2)\n",'EXPORT_STALLED'),
        ('overflow',"import pathlib,sys\npathlib.Path(sys.argv[1]).write_bytes(b'x'*40)\n",'EXPORT_BYTE_LIMIT'),
        ('observer-failure',"import pathlib,sys\npathlib.Path(sys.argv[1]).write_bytes(b'x')\nsys.exit(7)\n",'EXPORT_OBSERVER_FAILURE'),
    ]
    for name,code,cause in process_cases:
        folder=out/name;folder.mkdir();serial=folder/'serial';serial.write_bytes(b'')
        script=folder/'producer.py';script.write_text(code)
        with (folder/'observer.log').open('xb') as log:
            call=lambda:watch.run([sys.executable,'-B',str(script),str(serial)],os.environ.copy(),log,serial,
                folder/'watch',seconds=1,stall_seconds=.3,max_bytes=32,poll_seconds=.02)
            if cause:reject('process-'+name,call,cause)
            else:call()
        result=json.loads((folder/'watch/result.json').read_text())
        require(result['owned_observer_stopped'] and result['status']==('FAIL' if cause else 'PASS'),'WATCH_PROCESS_CLOSURE')
    result=dict(status='PASS_EXPORT_WATCH_CONTROLS',refusals=refusals,real_processes=4,
                legacy_seconds=180,wide_topology_seconds=900,guest_boots=0)
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(dict(status=result['status'],refusals=len(refusals),real_processes=4)))

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--output',type=Path,required=True)
    run(parser.parse_args().output.resolve())
