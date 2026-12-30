"""Authenticate immediate source ancestry while preserving historical origins."""
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest import mock
import memory_evidence as E
import tsc_current as T

SOURCE='scripts/test-assert-list.sh'
MARKER='    python3 - "$base_commit" "$evidence/static/scope.json" <<\'PY\'\n'
HISTORICAL_BASE='bd4f0343e7be3a0f68ad8c207877216b54262dd4'


def body(text):
    E.require(text.count(MARKER)==1,'NATIVE_SOURCE_SCOPE_MARKER')
    return text.split(MARKER,1)[1].split('\nPY\n',1)[0]+'\n'


def execute(text,target):
    with mock.patch.object(sys,'argv',['scope',HISTORICAL_BASE,str(target)]):
        exec(compile(body(text),'actual-assertion-scope-producer','exec'),{})
    return json.loads(target.read_text())


def proof():
    value=T.contract();before=E.canonical(value)
    original=subprocess.check_output(['git','show',T.BASE+':'+SOURCE],cwd=E.ROOT,text=True)
    current=(E.ROOT/SOURCE).read_text()
    with tempfile.TemporaryDirectory(prefix='native-source-scope-') as temporary:
        path=Path(temporary)
        try:execute(original,path/'original.json')
        except SystemExit as error:
            E.require(str(error)=='assertion consumer base differs: kernel/src/drivers/serial.c',
                      'NATIVE_SOURCE_ORIGINAL_REJECTION')
        else:raise ValueError('NATIVE_SOURCE_ORIGINAL_NOT_REPRODUCED')
        try:positive=execute(current,path/'current.json')
        except SystemExit as error:
            raise ValueError('NATIVE_SOURCE_CURRENT_PRODUCER: '+str(error)) from error
        record_source=(E.ROOT/'scripts/test-assert-record.sh').read_text()
        marker='    python3 - "$base_commit" "$evidence/static/result.json" <<\'PY\'\n'
        E.require(record_source.count(marker)==1,'NATIVE_RECORD_SCOPE_MARKER')
        record_body=record_source.split(marker,1)[1].split('\nPY\n',1)[0]
        target=path/'record.json'
        with mock.patch.object(sys,'argv',['scope',T.BASE,str(target)]), \
             mock.patch.dict(os.environ,{'HOBBYOS_ASSERT_RECORD_CURRENT':'1'}):
            try:exec(compile(record_body,'actual-assertion-record-static','exec'),{})
            except SystemExit as error:
                raise ValueError('NATIVE_RECORD_CURRENT_PRODUCER: '+str(error)) from error
        raw_record=json.loads(target.read_text())
        E.require(raw_record['status']=='PASS' and all(raw_record['checks'].values()),
                  'NATIVE_RECORD_STATIC_FAILED')
        # Recompute the live scope; do not make an unrelated later document
        # change rewrite this fixture's producer or protected-source evidence.
        record={key:raw_record[key] for key in ('status','checks','protected_promotions')}
    E.require(positive['status']=='PASS','NATIVE_SOURCE_CURRENT_SCOPE')
    bindings={}
    names=['kernel/src/drivers/serial.c','kernel/src/core/scheduler.c',
           'kernel/src/core/timers.c','kernel/src/core/dpc.c',
           'kernel/src/memory/heap.c','kernel/src/core/panic.c','AGENTS.md']
    for name in names:
        if name not in value['promoted_sources']:continue
        bindings[name]=T.source_promotion(name)
        blob=subprocess.check_output(['git','show',T.BASE+':'+name],cwd=E.ROOT)
        E.require(hashlib.sha256(blob).hexdigest()==bindings[name]['baseline_sha256'] and
                  E.sha(E.ROOT/name)==bindings[name]['candidate_sha256'],
                  'NATIVE_SOURCE_INDEPENDENT_ENDPOINTS')
    E.require(E.canonical(T.contract())==before,'NATIVE_SOURCE_HISTORY_MUTATED')
    name='kernel/src/drivers/serial.c';cases=[]
    for label,reason,mutation in (
        ('parent-map','PARENT',lambda v:v['accepted_parent_sources'].__setitem__(name,'0'*64)),
        ('candidate','CANDIDATE',lambda v:v['promoted_sources'][name].update(candidate_sha256='0'*64)),
        ('historical-origin','HISTORY',lambda v:v['promoted_sources'][name].update(baseline_sha256='0'*64)),
        ('missing-binding','MISSING',lambda v:v['promoted_sources'].pop(name))):
        changed=copy.deepcopy(value);mutation(changed)
        with mock.patch.object(T,'contract',return_value=changed):
            try:T.source_promotion(name)
            except ValueError as error:
                E.require(str(error)=='NATIVE_SOURCE_BINDING_'+reason+': '+name,
                          'NATIVE_SOURCE_CONTROL_CAUSE: '+label)
            else:raise ValueError('NATIVE_SOURCE_FALSE_ACCEPTANCE: '+label)
        cases.append({'name':label,'reason':'NATIVE_SOURCE_BINDING_'+reason+': '+name})
    real=subprocess.check_output
    def altered(argv,**kwargs):
        raw=real(argv,**kwargs)
        if argv[-1]==T.BASE+':scripts/lock-validation-contract.json':
            prior=json.loads(raw);prior['promoted_sources'][name]['candidate_sha256']='0'*64
            return E.canonical(prior)
        return raw
    with mock.patch.object(T.subprocess,'check_output',side_effect=altered):
        try:T.source_promotion(name)
        except ValueError as error:
            E.require(str(error)=='NATIVE_SOURCE_BINDING_PARENT_CONTRACT: '+name,
                      'NATIVE_SOURCE_PARENT_CONTRACT_CAUSE')
        else:raise ValueError('NATIVE_SOURCE_FORGED_PARENT_CONTRACT')
    cases.append({'name':'parent-contract','reason':'NATIVE_SOURCE_BINDING_PARENT_CONTRACT: '+name})
    with mock.patch.object(T,'enabled',return_value=False):
        try:T.source_promotion(name)
        except ValueError as error:E.require(str(error)=='NATIVE_SOURCE_BINDING_CONTRACT',
                                            'NATIVE_SOURCE_CONTRACT_CAUSE')
        else:raise ValueError('NATIVE_SOURCE_HISTORICAL_CONTRACT_CHANGED')
    cases.append({'name':'historical-contract','reason':'NATIVE_SOURCE_BINDING_CONTRACT'})
    return {'status':'PASS','base':T.BASE,'original_rejection':
        'assertion consumer base differs: kernel/src/drivers/serial.c',
        'original_producer_sha256':hashlib.sha256(original.encode()).hexdigest(),
        'current_producer_sha256':E.sha(E.ROOT/SOURCE),'producer_scope':positive,
        'record_producer_sha256':E.sha(E.ROOT/'scripts/test-assert-record.sh'),
        'record_producer':record,'bindings':bindings,'negative_controls':cases,
        'new_vm_boots':0,'runtime_changes':0,
        'authority':'Actual assertion scope producer and real Git endpoints; no guest campaign or historical receipt is reassigned.'}


def run(evidence):
    result=proof();E.write(Path(evidence)/'native-source-binding-fixtures.json',result);return result


def verify(evidence):
    result=proof()
    E.require(json.loads((Path(evidence)/'native-source-binding-fixtures.json').read_text())==result,
              'NATIVE_SOURCE_BINDING_REPLAY_DIFFERS')
    return result
