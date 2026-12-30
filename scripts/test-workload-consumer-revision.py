#!/usr/bin/env python3
"""Causal controls for the exact retained-workload source boundary."""
import copy
import hashlib
from pathlib import Path
import workload_consumer_revision as W


def run():
    before = {
        'lock-validator.py': b'def plan(evidence):\n    return 1\ndef statistics(evidence):\n    return 8\n',
        'tsc_statistics_successor.py': b'def calibration_expected(evidence):\n    return 11\ndef calibration_capture(evidence, commands=None):\n    return 1\n'}
    after = {name:raw.replace(b'return 1\n',b'return 2\n') for name,raw in before.items()}
    original = dict(cpus=8, commands=['timing-on','workload','timing-off'],
        candidate_id='same-candidate', build_input_sha256='same-runtime', retries=0,
        consumers={name:hashlib.sha256(raw).hexdigest() for name,raw in before.items()})
    current = copy.deepcopy(original)
    current['consumers'] = {name:hashlib.sha256(raw).hexdigest() for name,raw in after.items()}
    W.check(original,current,before,after)
    W.check(original,original,before,before)
    cases=[]
    def trial(name, reason, mutation):
        old,new,prior,revised=copy.deepcopy((original,current,before,after))
        mutation(old,new,prior,revised)
        try:W.check(old,new,prior,revised)
        except ValueError as error:assert str(error)==reason,(name,str(error))
        else:raise AssertionError('Invalid workload revision accepted: '+name)
        cases.append(dict(name=name,reason=reason))
    for key,value in [('cpus',4),('commands',['workload']),('candidate_id','foreign'),
                      ('build_input_sha256','foreign'),('retries',1)]:
        trial('changed-'+key,'WORKLOAD_REVISION_PLAN_DRIFT',lambda o,n,p,r,k=key,v=value:n.update({k:v}))
    trial('missing-field','WORKLOAD_REVISION_PLAN_DRIFT',lambda o,n,p,r:n.pop('cpus'))
    trial('unknown-consumer','WORKLOAD_REVISION_SOURCE_CLOSURE',lambda o,n,p,r:n['consumers'].update(extra='unknown'))
    trial('substituted-old-source','WORKLOAD_REVISION_SOURCE_BYTES',lambda o,n,p,r:p.update({'lock-validator.py':b'forged'}))
    trial('substituted-new-source','WORKLOAD_REVISION_SOURCE_BYTES',lambda o,n,p,r:r.update({'lock-validator.py':b'forged'}))
    def source_trial(name, file, transform, reason='WORKLOAD_REVISION_UNRELATED_SOURCE_CHANGE'):
        def mutate(old,new,prior,revised):
            revised[file]=transform(revised[file])
            new['consumers'][file]=hashlib.sha256(revised[file]).hexdigest()
        trial(name,reason,mutate)
    source_trial('changed-workload-parser','lock-validator.py',lambda b:b.replace(b'return 8',b'return 4'))
    source_trial('changed-global-state','lock-validator.py',lambda b:b+b'policy = "different"\n')
    source_trial('changed-declaration-fields','tsc_statistics_successor.py',lambda b:b.replace(b'return 11',b'return 12'))
    source_trial('changed-call-signature','lock-validator.py',lambda b:b.replace(b'plan(evidence)',b'plan(evidence, optional=True)'))
    source_trial('missing-function','lock-validator.py',lambda b:b.replace(b'def plan(',b'def missing('),'WORKLOAD_REVISION_FUNCTION_BOUNDARY')
    source_trial('duplicate-function','lock-validator.py',lambda b:b+b'def plan(evidence):\n    return 3\n','WORKLOAD_REVISION_FUNCTION_BOUNDARY')
    source_trial('decorated-function','lock-validator.py',lambda b:b.replace(b'def plan(',b'@changed\ndef plan('),'WORKLOAD_REVISION_FUNCTION_SIGNATURE')
    return dict(status='PASS',positive=2,negative_controls=cases,new_guest_boots=0,
        helper_sha256=W.E.sha(Path(W.__file__)),test_sha256=W.E.sha(Path(__file__)),
        scope='Synthetic source/plan controls exercise the actual comparison; the current report also verifies the retained real source bytes, plan and workloads.')


if __name__=='__main__':
    import json
    print(json.dumps(run(),sort_keys=True))
