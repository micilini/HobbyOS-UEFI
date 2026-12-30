#!/usr/bin/env python3
"""Actual C byte export and independent compiled-layout rejection controls."""
import json
from pathlib import Path
import subprocess
import memory_evidence as E
import cpu_topology_readback as R

MODES={'normal':[], 'ubsan':['-fsanitize=undefined','-fno-sanitize-recover=all'],
       'asan':['-fsanitize=address','-fno-omit-frame-pointer']}
SOURCES=('scripts/cpu-topology-readback-host.c','scripts/cpu-topology-boot-host.c',
         'scripts/cpu-topology-readback-layout.c','scripts/cpu-topology-readback-fixtures.py',
         'scripts/cpu_topology_readback.py','scripts/cpu_topology_evidence.py')
KERNEL=('kernel/src/smp/cpu_topology.c','kernel/src/smp/cpu_topology_decode.c',
        'kernel/src/smp/cpu_topology_report.c','kernel/src/smp/cpu_topology_boot.c',
        'kernel/src/smp/cpu_topology_internal.h','kernel/src/smp/cpu_topology.h',
        'kernel/src/smp/smp_topology.h','kernel/src/smp/smp_boot.h','kernel/src/smp/cpu_limits.h',
        'kernel/src/shell/commands/cmd_cpu.c')


def changes(facts):
    raw=facts['store']['raw'][0]; decoded=facts['store']['decoded'][0]
    cpu=decoded+facts['decoded']['cpu'][0]
    return [
        ('unpublished','g_cpu_topology',facts['store']['published'][0],0,'TOPOLOGY_READBACK_PUBLICATION'),
        ('missing-participant','g_cpu_topology',facts['store']['local_state'][0]+4,0,'TOPOLOGY_READBACK_PARTICIPANTS'),
        ('generation-mismatch','g_cpu_topology',raw+facts['raw']['generation'][0],2,'TOPOLOGY_READBACK_RAW_GENERATION'),
        ('madt-identity','g_cpus',facts['madt']['apic_id'][0],99,'TOPOLOGY_READBACK_RAW_IDENTITY'),
        ('offline-cpu','g_cpus',facts['madt']['state'][0],0,'TOPOLOGY_READBACK_ONLINE_STATE'),
        ('invalid-slot','g_cpus',facts['madt']['slot'][0],1,'TOPOLOGY_READBACK_DENSE_SLOT'),
        ('fabricated-core-key','g_cpu_topology',cpu+facts['cpu']['core_key'][0],0,'TOPOLOGY_RECOMPUTED_CPUS'),
        ('lost-sibling','g_cpu_topology',cpu+facts['cpu']['domains'][0],1,'TOPOLOGY_RECOMPUTED_DOMAINS'),
    ]


def controls(facts,data):
    for name,symbol,offset,value,reason in changes(facts):
        changed=dict(data);blob=bytearray(changed[symbol]);blob[offset:offset+4]=value.to_bytes(4,'little');changed[symbol]=bytes(blob)
        try:R.decode(facts,changed)
        except ValueError as error:E.require(str(error)==reason,'TOPOLOGY_BYTE_CONTROL_CAUSE: '+name+': '+str(error))
        else:raise ValueError('TOPOLOGY_BYTE_CONTROL_ACCEPTED: '+name)
    return [dict(name=name,symbol=symbol,offset=offset,value=value,reason=reason)
            for name,symbol,offset,value,reason in changes(facts)]


