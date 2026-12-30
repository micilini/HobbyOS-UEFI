#!/usr/bin/env python3
"""Reject false placement authority without running a guest or changing masks."""
import argparse
from copy import deepcopy
import hashlib
import json
from pathlib import Path

import host_tickless_boot as B
import host_tickless_placement as P
import irq_latency_authority as A


def controls(plan, original, launch):
    initial = deepcopy(original)
    t = initial['monotonic_ns'] + 10000
    initial.update(host_boot_id='synthetic-post-restart', collection_end_ns=t)
    chosen = sorted(B.cpus(plan['experiment_cpus']))
    support = sorted(B.cpus(plan['housekeeping_cpus']))
    targets = {c['thread-id']: [chosen[c['cpu-index']]] for c in initial['qmp_identity']['cpus']}
    after = deepcopy(initial)
    for thread in after['threads']:
        thread['affinity'] = targets.get(thread['tid'], support)
    main_usable, main_rate = A.capacity(support, after['online'], after['cgroup'])
    after.update(affinity=support, usable_cpus=sorted(main_usable), capacity_numerator=main_rate.numerator,
                 capacity_denominator=main_rate.denominator, capacity_sufficient=False, placement_changed=True,
                 collection_begin_ns=t+1000, collection_end_ns=t+1010, monotonic_ns=t+1020)
    config = {'kernel_release':plan['kernel_release'], 'topology':plan['topology'],
              'online':','.join(map(str,initial['online'])), 'boot_id':initial['host_boot_id'],
              'config':{k:'y' for k in ('CONFIG_NO_HZ_FULL','CONFIG_CPU_ISOLATION','CONFIG_RCU_NOCB_CPU')},
              'cmdline':' '.join(B.arguments(plan)), 'isolated':plan['experiment_cpus'],
              'nohz_full':plan['experiment_cpus'], 'workqueue_mask':hex(sum(1<<c for c in support)),
              'default_irq_mask':hex(sum(1<<c for c in support))}
    after['host_placement'] = {'contract':'ISOLATED_HOST_DIAGNOSTIC','plan_sha256':P.identity(plan),
        'vm_lifetime':list(P.lifetime(initial['process_stat_begin'])), 'applied_monotonic_ns':t+900,
        'host_configuration':config}
    changes = []
    for i, thread in enumerate(initial['threads']):
        changes.append({'tid':thread['tid'],'lifetime':list(P.lifetime(thread['stat'])),
            'before':thread['affinity'],'requested':targets.get(thread['tid'],support),
            'after':targets.get(thread['tid'],support),'policy':0,'nice':0,
            'started_ns':t+10+i*2,'finished_ns':t+11+i*2})
    application = {'status':'OWNED_QEMU_ASSIGNMENT_APPLIED','timing_acceptance':False,
        'plan_sha256':P.identity(plan),'vm_id':initial['qmp_identity']['uuid'],
        'vm_lifetime':after['host_placement']['vm_lifetime'],'host_configuration':config,
        'started_ns':t+1,'completed_ns':t+900,'before':initial,'after':after,'changes':changes}
    rows=[]
    for i in range(3):
        row=deepcopy(after)
        row.update(collection_begin_ns=t+2000+i*1000, collection_end_ns=t+2010+i*1000,
                   monotonic_ns=t+2020+i*1000)
        rows.append(row)
    return application, rows


