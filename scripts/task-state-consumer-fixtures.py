#!/usr/bin/env python3
"""Exact legacy finish encoding and explicit validator build-role controls."""
import os
import memory_evidence as E
import per_cpu_evidence as V
import task_state_evidence as O


def recorder_storage_controls():
    consumer = V.module('verify-concurrency-baseline')
    previous = os.environ.get('TASK_STATE_CONTRACT')
    positives, rejected = [], []
    try:
        for current, capacity in ((False, 8192), (True, 65536)):
            if current: os.environ['TASK_STATE_CONTRACT'] = 'task-state-serialization'
            else: os.environ.pop('TASK_STATE_CONTRACT', None)
            session = dict(dropped=0, invalid=0, event_capacity=32768,
                           account_capacity=capacity, events=32768)
            consumer.verify_recording_storage(session)
            positives.append(dict(current=current, capacity=capacity))
            for key, value in (('dropped',1), ('invalid',1), ('event_capacity',65536),
                               ('events',32769), ('account_capacity',8192 if current else 65536)):
                altered = dict(session, **{key:value})
                try: consumer.verify_recording_storage(altered)
                except ValueError as error:
                    E.require(str(error) == 'observer overflow/drop/invalid admission', 'RECORDER_STORAGE_CONTROL_REASON')
                    rejected.append(dict(current=current, field=key, value=value, reason=str(error)))
                else: raise ValueError('RECORDER_STORAGE_CONTROL_ACCEPTED: '+key)
    finally:
        if previous is None: os.environ.pop('TASK_STATE_CONTRACT', None)
        else: os.environ['TASK_STATE_CONTRACT'] = previous
    return dict(status='PASS', positive=positives, negative=rejected,
                historical_capacity_preserved=True, guest_boots=0)


def run():
    raw='[SCHED][FINISH_FAULT] slot=0000000000000007 seq=0000000000000021 failed=0000000000020000 current=000000000000000C prev=000000000000000C next=0000000000000008'
    expected=dict(slot=7,seq=33,failed=1<<17,current=12,prev=12,next=8)
    E.require(O.finish_faults([raw])==[expected],'TASK_STATE_FINISH_HEX_ORACLE')
    rejected=[]
    for name,changed in (
        ('missing-field',raw.rsplit(' ',1)[0]),('duplicate-field',raw+' slot=0000000000000007'),
        ('short-field',raw.replace('slot=0000000000000007','slot=7')),
        ('invalid-digit',raw.replace('slot=0000000000000007','slot=000000000000000G')),
        ('unknown-field',raw.replace(' next=',' other='))):
        try:O.finish_faults([changed])
        except ValueError as error:
            E.require(str(error)=='TASK_STATE_FINISH_RECORD_FORMAT','TASK_STATE_FINISH_CONTROL_REASON')
            rejected.append(dict(name=name,raw=changed,reason=str(error)))
        else:raise ValueError('TASK_STATE_FINISH_CONTROL_ACCEPTED: '+name)
    builder=V.module('memory-observation-gate');rows=[]
    variables=('TASK_STATE_CONTRACT','DEBUG_ASSERT','LOCK_VALIDATOR','IRQ_LATENCY','SELFTEST_AUTORUN')
    previous={key:os.environ.get(key) for key in variables}
    try:
        for key in variables:os.environ.pop(key,None)
        os.environ['TASK_STATE_CONTRACT']='task-state-serialization'
        for debug in (0,1):
            flags=['DEBUG_ASSERT='+str(debug),'SELFTEST='+str(debug)]
            for explicit in (0,1):
                actual=builder.equivalent_build_role(flags+['LOCK_VALIDATOR='+str(explicit)],flags)
                E.require(actual==(explicit==debug),'TASK_STATE_BUILD_VALIDATOR_EQUIVALENCE')
                rows.append(dict(debug=debug,explicit=explicit,equivalent=actual))
        os.environ['LOCK_VALIDATOR']='0'
        E.require(not builder.equivalent_build_role(['DEBUG_ASSERT=1','LOCK_VALIDATOR=1'],['DEBUG_ASSERT=1']),
                  'TASK_STATE_BUILD_ENVIRONMENT_OVERRIDE')
        try:builder.equivalent_build_role(['DEBUG_ASSERT=1','LOCK_VALIDATOR=1','LOCK_VALIDATOR=1'],['DEBUG_ASSERT=1'])
        except ValueError as error:E.require(str(error)=='ambiguous build role assignments','TASK_STATE_BUILD_DUPLICATE_REASON')
        else:raise ValueError('TASK_STATE_BUILD_DUPLICATE_ACCEPTED')
        os.environ.pop('LOCK_VALIDATOR');os.environ.pop('TASK_STATE_CONTRACT')
        E.require(not builder.equivalent_build_role(['DEBUG_ASSERT=1','LOCK_VALIDATOR=1'],['DEBUG_ASSERT=1']),
                  'TASK_STATE_BUILD_HISTORICAL_INTERFACE')
    finally:
        for key,value in previous.items():
            if value is None:os.environ.pop(key,None)
            else:os.environ[key]=value
    return dict(status='PASS',finish=dict(raw=raw,decoded=expected,negatives=rejected),build_roles=rows,
                overrides_rejected=True,duplicates_rejected=True,legacy_interface_preserved=True,
                recorder_storage=recorder_storage_controls(),guest_boots=0)


if __name__=='__main__':print(E.canonical(run()).decode(),end='')
