"""Actual control-readback consumer and CPU identity compatibility controls."""
import ast
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import memory_evidence as E
import per_cpu_evidence as V

BASE='0797bbbf1232528d6265d37a1150e81ede463afe'
SOURCE='scripts/verify-cpu-control-state.py'
FILES=('capture-config.json','control-readback.json','vm-identity.jsonl',
       'page-readback.stdout.log','control-threads.log')


def read(path):return json.loads(path.read_text())


def proof(evidence):
    evidence=Path(evidence)
    captures=sorted(evidence.glob('diagnostics/q35-kvm-smp4-readback-*/result.json'))
    E.require(len(captures)==1,'CONTROL_IDENTITY_CAPTURE_AMBIGUOUS')
    directory=captures[0].parent;result=read(captures[0])
    E.require(result['status']=='COLLECTED' and result['cleanup'],'CONTROL_IDENTITY_CAPTURE_INCOMPLETE')
    module=V.module('verify-cpu-control-state')
    serial=(directory/'qemu-serial.log').read_text().splitlines();topology={}
    for line in serial:
        match=re.fullmatch(r'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)',line)
        if match:topology[int(match[1])]=(int(match[2]),match[3])
    ready=module.readiness(serial,topology)
    original=subprocess.check_output(['git','show',BASE+':'+SOURCE],cwd=E.ROOT,text=True)
    function=next(node for node in ast.parse(original).body
                  if isinstance(node,ast.FunctionDef) and node.name=='control_readback')
    body='\n'.join(original.splitlines()[function.lineno-1:function.end_lineno])+'\n'
    namespace=dict(module.__dict__)
    exec(compile(body,'authenticated-original-control-readback','exec'),namespace)
    try:namespace['control_readback'](directory,ready,result)
    except ValueError as error:E.require(str(error)=='control QMP/boot identity mismatch','CONTROL_IDENTITY_ORIGINAL_CAUSE')
    else:raise ValueError('CONTROL_IDENTITY_ORIGINAL_NOT_REPRODUCED')
    positive=module.control_readback(directory,ready,result)
    full=module.verify_run(directory)
    cases=[]
    with tempfile.TemporaryDirectory(prefix='control-identity-') as temporary:
        target=Path(temporary)
        def reset():
            for name in FILES:shutil.copyfile(directory/name,target/name)
        reset();cfg=read(target/'capture-config.json')
        for row in cfg['cpu_identity']:row.pop('thread_id')
        (target/'capture-config.json').write_text(json.dumps(cfg))
        historical=module.control_readback(target,ready,result)
        for name,expected in [('wrong-recorded-tid','stack raw QMP/owner CPU identity differs'),
                              ('missing-raw-tid','stack QMP thread identity invalid'),
                              ('duplicate-raw-tid','stack QMP thread identity invalid'),
                              ('mixed-record-schema','stack CPU identity schema differs')]:
            reset();cfg=read(target/'capture-config.json')
            events=[json.loads(line) for line in (target/'vm-identity.jsonl').read_text().splitlines()]
            query=next(r['message']['id'] for r in events if r['direction']=='send' and
                       r['message'].get('execute')=='query-cpus-fast')
            rows=next(r['message']['return'] for r in events if r['direction']=='receive' and
                      r['message'].get('id')==query)
            if name=='wrong-recorded-tid':cfg['cpu_identity'][0]['thread_id']+=1000000
            elif name=='missing-raw-tid':rows[0].pop('thread-id')
            elif name=='duplicate-raw-tid':rows[0]['thread-id']=rows[1]['thread-id']
            else:cfg['cpu_identity'][0].pop('thread_id')
            (target/'capture-config.json').write_text(json.dumps(cfg))
            (target/'vm-identity.jsonl').write_text(''.join(json.dumps(row)+'\n' for row in events))
            try:module.control_readback(target,ready,result)
            except ValueError as error:E.require(str(error)==expected,'CONTROL_IDENTITY_NEGATIVE_CAUSE: '+name)
            else:raise ValueError('CONTROL_IDENTITY_FALSE_ACCEPTANCE: '+name)
            cases.append({'name':name,'reason':expected})
    return {'status':'PASS','original_rejection':'control QMP/boot identity mismatch',
        'original_commit':BASE,'original_source_sha256':hashlib.sha256(original.encode()).hexdigest(),
        'original_function_sha256':hashlib.sha256(body.encode()).hexdigest(),'current_source_sha256':E.sha(E.ROOT/SOURCE),
        'capture':str(directory.relative_to(evidence)),'vm_id':result['vm_id'],'boot_id':result['boot_id'],
        'inputs':{name:E.sha(directory/name) for name in FILES},'positive':positive,
        'legacy_schema':historical,'negative_controls':cases,'full_control_predicate':full,
        'new_vm_boots':0,'runtime_changes':0}


def run(evidence):
    result=proof(evidence);path=Path(evidence)/'native-control-identity-fixtures.json'
    E.require(not path.exists(),'CONTROL_IDENTITY_RECEIPT_EXISTS')
    E.write(path,result);return result


def verify(evidence):
    result=proof(evidence)
    E.require(read(Path(evidence)/'native-control-identity-fixtures.json')==result,'CONTROL_IDENTITY_REPLAY_DIFFERENT')
    return result
