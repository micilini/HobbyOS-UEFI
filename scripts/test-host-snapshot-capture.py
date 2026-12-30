#!/usr/bin/env python3
"""Actual placement rejection and durable raw-capture error controls."""
import argparse
from copy import deepcopy
import json
from pathlib import Path
from unittest.mock import patch
import host_snapshot_capture as C
import host_tickless_boot as B
import memory_evidence as E


def fixture():
    topology=[dict(cpu=i,package=0,core=i,siblings=str(i)) for i in range(12)]
    plan=dict(experiment_cpus='4-11',housekeeping_cpus='0-3',topology=topology)
    group=dict(proc_cgroup=['0::/'],ancestors=[dict(path='/sys/fs/cgroup',fields={
        'cgroup.controllers':'cpu cpuset memory','cgroup.subtree_control':'',
        'cpuset.cpus.effective':'0-11','cpu.max':'max 100000'})])
    cpus=[{'cpu-index':i,'thread-id':1001+i} for i in range(8)]
    threads=[]
    for i in range(9):
        tid=1000+i;stat=f'{tid} (fixture) S '+' '.join(['0']*18+['77']+['0']*6)
        threads.append(dict(tid=tid,affinity=[i+3] if i else list(range(4)),
                            cgroup=deepcopy(group),stat_begin=stat,stat=stat))
    row=dict(guest_cpus=8,vm_pid=1000,observed_pid=1000,host_boot_id='fixture-boot',
        qmp_identity=dict(uuid='fixture-vm',cpus=cpus,transcript=[
            {'receive':{'id':'irq-host-query-uuid','return':{'UUID':'fixture-vm'}}},
            {'receive':{'id':'irq-host-query-cpus-fast','return':deepcopy(cpus)}}]),
        qemu_processes=[dict(pid=1000,argv=['qemu-system-x86_64','-uuid','fixture-vm'])],
        threads=threads,cgroup=group,online=list(range(12)),
        topology=[dict(cpu=i,physical_package_id='0',core_id=str(i),thread_siblings_list=str(i)) for i in range(12)])
    return plan,row


def run(output):
    output.mkdir(parents=True,exist_ok=False)
    plan,original=fixture();binding=dict(vm_id='fixture-vm',candidate_id='fixture-candidate',plan_sha256=E.identity(plan))
    assert B.assignment(plan,original)['capacity']=='8'
    cases=[]

    def execute(name,row,reason=None,write_failure=None):
        path=output/(name+'.json');raw=E.canonical(row)
        def validate(observed):
            # This check runs at the actual rejecting boundary.
            assert path.with_suffix('.raw.json').read_bytes()==raw
            B.assignment(plan,observed)
            observed['annotation']='accepted'
        real=C.durable
        def write(where,data):
            if write_failure and Path(where).name==name+write_failure:
                raise OSError('fixture write failure')
            real(where,data)
        try:
            with patch.object(C,'durable',write):
                accepted=C.capture(path,lambda:row,validate,binding)
        except C.CaptureError as error:
            assert reason is not None and reason in str(error),(name,str(error))
            if write_failure!='.raw.json':
                assert path.with_suffix('.raw.json').read_bytes()==raw
            if write_failure!='.capture.json':
                receipt=json.loads(path.with_suffix('.capture.json').read_text())
                assert receipt['status']=='REJECTED' and receipt['binding']==binding
                assert receipt['phase']==error.phase
            if str(error)=='THREAD_AFFINITY_MISMATCH':
                assert error.details['tid']==row['threads'][-1]['tid']
                assert error.details['expected']==[11] and error.details['observed']==[0]
                assert error.details['stat']==row['threads'][-1]['stat']
            cases.append(dict(case=name,status='EXPECTED_REJECTION',reason=str(error),phase=error.phase))
        else:
            assert reason is None and accepted['annotation']=='accepted'
            assert 'annotation' not in row and path.with_suffix('.raw.json').read_bytes()==raw
            assert json.loads(path.read_text())==accepted
            cases.append(dict(case=name,status='PASS'))

    execute('valid',deepcopy(original))
    bad=deepcopy(original);bad['threads'][-1]['affinity']=[0]
    execute('affinity-rejection',bad,'THREAD_AFFINITY_MISMATCH')
    bad=deepcopy(original);bad['cgroup']['ancestors'][0]['fields']['cpu.max']='100000 100000'
    execute('capacity-rejection',bad,'PLACED_CPU_CAPACITY')
    bad=deepcopy(original);bad['qemu_processes'][0]['argv'][-1]='wrong-vm'
    execute('identity-rejection',bad,'VM_UUID_MISMATCH')
    for suffix in ('.raw.json','.json','.capture.json'):
        execute('write-failure-'+str(len(cases)),deepcopy(original),'fixture write failure',suffix)
    result=dict(status='PASS',cases=cases,new_boots=0,host_changes=False,
                source={name:E.sha(E.ROOT/name) for name in ('scripts/host_snapshot_capture.py','scripts/host_tickless_boot.py','scripts/memory-qemu.py')})
    E.write(output/'result.json',result);print(json.dumps(result,indent=2))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--evidence',type=Path,required=True)
    run(parser.parse_args().evidence)
