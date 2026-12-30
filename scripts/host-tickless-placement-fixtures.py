#!/usr/bin/env python3
"""Test explicit assignment facts using a retained snapshot and causal mutations."""
import argparse
from copy import deepcopy
import hashlib
import json
from pathlib import Path
import host_tickless_boot as H


def run(plan, original):
    # These edits construct a synthetic control. They are never saved over the
    # captured original, never passed to timing acceptance and never count as a VM.
    row = deepcopy(original)
    chosen = sorted(H.cpus(plan['experiment_cpus']))
    support = sorted(H.cpus(plan['housekeeping_cpus']))
    mapping = {c['thread-id']: [chosen[c['cpu-index']]] for c in row['qmp_identity']['cpus']}
    for thread in row['threads']:
        thread['affinity'] = mapping.get(thread['tid'], support)
    positive = H.assignment(plan, row)
    assert positive['timing_acceptance'] is False and positive['capacity'] == '8'
    cases = []

    def reject(name, reason, mutate):
        changed = deepcopy(row)
        mutate(changed)
        try:
            H.assignment(plan, changed)
        except ValueError as error:
            assert str(error) == reason, (name, str(error), reason)
            cases.append({'case': name, 'reason': reason})
        else:
            raise AssertionError('accepted: ' + name)
        assert H.assignment(plan, row) == positive

    def vcpu(r, index=0):
        tid = next(c['thread-id'] for c in r['qmp_identity']['cpus'] if c['cpu-index'] == index)
        return next(t for t in r['threads'] if t['tid'] == tid)

    def setquota(r, thread=False):
        group = vcpu(r)['cgroup'] if thread else r['cgroup']
        next(a for a in group['ancestors'] if 'cpu.max' in a['fields'])['fields']['cpu.max'] = '400000 100000'

    def recycle(r):
        t = vcpu(r)
        front, rest = t['stat'].rsplit(') ', 1)
        fields = rest.split(); fields[19] = str(int(fields[19]) + 1)
        t['stat'] = front + ') ' + ' '.join(fields)

    reject('two vCPUs share one host CPU', 'THREAD_AFFINITY_MISMATCH',
           lambda r: vcpu(r, 1).update(affinity=vcpu(r)['affinity']))
    reject('vCPU allowed to migrate', 'THREAD_AFFINITY_MISMATCH',
           lambda r: vcpu(r).update(affinity=chosen))
    reject('support task on isolated core', 'THREAD_AFFINITY_MISMATCH',
           lambda r: next(t for t in r['threads'] if t['tid'] == r['vm_pid']).update(affinity=chosen))
    reject('shared quota only four CPUs', 'PLACED_CPU_CAPACITY', lambda r: setquota(r))
    reject('thread shared quota only four CPUs', 'THREAD_SHARED_CAPACITY', lambda r: setquota(r, True))
    reject('QMP TID edited without raw reply', 'RAW_QMP_MISMATCH',
           lambda r: r['qmp_identity']['cpus'][0].update({'thread-id': 999999}))
    reject('duplicate raw QMP reply', 'RAW_QMP_MISMATCH',
           lambda r: r['qmp_identity']['transcript'].append(next(
               e for e in r['qmp_identity']['transcript']
               if e.get('receive', {}).get('id') == 'irq-host-query-uuid')))
    reject('wrong process', 'VM_PROCESS_IDENTITY', lambda r: r.update(vm_pid=r['vm_pid'] + 1))
    reject('concurrent VM', 'VM_PROCESS_IDENTITY', lambda r: r['qemu_processes'].append(r['qemu_processes'][0]))
    reject('missing vCPU thread', 'THREAD_COVERAGE', lambda r: r['threads'].remove(vcpu(r)))
    reject('duplicate thread', 'THREAD_COVERAGE', lambda r: r['threads'].append(r['threads'][0]))
    reject('TID lifetime changed', 'THREAD_LIFETIME_CHANGED', recycle)
    reject('native stat belongs to other TID', 'THREAD_STAT_IDENTITY',
           lambda r: vcpu(r).update(stat='999999 (' + vcpu(r)['stat'].split(' (', 1)[1]))
    reject('changed physical topology', 'PLACEMENT_TOPOLOGY_MISMATCH',
           lambda r: r['topology'][4].update(core_id='99'))
    reject('reduced vCPU population', 'EIGHT_VCPUS_REQUIRED', lambda r: r.update(guest_cpus=4))
    return {'status': 'PASS', 'positive': 1, 'negative': len(cases),
            'synthetic_assignment': positive, 'cases': cases, 'new_boots': 0}


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('plan', type=Path)
    p.add_argument('snapshot', type=Path)
    args = p.parse_args()
    raw = args.snapshot.read_bytes()
    result = run(json.loads(args.plan.read_text()), json.loads(raw))
    assert args.snapshot.read_bytes() == raw
    result['retained_snapshot_sha256'] = hashlib.sha256(raw).hexdigest()
    print(json.dumps(result, indent=2))
