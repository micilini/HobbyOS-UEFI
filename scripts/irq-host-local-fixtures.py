#!/usr/bin/env python3
"""Synthetic causal slices for the conservative live adapter."""
import copy
import importlib.util
import json
from pathlib import Path
import irq_host_local_correlation as C
from irq_host_trace_events import require


def run():
    spec=importlib.util.spec_from_file_location("local_original_fixtures",Path(__file__).with_name("irq-host-correlation-fixtures.py"))
    original=importlib.util.module_from_spec(spec);spec.loader.exec_module(original)
    probe=original.model().observer_module().decompose({k:str(v) for k,v in original.base()["probe"].items()},8)
    def event(kind, tsc, **extra):
        return dict(kind=kind,tsc=tsc,pid=42,cpu=2,vcpu=12,**extra)
    events=[event("kvm_write_tsc_offset",700,previous=0,next=100),
            event("kvm_entry",850),event("kvm_exit",950,reason="EXTERNAL_INTERRUPT"),
            event("kvm_entry",980),event("kvm_exit",1110,reason="EXTERNAL_INTERRUPT"),
            event("sched_switch",1120,prev=42,next=7,state="S"),
            dict(event("sched_wakeup",1140,target=42,target_cpu=2),pid=7),
            dict(event("sched_switch",1250,prev=7,next=42,state="R"),pid=7),
            event("kvm_entry",1290),event("kvm_exit",1400,reason="HLT")]
    for i,e in enumerate(events,1): e["line"]=i
    positives=[];negatives=[]
    def report(rows=events,p=probe): return C.correlate(p,120,42,C.build(rows,{42:12}),rows)
    r=report()
    require(r["status"]=="CAUSAL_INTERSECTION" and r["covered_cycles_lower_bound"]==210 and
            r["unattributed_cycles_upper_bound"]==90,"UNION_AND_SEGMENT_BOUNDARIES")
    require(r["segments"][1]["scheduler_proven_intervals"]==[[1140,1250]],"WAKE_RETURN_BOUNDARY")
    require(r["original"]["probe"]==probe and not r["timing_acceptance"],"ORACLE_PRESERVED")
    positives.append("local-leading-and-trailing-union")
    c=[e for e in events if not e["kind"].startswith("sched_")]
    require(report(c)["covered_cycles_lower_bound"]==210,"KVM_WITHOUT_SCHEDULER")
    positives.append("kvm-without-descheduling")
    c=copy.deepcopy(events);c[6]["cpu"]=3
    r2=report(c)
    require(r2["covered_cycles_lower_bound"]==210 and not r2["segments"][1]["scheduler_proven_intervals"],"REMOTE_WAKE_NOT_LOCALLY_ALIGNED")
    positives.append("remote-wake-remains-unknown")
    c=copy.deepcopy(events);c[5]["cpu"]=3
    require(report(c)["status"]=="INSUFFICIENT_LOCAL_ALIGNMENT","MIGRATION_NOT_ASSUMED_SYNCHRONIZED")
    positives.append("migration-retained-without-cross-cpu-authority")
    p=copy.deepcopy(probe);p["valid"]=0;p["ineligibility"]=["GUEST_SWITCH_WITNESS_CHANGED"]
    require(report(p=p)["status"]=="ORIGINAL_PROBE_INELIGIBLE","INVALID_PROBE_PRESERVED")
    positives.append("invalid-original-retained")
    c=copy.deepcopy(events);c[0]["cpu"]=3
    require(report(c)["status"]=="INSUFFICIENT_LOCAL_ALIGNMENT","OFFSET_CPU_UNKNOWN")
    positives.append("offset-from-another-cpu-not-promoted")
    def negative(name, rows, reason):
        try: C.build(rows,{42:12})
        except ValueError as error:
            require(str(error)==reason,"WRONG_NEGATIVE:"+name+":"+str(error))
            negatives.append({"name":name,"reason":reason})
        else: raise ValueError("NEGATIVE_ACCEPTED:"+name)
    c=copy.deepcopy(events);c[2]["vcpu"]=3
    negative("wrong-vcpu-apic",c,"KVM_APIC_BINDING")
    c=copy.deepcopy(events);del c[1]
    negative("missing-entry",c,"MISSING_KVM_ENTRY")
    c=copy.deepcopy(events);del c[2]
    negative("missing-exit",c,"MISSING_KVM_EXIT")
    negative("truncated-final-window",events[:-1],"TRUNCATED_KVM_WINDOW")
    c=copy.deepcopy(events);c[2]["tsc"]=800
    negative("reversed-local-interval",c,"KVM_LOCAL_ORDER")
    for name,edit in (("offset",lambda e:e[0].update(next=101)),
                      ("host-endpoint",lambda e:e[2].update(tsc=951))):
        c=copy.deepcopy(events);edit(c)
        require(report(c)!=r,"CHANGED_INPUT_KEPT_ATTRIBUTION")
        negatives.append({"name":name+"-changes-report","reason":"CORRELATION_CHANGED"})
    p=copy.deepcopy(probe);p["outer_begin"]+=1;p["segments_cycles"]["leading"]-=1;p["segments_cycles"]["envelope"]-=1
    require(report(p=p)!=r,"CHANGED_GUEST_ENDPOINT_KEPT_ATTRIBUTION")
    negatives.append({"name":"guest-endpoint-changes-report","reason":"CORRELATION_CHANGED"})
    control=copy.deepcopy([events[0],*events[5:8]])
    for i,e in enumerate(control):e["byte_end"]=50 if i==0 else 150+i
    kvm=[e for e in events if e["kind"] in ("kvm_entry","kvm_exit")]
    control[0]["cpu"]=8
    state,joined,coverage=C.bounded_window(control,kvm,{42:12},100,200)
    require(C.correlate(probe,120,42,state,joined)["covered_cycles_lower_bound"]==210,"PREWINDOW_SCALAR_OFFSET")
    positives.append("causally-prior-offset-on-another-cpu")
    edge=copy.deepcopy(kvm[1]);edge["tsc"]=800
    tail=copy.deepcopy(kvm[-2]);tail["tsc"]=1500
    state,joined,coverage=C.bounded_window(control,[edge,*kvm,tail],{42:12},100,200)
    require(len(coverage["trimmed_capture_edges"])==2 and C.correlate(probe,120,42,state,joined)["covered_cycles_lower_bound"]==210,"GATED_BOUNDARIES")
    positives.append("gated-incomplete-boundaries-never-charged")
    for name,rows,reason in (("missing-interior-event",kvm[:2]+kvm[3:],"INTERIOR_KVM_EVENT_OMISSION"),
                              ("duplicate-interior-pair",kvm[:2]+[kvm[1]]+[kvm[1]]+kvm[2:],"INTERIOR_KVM_PAIRING")):
        try:C.bounded_window(control,rows,{42:12},100,200)
        except ValueError as error:
            require(str(error)==reason,"WRONG_WINDOW_NEGATIVE");negatives.append({"name":name,"reason":reason})
        else:raise ValueError("WINDOW_NEGATIVE_ACCEPTED")
    changed=copy.deepcopy(control);changed[0]["byte_end"]=120
    state,joined,_=C.bounded_window(changed,kvm,{42:12},100,200)
    require(C.correlate(probe,120,42,state,joined)["status"]=="INSUFFICIENT_LOCAL_ALIGNMENT","LATE_OFFSET_ACCEPTED")
    negatives.append({"name":"offset-after-window-start","reason":"INSUFFICIENT_LOCAL_ALIGNMENT"})
    return {"status":"PASS_LOCAL_CAUSAL_FIXTURES","positive_controls":positives,
            "negative_controls":negatives,"timing_acceptance":False,"new_qemu_boots":0}


if __name__=="__main__":
    print(json.dumps(run(),sort_keys=True))