def run(plan, original, launch):
    # Synthetic assignment facts are never saved over the retained real input.
    application, rows = controls(plan, original, launch)
    result=A.verify_profile_series(rows,launch,'ISOLATED_HOST_DIAGNOSTIC',8,placement_plan=plan)
    assert result['capacity']=='8' and result['timing_authority_eligible'] is False
    P.verify_application(plan,application,rows)
    assert A.verify_snapshot(original,launch)['capacity']
    cases=[]
    preflight=deepcopy(rows[0]);preflight.update(vm_pid=None,qemu_processes=[])
    assert preflight['capacity_numerator']==4 and not preflight['capacity_sufficient']
    admitted=P.admission(plan,preflight,application['host_configuration'])
    assert admitted['capacity']=='8' and admitted['collector_affinity']==[0,1,2,3]
    limited=deepcopy(preflight)
    next(r for r in limited['cgroup']['ancestors'] if 'cpu.max' in r['fields'])['fields']['cpu.max']='400000 100000'
    try:P.admission(plan,limited,application['host_configuration'])
    except ValueError as error:
        assert str(error)=='PLACEMENT_PREFLIGHT_CAPACITY'
        cases.append({'name':'housekeeping collector cannot hide shared quota limit','rejection':str(error)})
    else:raise AssertionError('insufficient shared quota admitted')

    def reject(name, reason, mutate, *, target='rows', role='ISOLATED_HOST_DIAGNOSTIC', declared=True):
        rr, app=deepcopy(rows),deepcopy(application)
        mutate(rr if target=='rows' else app)
        try:
            if target=='application':P.verify_application(plan,app,rr)
            else:A.verify_profile_series(rr,launch,role,8,placement_plan=plan if declared else None)
        except (ValueError,KeyError) as error:
            assert str(error).removeprefix('irq latency ')==reason,(name,str(error),reason)
            cases.append({'name':name,'rejection':str(error)})
        else:raise AssertionError('accepted '+name)
        assert A.verify_profile_series(rows,launch,'ISOLATED_HOST_DIAGNOSTIC',8,placement_plan=plan)==result
        P.verify_application(plan,application,rows)

    def cpu(row):
        tid=row['qmp_identity']['cpus'][0]['thread-id']
        return next(t for t in row['threads'] if t['tid']==tid)

    reject('silent default placement','host profile or changed placement',lambda r:r[0].update(placement_changed=False))
    reject('native acceptance promotion','host isolated placement role required',lambda r:None,role='CURRENT_TIMING_QUALIFICATION')
    reject('experimental role without plan','host isolated placement role required',lambda r:None,declared=False)
    reject('experimental row without role','host profile or changed placement',lambda r:None,role='CURRENT_TIMING_QUALIFICATION',declared=False)
    reject('plan substitution','host placement contract identity',lambda r:r[0]['host_placement'].update(plan_sha256='0'*64))
    reject('wrong placement contract','host placement contract identity',lambda r:r[0]['host_placement'].update(contract='CURRENT_TIMING_QUALIFICATION'))
    reject('wrong host epoch','host placement epoch or chronology',lambda r:r[0].update(host_boot_id='other'))
    reject('application after observation','host placement epoch or chronology',lambda r:r[0]['host_placement'].update(applied_monotonic_ns=r[0]['monotonic_ns']))
    reject('adaptive ticks absent','NOHZ_MASK_MISMATCH',lambda r:r[0]['host_placement']['host_configuration'].update(nohz_full=''))
    reject('IRQ housekeeping absent','HOUSEKEEPING_MASK_MISMATCH',lambda r:r[0]['host_placement']['host_configuration'].update(default_irq_mask='fff'))
    reject('wrong process lifetime','host placement process lifetime',lambda r:r[0]['host_placement']['vm_lifetime'].__setitem__(1,0))
    reject('vCPU shares housekeeping','THREAD_AFFINITY_MISMATCH',lambda r:cpu(r[0]).update(affinity=[0]))
    reject('vCPU migrates','THREAD_AFFINITY_MISMATCH',lambda r:cpu(r[0]).update(affinity=list(range(4,12))))
    reject('edited capacity report','host reported capacity differs',lambda r:r[0].update(capacity_numerator=99))
    reject('missing snapshot','host temporal coverage',lambda r:r.pop())
    reject('reordered snapshots','host epoch or chronology',lambda r:r.reverse())
    reject('edited raw QMP','host raw QMP identity differs',lambda r:r[0]['qmp_identity']['cpus'][0].update({'thread-id':999999}))
    reject('unobserved thread','host vCPU to native thread identity',lambda r:r[0]['threads'].remove(cpu(r[0])))
    reject('affinity series drift','THREAD_AFFINITY_MISMATCH',lambda r:cpu(r[-1]).update(affinity=[0]))
    def recycled(rr):
        thread=cpu(rr[-1])
        for key in ('stat_begin','stat'):
            a,b=thread[key].rsplit(') ',1);f=b.split();f[19]=str(int(f[19])+1);thread[key]=a+') '+' '.join(f)
    reject('same TID with new lifetime','host execution capacity changed',recycled)
    reject('application false authority','PLACEMENT_APPLICATION_IDENTITY',lambda a:a.update(timing_acceptance=True),target='application')
    reject('application from another host boot','PLACEMENT_APPLICATION_HOST_EPOCH',lambda a:a['before'].update(host_boot_id='other'),target='application')
    reject('application wrong VM','PLACEMENT_APPLICATION_VM',lambda a:a.update(vm_id='other'),target='application')
    reject('application wrong lifetime','PLACEMENT_APPLICATION_LIFETIME',lambda a:a.update(vm_lifetime=[a['vm_lifetime'][0],0]),target='application')
    reject('application missing change','PLACEMENT_CHANGE_COVERAGE',lambda a:a['changes'].pop(),target='application')
    reject('application duplicate change','PLACEMENT_CHANGE_COVERAGE',lambda a:a['changes'].__setitem__(0,a['changes'][1]),target='application')
    reject('application false readback','PLACEMENT_CHANGE_READBACK',lambda a:a['changes'][0].update(after=[99]),target='application')
    reject('application late mutation','PLACEMENT_CHANGE_CHRONOLOGY',lambda a:a['changes'][0].update(finished_ns=a['completed_ns']+1),target='application')
    reject('application late completion','PLACEMENT_APPLICATION_CHRONOLOGY',lambda a:a.update(completed_ns=rows[0]['monotonic_ns']),target='application')
    return {'status':'PASS','positive':4,'negative':len(cases),'cases':cases,
            'scope':'SYNTHETIC_AUTHORITY_CONTROLS','new_boots':0,'timing_acceptance':False}


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('plan',type=Path);parser.add_argument('snapshot',type=Path);parser.add_argument('launch',type=Path)
    args=parser.parse_args()
    inputs=[p.read_bytes() for p in (args.plan,args.snapshot,args.launch)]
    result=run(*(json.loads(raw) for raw in inputs))
    assert inputs==[p.read_bytes() for p in (args.plan,args.snapshot,args.launch)]
    result['input_sha256']=[hashlib.sha256(raw).hexdigest() for raw in inputs]
    print(json.dumps(result,indent=2))
