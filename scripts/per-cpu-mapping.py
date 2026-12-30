#!/usr/bin/env python3
"""Preserve the accepted mapping mechanisms under current preemption/locks."""
import json
from pathlib import Path
import re
import subprocess
import memory_evidence as E
import per_cpu_evidence as V

COMMANDS=['mappingtest cache-acquire','mappingtest reuse','mappingtest cache','mappingtest cache-report']
ROLES=[('native-'+str(n),'kvm',8,'normal') for n in range(1,4)]+[
    ('tcg-normal','tcg',4,'normal'),('tcg-clflush','tcg',4,'clflush'),('tcg-no-lines','tcg',4,'no-lines')]


def read(path):return json.loads(Path(path).read_text())


def negative_reuse(path,commands,cpus,profile,accel):
    fresh=V.module('verify-mapping-fresh');e=fresh.V.envelope(path,commands,cpus,profile,accel);serial=e['serial']
    line=next(s for s in serial.splitlines() if s.startswith('[MAPPING_REUSE][CPU] round=0 phase=1 cpu=0 '))
    cycle=next(s for s in serial.splitlines() if s.startswith('[MAPPING_REUSE][CYCLE] round=0 phase=1 '))
    mutations={
        'stale-pfn-value':serial.replace(line,line.replace('value=0xd18b000000000001','value=0xd18b000000000000')),
        'missing-cpu':serial.replace(line+'\r\n','').replace(line+'\n',''),
        'missing-retirement-ack':serial.replace(cycle,re.sub(r' ack=0x[0-9a-f]+',' ack=0x0',cycle))}
    expected={'stale-pfn-value':'fresh causal CPU read returned old/missing content',
        'missing-cpu':'fresh per-CPU loads missing or duplicated',
        'missing-retirement-ack':'fresh acquire/sample/retirement chronology or ACK'}
    rows=[]
    for name,text in mutations.items():
        E.require(text!=serial,'MAPPING_NEGATIVE_DID_NOT_MUTATE');reason=None
        try:fresh.reuse(text,e['topology'],e['root'])
        except ValueError as error:reason=str(error)
        E.require(reason==expected[name],'MAPPING_NEGATIVE_UNRELATED_REJECTION: '+name)
        rows.append({'name':name,'status':'REJECTED','reason':reason})
    return rows


def host_proof(evidence):
    root=evidence/'mapping-host';result=read(root/'cache-host.json')
    E.require(result['status']=='PASS' and result['source']==E.manifest() and
              len(result['runs'])==15 and len(result['mutations'])==17,'MAPPING_HOST_SOURCE_POPULATION')
    E.require({(r['subject'],r['mode']) for r in result['runs']}==
              {(s,m) for s in ('fresh','usb','core','owner','runtime') for m in ('normal','ubsan','asan')},
              'MAPPING_HOST_ROLE_COVERAGE')
    for row in result['runs']:
        for key in ('build','execute'):
            path=root/row[key];command=read(path/'command.json')
            E.require(command['exit_status']==0 and command['build_input_sha256']==E.identity(E.manifest()) and
                      command['stdout_sha256']==E.sha(path/'stdout.log'),'MAPPING_HOST_RAW_COMMAND')
        E.require(row['summary']==(root/row['execute']/'stdout.log').read_text() and
                  E.sha(root/(row['subject']+'-'+row['mode']))==row['binary_sha256'],'MAPPING_HOST_RAW_OUTPUT')
    for row in result['mutations']:
        path=root/'mutations'/row['name']
        E.require(row['compile_status']==0 and row['status']!=0 and row['expected'] in (path/'execute.log').read_text() and
                  E.sha(path/'build.log')==row['build_sha256'] and E.sha(path/'execute.log')==row['execute_sha256'],
                  'MAPPING_HOST_CAUSAL_NEGATIVE')
        E.require(E.sha(path/'fixture')==row['binary_sha256'],'MAPPING_HOST_NEGATIVE_BINARY')
    for family,key,binary_name,digest_key,proof_key in (
        ('native-codegen','native_codegen','primitive.elf','elf_sha256','proof'),
        ('usb-codegen','usb_codegen','barriers.o','binary_sha256','result')):
        decoder=V.module('device-cache-codegen' if family=='native-codegen' else 'xhci-dma-codegen')
        for row in result[key]['cases']:
            binary=root/family/row['name']/binary_name
            E.require(E.sha(binary)==row[digest_key],'MAPPING_CODEGEN_BINARY')
            text=decoder.disassemble(binary) if family=='native-codegen' else subprocess.check_output(
                ['objdump','-d','--no-show-raw-insn',str(binary)],text=True)
            try:proof=decoder.inspect(text)
            except ValueError as error:proof={'status':'REJECTED','reason':str(error)}
            E.require(proof==row[proof_key],'MAPPING_CODEGEN_NATIVE_REPLAY')
    return {'status':'PASS','c_executions':15,'causal_mutations':17,
            'native_codegen':result['native_codegen'],'usb_codegen':result['usb_codegen']}


