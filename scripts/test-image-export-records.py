#!/usr/bin/env python3
"""Independent staged-export record controls; no guest or C execution credit."""
import copy
import json
import memory_evidence as E
import per_cpu_evidence as V


def controls():
    parser=V.module('verify-tlb-shootdown').image_export_observations
    data={'BEGIN':[{'invocation':'1','cpus':'8'}],
          'RIGHTS':[{'stage':str(i)} for i in range(3)],
          'STACK':[{'stage':str(i)} for i in range(3)]}
    lines=[f'[IMAGE_EXPORT][OBSERVATION] schema=1 invocation=1 stage={i} status=0 attempts=1 first_status=0 first_stage=0 first_reason=0 consistency=0 root=0x0 expected_root=0x0 epoch_before=0 epoch_after=0 owner=0 generation=0 sequence_before=0 sequence_after=0 last_status=0 last_reason=0 leaves=1 owners=1 capacity=0' for i in range(3)]
    E.require(len(parser(lines,data))==3,'IMAGE_EXPORT_RECORD_POSITIVE')
    transient=lines.copy();transient[1]=transient[1].replace('attempts=1 first_status=0','attempts=2 first_status=1').replace('first_reason=0 consistency=0','first_reason=8 consistency=8')
    E.require(parser(transient,data)[1]['attempts']==2,'IMAGE_EXPORT_TRANSIENT_POSITIVE')
    up=copy.deepcopy(data);up['BEGIN'][0]['cpus']='1'
    for name in ('RIGHTS','STACK'):up[name]=[r for r in up[name] if r['stage']!='1']
    up_lines=[lines[0],lines[2]]
    E.require(len(parser(up_lines,up))==2,'IMAGE_EXPORT_UNIPROCESSOR_POSITIVE')
    mutations=[('failed-status','status=0 attempts=1','status=6 attempts=1','COMPLETE_CAPTURE'),
        ('unclosed-capture','last_status=0','last_status=1','COMPLETE_CAPTURE'),
        ('capacity-refusal','capacity=0','capacity=1','COMPLETE_CAPTURE'),
        ('retry-over-budget','attempts=1','attempts=5','COMPLETE_CAPTURE'),
        ('lost-first-cause','attempts=1','attempts=2','FIRST_CAUSE'),
        ('foreign-invocation','invocation=1','invocation=2','TRACE_RECONCILIATION'),
        ('mixed-leaves','leaves=1','leaves=2','TRACE_RECONCILIATION'),
        ('mixed-owners','owners=1','owners=2','TRACE_RECONCILIATION'),
        ('duplicate-stage','stage=1 status','stage=0 status','STAGE_POPULATION'),
        ('unknown-field','schema=1','schema=1 extra=1','RECORD_FORMAT')]
    negative=[]
    for name,before,after,reason in mutations:
        changed=lines.copy();E.require(changed[1].count(before)==1,'IMAGE_EXPORT_MUTATION_ANCHOR')
        changed[1]=changed[1].replace(before,after,1)
        try:parser(changed,data)
        except ValueError as error:E.require(str(error)=='IMAGE_EXPORT_'+reason,'IMAGE_EXPORT_NEGATIVE_REASON')
        else:raise ValueError('IMAGE_EXPORT_FALSE_ACCEPTANCE: '+name)
        negative.append(name)
    try:parser(lines[:2],data)
    except ValueError as error:E.require(str(error)=='IMAGE_EXPORT_STAGE_POPULATION','IMAGE_EXPORT_MISSING_STAGE_REASON')
    else:raise ValueError('IMAGE_EXPORT_MISSING_STAGE_ACCEPTED')
    negative.append('missing-stage')
    for name,changed,trace,reason in (
            ('smp-missing-concurrent-stage',up_lines,data,'STAGE_POPULATION'),
            ('up-invented-concurrent-stage',lines,up,'STAGE_POPULATION'),
            ('zero-cpu-population',lines,dict(data,BEGIN=[{'invocation':'1','cpus':'0'}]),'CPU_POPULATION')):
        try:parser(changed,trace)
        except ValueError as error:E.require(str(error)=='IMAGE_EXPORT_'+reason,'IMAGE_EXPORT_PROFILE_NEGATIVE_REASON')
        else:raise ValueError('IMAGE_EXPORT_PROFILE_FALSE_ACCEPTANCE: '+name)
        negative.append(name)
    return dict(schema=1,status='PASS',synthetic_positives=3,negative_controls=negative,guest_boots=0,c_executions=0,
        verifier_sha256=E.sha(E.ROOT/'scripts/verify-tlb-shootdown.py'),controls_sha256=E.sha(E.ROOT/'scripts/test-image-export-records.py'))


if __name__=='__main__':print(json.dumps(controls(),sort_keys=True))
