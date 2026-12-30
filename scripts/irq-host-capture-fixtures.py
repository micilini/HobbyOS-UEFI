#!/usr/bin/env python3
"""Transport negatives exercise raw bytes and kernel loss counters independently."""
import copy
import gzip
import importlib.util
import json
from pathlib import Path
import tempfile


def run():
    spec=importlib.util.spec_from_file_location("capture_audit",Path(__file__).with_name("irq-host-capture-audit.py"))
    audit=importlib.util.module_from_spec(spec);spec.loader.exec_module(audit)
    positives,negatives=[],[]
    raw=b"worker-42 [002] d..2. 1000: kvm_entry: vcpu 12, rip 0xffffffff80100000 intr_info 0x00000000 error_code 0x00000000\n"
    before="entries: 0\noverrun: 0\ncommit overrun: 0\ndropped events: 0\nread events: 0\n"
    after=before.replace("read events: 0","read events: 1")
    receipt=dict(trace_enabled=True,raw_bytes=len(raw),stop_cause=None,
        global_configuration_unchanged=True,instance_removed=True)
    with tempfile.TemporaryDirectory(prefix="host-capture-fixtures-") as scratch:
        root=Path(scratch)
        def write(r=receipt,data=raw,stats=after):
            for name,value in (("capture.json",r),("stats-before.json",{"cpu2":before}),("stats-after.json",{"cpu2":stats})):
                (root/name).write_text(json.dumps(value))
            with gzip.open(root/"host-trace.txt.gz","wb") as stream:stream.write(data)
            return audit.audit(root)
        result=write()
        assert result["status"]=="TRANSPORT_ONLY_NO_CAUSAL_CLAIM" and not result["causal_attribution"] and not result["timing_acceptance"]
        positives.append("complete-transport-never-authorizes-causality")
        control=write(dict(receipt,trace_enabled=False))
        assert control["status"]=="UNTRACED_CONTROL"
        positives.append("untraced-control-remains-untraced")
        for name,r,data,stats in (
            ("byte-bound",dict(receipt,stop_cause="RAW_BYTE_LIMIT"),raw,after),
            ("kernel-overrun",receipt,raw,after.replace("overrun: 0","overrun: 1",1)),
            ("omitted-raw-event",dict(receipt,raw_bytes=0),b"",after),
            ("duplicate-raw-event",dict(receipt,raw_bytes=2*len(raw)),raw+raw,after),
            ("truncated-record",dict(receipt,raw_bytes=len(raw)-1),raw[:-1],after),
            ("lost-marker",dict(receipt,raw_bytes=27),b"CPU: 2 [LOST 12345 EVENTS]\n",after)):
            if name=="lost-marker":r["raw_bytes"]=len(data)
            result=write(r,data,stats)
            assert result["status"]=="BLOCKED_TRACE_COVERAGE" and not result["causal_attribution"]
            negatives.append(name)
        try:write(dict(receipt,raw_bytes=len(raw)+1))
        except ValueError as error:assert str(error)=="CONTINUOUS_RAW_BYTES"
        else:raise AssertionError("changed-byte-count-accepted")
        negatives.append("changed-byte-count")
    return {"status":"PASS_CAPTURE_AUDIT_FIXTURES","positive_controls":positives,
        "negative_controls":negatives,"timing_acceptance":False,"new_qemu_boots":0}


if __name__=="__main__":print(json.dumps(run(),sort_keys=True))
