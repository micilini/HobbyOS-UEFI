#!/usr/bin/env python3
"""Local-residency evidence must survive identity, endpoint and migration negatives."""
import copy,json
import irq_host_resident as R
from irq_host_trace_events import require

def run():
 p=dict(tid=42,valid=True,outer_begin=1000,inner_begin=1100,inner_end=1200,outer_end=1400,segments_cycles=dict(envelope=300))
 def event(kind,t,cpu=2):return dict(kind=kind,tsc=t,cpu=cpu,pid=42,vcpu=12,reason='CPUID')
 rows=[event('kvm_entry',850),event('kvm_exit',950),event('kvm_entry',980),event('kvm_exit',1110),event('kvm_entry',1290),event('kvm_exit',1500)]
 def model(es=rows,probe=p,offset=100):
  m=R.Windows([probe],{42:12},offset)
  for e in es:m.observe(e)
  return m
 result=model().correlate(p,120,[]);require(result['covered_cycles_lower_bound']==210,'LOCAL_UNION');positives=['local-kvm-union']
 migrated=[event('kvm_entry',200,3),event('kvm_exit',300,3)]+rows
 require(model(migrated).correlate(p,120,[])['covered_cycles_lower_bound']==210,'PRIOR_MIGRATION');positives+=['prior-migration-does-not-invent-cross-cpu-alignment']
 negatives=[]
 switches=[dict(kind='sched_switch',cpu=2,tsc=1140,prev=42,next=7),dict(kind='sched_switch',cpu=2,tsc=1250,prev=7,next=42)]
 out=model().correlate(p,120,switches);require(out['reason']=='SCHEDULER_INTERRUPTS_LOCAL_RESIDENCY','SCHEDULE');negatives+=['switch-return-under-another-common-pid']
 ambiguous=rows+[event('kvm_entry',850,3),event('kvm_exit',1500,3)]
 require(model(ambiguous).correlate(p,120,[])['reason']=='ENDPOINT_NOT_UNIQUELY_IN_A_GUEST_WINDOW','AMBIGUITY');negatives+=['ambiguous-cross-cpu-domain']
 changed=copy.deepcopy(p);changed['outer_begin']+=1;changed['segments_cycles']['envelope']-=1
 require(model(probe=changed).correlate(changed,120,[])!=result,'ENDPOINT');negatives+=['endpoint-changes-attribution']
 require(model(offset=101).correlate(p,120,[])!=result,'OFFSET');negatives+=['offset-changes-attribution']
 changed=copy.deepcopy(p);changed['outer_end']=2000;changed['segments_cycles']['envelope']=900
 require(model(probe=changed).correlate(changed,120,[])['reason']=='ENDPOINT_NOT_UNIQUELY_IN_A_GUEST_WINDOW','MOVED_ENDPOINT');negatives+=['moved-endpoint-cannot-retain-causal-attribution']
 require(model(offset=10000).correlate(p,120,[])['reason']=='ENDPOINT_NOT_UNIQUELY_IN_A_GUEST_WINDOW','MOVED_OFFSET');negatives+=['moved-offset-cannot-retain-causal-attribution']
 wrong=copy.deepcopy(rows);wrong[1]['vcpu']=13
 try:model(wrong)
 except ValueError as e:require(str(e)=='KVM_APIC_BINDING','VCU_REASON');negatives+=['wrong-vcpu']
 else:raise ValueError('WRONG_VCPU_ACCEPTED')
 require(not result['timing_acceptance'],'PROMOTION');negatives+=['diagnostic-cannot-promote-timing']
 return dict(status='PASS_RESIDENT_FIXTURES',positives=positives,negatives=negatives,new_qemu_boots=0,timing_acceptance=False)
if __name__=='__main__':print(json.dumps(run(),sort_keys=True))
