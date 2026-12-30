#!/usr/bin/env python3
"""Retain valid history while selecting the final ordinary binding population."""
import copy
import json
from pathlib import Path
import tempfile
import memory_evidence as E
import per_cpu_evidence as V

SOURCES=('scripts/per-cpu-area.py','scripts/test-ordinary-binding-selection.py')
SERIAL=('\n[LOW_ROOT] ACTIVE root=1000 fixture=1\n'
        '[CPU_LOCAL][BIND] slot=0 apic=0 root=0x1000 selector=16 stride=128 line=64 count=0 if=0 base=0x2000 gdt=0x3000\n'
        '[SMP][CPU] ONLINE slot=0 apic=0 role=BSP\n')

def controls(module=None):
    module=module or V.module('per-cpu-area')
    with tempfile.TemporaryDirectory(prefix='ordinary-binding-selection-') as temporary:
        root=Path(temporary)
        for name,text in (('good',SERIAL),('bad',SERIAL.replace('selector=16','selector=0'))):
            (root/name).mkdir();(root/name/'qemu-serial.log').write_text(text)
        native={'conditions':[]}
        for condition in range(13):
            native['conditions'].append(dict(condition='synthetic-'+str(condition),required=3,valid_consecutive_boots=3,
                attempts=[dict(status='PASS',path='good',vm_id=f'vm-{condition}-{n}',boot_id=f'boot-{condition}-{n}') for n in range(3)]))
        before=E.canonical(native);clean=module.ordinary_bindings(root,native)
        assert clean['ordinary_boots']==39 and clean['historical_valid_boots']==0 and E.canonical(native)==before
        history=[dict(status='PASS',path='good',vm_id='historical-vm-'+str(n),boot_id='historical-boot-'+str(n)) for n in range(2)]
        native['conditions'][0]['attempts']=history+[dict(status='REJECTED')]+native['conditions'][0]['attempts']
        before=E.canonical(native);retained=module.ordinary_bindings(root,native)
        assert retained['ordinary_boots']==39 and retained['historical_valid_boots']==2 and E.canonical(native)==before
        assert [r['vm_id'] for r in retained['historical_valid_bindings']]==[r['vm_id'] for r in history]
        assert not {r['vm_id'] for r in history}&{r['vm_id'] for r in retained['proofs']}
        cases=[]
        for name,reason in (('invalid-historical-binding','LOCAL_BIND_IDENTITY_GEOMETRY'),
            ('incomplete-final-series','LOCAL_ORDINARY_FINAL_SERIES'),('last-attempt-rejected','LOCAL_ORDINARY_FINAL_SERIES'),
            ('duplicate-vm','LOCAL_ORDINARY_BINDING_COVERAGE'),('duplicate-boot','LOCAL_ORDINARY_BINDING_COVERAGE'),
            ('missing-condition','LOCAL_ORDINARY_CONDITION_COVERAGE'),('weakened-repetitions','LOCAL_ORDINARY_FINAL_SERIES')):
            altered=copy.deepcopy(native)
            if name=='invalid-historical-binding':altered['conditions'][0]['attempts'][0]['path']='bad'
            elif name=='incomplete-final-series':altered['conditions'][0]['attempts'].pop()
            elif name=='last-attempt-rejected':altered['conditions'][0]['attempts'].append(dict(status='REJECTED'))
            elif name=='duplicate-vm':altered['conditions'][1]['attempts'][0]['vm_id']=history[0]['vm_id']
            elif name=='duplicate-boot':altered['conditions'][1]['attempts'][0]['boot_id']=history[0]['boot_id']
            elif name=='missing-condition':altered['conditions'].pop()
            else:altered['conditions'][0]['required']=2
            try:module.ordinary_bindings(root,altered)
            except ValueError as error:assert str(error)==reason,(name,str(error))
            else:raise AssertionError('Invalid ordinary binding selection accepted: '+name)
            cases.append(dict(name=name,reason=reason))
    return dict(status='PASS',positive=2,negative_controls=cases,guest_boots=0,
        scope='Actual chronological selector and native GS binding parser with explicitly synthetic chronology/serial fixtures. No candidate, raw boot or journal is changed.')

def run(evidence):
    target=evidence/'ordinary-binding-selection.json'
    if target.exists():return verify(evidence)
    attempt=V.module('memory-observation-gate').run(evidence,'ordinary-binding-selection',['python3','-B',SOURCES[1]])
    output=json.loads((attempt/'stdout.log').read_text())
    E.write(target,dict(schema=1,status='PASS',proof=output,source_sha256={n:E.sha(E.ROOT/n) for n in SOURCES},attempt=attempt.relative_to(evidence).as_posix()))
    return verify(evidence)

def verify(evidence):
    row=json.loads((evidence/'ordinary-binding-selection.json').read_text())
    E.require(row['schema']==1 and row['status']=='PASS' and row['source_sha256']=={n:E.sha(E.ROOT/n) for n in SOURCES},'ORDINARY_BINDING_SELECTION_SOURCE')
    path=evidence/row['attempt'];command=json.loads((path/'command.json').read_text())
    E.require(command['exit_status']==0 and command['stdout_sha256']==E.sha(path/'stdout.log'),'ORDINARY_BINDING_SELECTION_EXECUTION')
    E.require(row['proof']==json.loads((path/'stdout.log').read_text())==controls(),'ORDINARY_BINDING_SELECTION_CAUSAL_REPLAY')
    return row['proof']

if __name__=='__main__':print(json.dumps(controls(),sort_keys=True))