def run(evidence):
    directory=Path(evidence)/'topology-byte-fixtures'
    if directory.exists():return verify(evidence)
    directory.mkdir();facts=R.layout();commands=[];rows=[]
    def execute(name,argv):
        result=subprocess.run(argv,cwd=E.ROOT,capture_output=True,timeout=120)
        (directory/(name+'.stdout')).write_bytes(result.stdout);(directory/(name+'.stderr')).write_bytes(result.stderr)
        commands.append(dict(name=name,argv=argv,exit_status=result.returncode,
            stdout_sha256=E.sha(directory/(name+'.stdout')),stderr_sha256=E.sha(directory/(name+'.stderr'))))
        (directory/'commands.json').write_text(json.dumps(commands,indent=2)+'\n')
        E.require(result.returncode==0,'TOPOLOGY_BYTE_HOST_EXECUTION: '+name)
    for mode,flags in MODES.items():
        target=directory/mode;target.mkdir();binary=target/'host'
        execute(mode+'-compile',['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-pthread','-no-pie',
            '-DHOBBYOS_SELFTEST=0',*flags,'scripts/cpu-topology-readback-host.c',
            'kernel/src/smp/cpu_topology.c','kernel/src/smp/cpu_topology_decode.c',
            'kernel/src/smp/cpu_topology_report.c','-o',str(binary)])
        execute(mode+'-execute',[str(binary),str(target)])
        data={symbol:(target/(symbol+'.bin')).read_bytes() for symbol in R.sizes(facts)}
        proof=R.decode(facts,data);negative=controls(facts,data)
        rows.append(dict(mode=mode,binary_sha256=E.sha(binary),files={symbol:E.sha(target/(symbol+'.bin'))
            for symbol in data},proof=proof,negative_controls=negative))
    E.write(directory/'result.json',dict(schema=1,status='PASS',layout=facts,rows=rows,
        sources={p:E.sha(E.ROOT/p) for p in SOURCES+KERNEL},new_guest_boots=0))
    return verify(evidence)


def verify(evidence):
    directory=Path(evidence)/'topology-byte-fixtures';result=json.loads((directory/'result.json').read_text())
    E.require(result['status']=='PASS' and result['sources']=={p:E.sha(E.ROOT/p) for p in SOURCES+KERNEL},
              'TOPOLOGY_BYTE_HOST_SOURCE')
    facts=R.layout();E.require(facts==result['layout'],'TOPOLOGY_BYTE_COMPILED_LAYOUT')
    E.require([r['mode'] for r in result['rows']]==list(MODES),'TOPOLOGY_BYTE_HOST_MODES')
    commands=json.loads((directory/'commands.json').read_text())
    E.require([r['name'] for r in commands]==[m+s for m in MODES for s in ('-compile','-execute')],
              'TOPOLOGY_BYTE_HOST_COMMANDS')
    for command in commands:
        E.require(command['exit_status']==0 and all(E.sha(directory/(command['name']+'.'+kind))==command[kind+'_sha256']
            for kind in ('stdout','stderr')),'TOPOLOGY_BYTE_HOST_COMMAND_BYTES')
        if command['name'].endswith('-execute'):
            E.require('CPU_TOPOLOGY_READBACK_HOST PASS actual-published-storage=1' in
                      (directory/(command['name']+'.stdout')).read_text(),'TOPOLOGY_BYTE_HOST_MARKER')
    for row in result['rows']:
        target=directory/row['mode'];E.require(E.sha(target/'host')==row['binary_sha256'],'TOPOLOGY_BYTE_HOST_BINARY')
        E.require(set(row['files'])==set(R.sizes(facts)),'TOPOLOGY_BYTE_HOST_CAPTURE_SET')
        data={symbol:(target/(symbol+'.bin')).read_bytes() for symbol in R.sizes(facts)}
        E.require(all(E.sha(target/(symbol+'.bin'))==row['files'][symbol] for symbol in data),'TOPOLOGY_BYTE_HOST_CAPTURE_HASH')
        E.require(R.decode(facts,data)==row['proof'] and controls(facts,data)==row['negative_controls'],
                  'TOPOLOGY_BYTE_HOST_RECONSTRUCTION')
    return dict(status='PASS',positive_c_executions=3,byte_oracle_negatives=24,new_guest_boots=0)
