"""Retained workload-consumer receipt; separate from the current native run."""
import copy
import hashlib
import json
from pathlib import Path
import memory_evidence as E
import workload_consumer_revision as W

RELATIVE='history/registry-accounting-consumer'
INPUTS={
 'native-statistics-calibration-successor.json':'9c6a5996d581fa0f1d2f6966746e7cc9badcbc63a2604f34d1b5b78205a5e8b9',
 'harness-revisions/focal-plan/statistics-consumer-revision.json':'0ddec682a82cbb8179ee47410289f400f5bcdbc0a10abcc5722ef1756d7e990f',
 'harness-revisions/focal-plan/source-before/lock-validator.py':'ba237f44a60803acf1680c684aa88989fffa27c162f35b489ee3487cc2b70029',
 'harness-revisions/focal-plan/source-before/tsc_statistics_successor.py':'9e496e1e4f665c44baf424bb3d38cd7f9428f87f75762101928532575950b5ce',
 'source-after/lock-validator.py':'61504474feaf76ae0bf9c0ac7fb2e75aff4116e82e5fd5310363e04be364ae56',
 'source-after/tsc_statistics_successor.py':'e62b42148d827a8d91b822915203fe2e0d75632d0cb445fab8369389e4d312e9'}

def root(evidence):return Path(evidence)/RELATIVE

def check(inputs):
    E.require(set(inputs)==set(INPUTS),'TASK_STATE_HISTORY_INPUT_SET')
    for name,digest in INPUTS.items():
        E.require(hashlib.sha256(inputs[name]).hexdigest()==digest,'TASK_STATE_HISTORY_BYTES: '+name)
    original=json.loads(inputs['native-statistics-calibration-successor.json'])
    receipt=json.loads(inputs[W.RELATIVE+'/statistics-consumer-revision.json'])
    before={name:inputs[W.RELATIVE+'/source-before/'+name] for name in W.FUNCTIONS}
    after={name:inputs['source-after/'+name] for name in W.FUNCTIONS}
    current=copy.deepcopy(original)
    current['consumers']={name:hashlib.sha256(data).hexdigest() for name,data in after.items()}
    proof=W.check(original,current,before,after)
    E.require(receipt['schema']==1 and receipt['proof']==proof and
              receipt['build_input_sha256']=='6239e43b0a2f5eaf3e7eb628e471425081f1176f91302ba125fd81113eb1bba2' and
              receipt['original_plan_sha256']==INPUTS['native-statistics-calibration-successor.json'],
              'TASK_STATE_HISTORY_RECEIPT')
    return dict(status='PASS_HISTORICAL_CONSUMER_REPLAY',accepted_commit='7ebce606b8ead199d33c5b46e7090a9b2a613dc2',
        inputs=INPUTS,receipt=receipt,recomputed_proof=proof,new_guest_boots=0,current_candidate_workload_credit=0,
        scope='Original receipt and exact before/after consumer bytes; explicit AST representation. The current selected-TSC workload remains an independent mandatory obligation.')

def verify(evidence):
    inputs={name:(root(evidence)/name).read_bytes() for name in INPUTS}
    proof=check(inputs);controls=[]
    for name in INPUTS:
        changed=dict(inputs);changed[name]+=b'\n'
        try:check(changed)
        except ValueError as error:
            E.require(str(error)=='TASK_STATE_HISTORY_BYTES: '+name,'TASK_STATE_HISTORY_CONTROL_REASON')
            controls.append(dict(path=name,reason=str(error)))
        else:raise ValueError('TASK_STATE_HISTORY_MUTATION_ACCEPTED')
    for name,changed in [('missing-input',{k:v for k,v in inputs.items() if k!=next(iter(INPUTS))}),
                         ('unexpected-input',dict(inputs,unexpected=b''))]:
        try:check(changed)
        except ValueError as error:
            E.require(str(error)=='TASK_STATE_HISTORY_INPUT_SET','TASK_STATE_HISTORY_CONTROL_REASON')
            controls.append(dict(case=name,reason=str(error)))
        else:raise ValueError('TASK_STATE_HISTORY_SET_ACCEPTED')
    return dict(status='PASS',historical=proof,negative_controls=controls,new_guest_boots=0)