def record_run_index(evidence, rows):
    path = evidence/'mapping-local-runs.json'
    value = {'runs': rows}
    E.require(not path.is_symlink(), 'MAPPING_RUN_INDEX_CHANGED')
    if path.exists():
        E.require(path.is_file() and read(path) == value, 'MAPPING_RUN_INDEX_CHANGED')
    else:
        E.write(path, value)


def run(evidence):
    plan={'schema':1,'build_input_sha256':E.identity(E.manifest()),'commands':COMMANDS,
          'roles':ROLES,'late_commands':['mappingtest cache-timeout'],'late_profile':'q35-kvm-smp4',
          'authority':'Functional mechanism only; original cache/ACK/quarantine predicates retained.',
          'time_comparison':'OPTIONAL_NOT_MEASURED; no latency observer campaign reopened.'}
    path=evidence/'mapping-local-plan.json'
    if path.exists():E.require(read(path)==json.loads(E.canonical(plan)),'MAPPING_FROZEN_PLAN_CHANGED')
    else:E.write(path,plan)
    if not (evidence/'mapping-host/cache-host.json').exists():V.module('device-cache-host').run(evidence/'mapping-host')
    host_proof(evidence)
    collector=V.module('device-cache-collect');fresh=V.module('verify-mapping-fresh');rows=[]
    for name,accel,cpus,profile in ROLES:
        path,commands=collector.collect(evidence,'local-mapping-'+name,evidence/'candidates/selftest',COMMANDS,
            lambda p,c,cpus=cpus,profile=profile,accel=accel:fresh.verify(p,c,cpus,profile,accel),
            accel=accel,cpus=cpus,profile=profile)
        negative=negative_reuse(path,commands,cpus,profile,accel)
        if (path/'reuse-negatives.json').exists():E.require(read(path/'reuse-negatives.json')==negative,'MAPPING_NEGATIVE_REPLAY_CHANGED')
        else:E.write(path/'reuse-negatives.json',negative)
        rows.append({'name':name,'path':path.relative_to(evidence).as_posix()})
    path,commands=collector.collect(evidence,'local-mapping-late',evidence/'candidates/selftest',
        ['mappingtest cache-timeout'],V.module('verify-device-mapping-cache').late,cpus=4)
    rows.append({'name':'late','path':path.relative_to(evidence).as_posix()})
    record_run_index(evidence, rows)
    return verify(evidence)


def verify(evidence):
    hosted=host_proof(evidence);index=read(evidence/'mapping-local-runs.json')['runs'];seen=set();proofs=[]
    E.require(len(index)==7 and [r['name'] for r in index]==[r[0] for r in ROLES]+['late'],
              'MAPPING_CURRENT_ROLE_COVERAGE')
    fresh=V.module('verify-mapping-fresh')
    for row in index:
        path=evidence/row['path'];result=read(path/'result.json');key=(result['vm_id'],result['boot_id'])
        E.require(key not in seen,'MAPPING_DUPLICATED_BOOT');seen.add(key)
        if row['name']=='late':proof=V.module('verify-device-mapping-cache').late(path,['mappingtest cache-timeout'])
        else:
            _,accel,cpus,profile=next(r for r in ROLES if r[0]==row['name'])
            proof=fresh.verify(path,COMMANDS,cpus,profile,accel)
            E.require(negative_reuse(path,COMMANDS,cpus,profile,accel)==read(path/'reuse-negatives.json'),
                      'MAPPING_REUSE_NEGATIVE_REPLAY_CHANGED')
        E.require(json.loads(E.canonical(proof))==read(path/'cache-proof.json'),'MAPPING_PROOF_CHANGED')
        proofs.append(proof)
    return {'status':'PASS','boots':7,'mechanism_boots':6,'late_handler_boots':1,
        'host':hosted,'proofs':proofs,'temporal_comparison':'NOT_CLAIMED'}
