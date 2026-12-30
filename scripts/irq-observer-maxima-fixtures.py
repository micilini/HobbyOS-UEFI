#!/usr/bin/env python3
"""Selection negatives for supplemental offline calibration attribution."""
import copy
import json
import irq_observer_maxima as M
from irq_host_trace_events import require


def fixture():
    probes=[]
    rows=[]
    for role in (0,1):
        for cpu in range(2):
            costs = [100,100,60] if role == 0 else [250,220,100]
            local=[]
            for i,cost in enumerate(costs):
                p=dict(role=role,cpu=cpu,index=cpu*10+i,probe=0,valid=1,
                       segments_cycles=dict(envelope=cost))
                local.append(p);probes.append(p)
            rows.append(dict(role=role,cpu=cpu,native=dict(overhead_max=max(costs)),
                             unchanged_allowance_cycles=200,
                             maximum_witnesses=[p for p in local if p['segments_cycles']['envelope']==max(costs)]))
    probes.append(dict(role=1,cpu=0,index=99,probe=0,valid=0,segments_cycles=dict(envelope=10000)))
    return dict(cpus=2,probes=probes,cpu_roles=rows)


def run():
    source=fixture();before=copy.deepcopy(source);result=M.select(source)
    require(source==before,'SELECTOR_MUTATED_ORIGINAL')
    require(len(result)==8,'SELECTION_COVERAGE')
    require(sum(r['selection']==['CPU_ROLE_MAXIMUM'] for r in result)==4,'TIED_MAXIMA')
    require(sum('ORIGINAL_POST_EXCEEDANCE' in r['selection'] for r in result)==4,'EXCEEDANCE_CLOSURE')
    require(all(r['probe']['index']!=99 for r in result),'INVALID_PROMOTED')
    positives=['all-pre-maximum-ties','nonmaximum-post-exceedances-retained','invalid-extreme-retained-outside-selection','original-ledger-unchanged']
    negatives=[]
    def reject(name,change,reason):
        data=fixture();change(data)
        try:M.select(data)
        except ValueError as error:require(str(error)==reason,'WRONG_NEGATIVE_REASON:'+name)
        else:raise ValueError('NEGATIVE_ACCEPTED:'+name)
        negatives.append(name)
    reject('duplicated-probe',lambda d:d['probes'].append(copy.deepcopy(d['probes'][0])),'DUPLICATE_PROBE_ID')
    reject('missing-cpu-role',lambda d:d['cpu_roles'].pop(),'MAXIMA_CPU_ROLE_COVERAGE')
    reject('duplicated-cpu-role',lambda d:d['cpu_roles'].append(copy.deepcopy(d['cpu_roles'][0])),'MAXIMA_CPU_ROLE_COVERAGE')
    reject('missing-eligible-population',lambda d:d.update(probes=[p for p in d['probes'] if p['role']!=0 or p['cpu']!=0]),'MISSING_ELIGIBLE_MAXIMUM')
    reject('changed-raw-maximum',lambda d:d['probes'][0]['segments_cycles'].update(envelope=101),'MAXIMUM_NATIVE_BINDING')
    reject('changed-native-maximum',lambda d:d['cpu_roles'][0]['native'].update(overhead_max=101),'MAXIMUM_NATIVE_BINDING')
    reject('relaxed-allowance',lambda d:d['cpu_roles'][0].update(unchanged_allowance_cycles=201),'MAXIMUM_ALLOWANCE_BINDING')
    reject('omitted-tie',lambda d:d['cpu_roles'][0]['maximum_witnesses'].pop(),'MAXIMUM_WITNESS_CLOSURE')
    reject('stale-witness-id',lambda d:d['cpu_roles'][0].update(maximum_witnesses=[dict(d['probes'][0],index=999)]),'MAXIMUM_WITNESS_CLOSURE')
    return dict(status='PASS_MAXIMA_FIXTURES',positives=positives,negatives=negatives,new_qemu_boots=0,timing_acceptance=False)


if __name__=='__main__':print(json.dumps(run(),sort_keys=True))
