#!/usr/bin/env python3
"""Actual collector: a reboot cannot replace an earlier rejected boot."""
import os
from pathlib import Path
import tempfile
import per_cpu_evidence as V
import memory_evidence as E


def run():
    collector=V.module('foundation-qemu');marker='[BOOT][RUNTIME_READY] PASS cpus=8/8'
    rows=[]
    with tempfile.TemporaryDirectory(prefix='boot-panic-boundary-') as temporary:
        path=Path(temporary)/'serial.log'
        cases=(('clean',marker+'\n',True,'PASS'),
               ('panic-before-marker','[PANIC][REASON] text=fixture\n'+marker+'\n',True,'UNEXPECTED_PANIC'),
               ('panic-without-marker','[PANIC][OWNER] cpu_id=0\n',True,'UNEXPECTED_PANIC'),
               ('reboot-does-not-erase','[PANIC][REASON] text=first\nreboot\n'+marker+'\n',True,'UNEXPECTED_PANIC'),
               ('diagnostic-substring','description of [PANIC] vocabulary\n'+marker+'\n',True,'PASS'),
               ('legacy-interface','[PANIC][REASON] text=historical\n'+marker+'\n',False,'PASS'))
        for name,raw,enabled,expected in cases:
            path.write_text(raw);before=path.read_bytes()
            proof=collector.wait_for_ready(path,marker,1,os.getpid(),enabled)
            E.require(proof['status']==expected and path.read_bytes()==before,'BOOT_PANIC_BOUNDARY: '+name)
            if expected=='UNEXPECTED_PANIC':
                E.require(proof['first_failure_line']==1 and proof['first_failure']==raw.splitlines()[0],
                          'BOOT_PANIC_FIRST_CAUSE')
            rows.append(dict(name=name,status=expected,raw_sha256=E.sha(path)))
    marker='[PANIC][DUMP_END] status=complete channel=serial'
    frame_cases=[]
    for name,lines,start,schema,enabled,expected in (
        ('ordinary-panic',[marker],0,1,True,True),
        ('reboot-after-panic',[marker,'[BOOT][RUNTIME_READY] PASS'],0,1,True,True),
        ('deliberate-terminal',[marker],0,28,True,False),
        ('before-frame',[marker,'[HARNESS][BEGIN] seq=1'],1,1,True,False),
        ('incomplete-dump',['[PANIC][REASON] text=test'],0,1,True,False),
        ('legacy-frame',[marker],0,1,False,False)):
        E.require(collector.unexpected_frame_panic(lines,start,schema,enabled)==expected,
                  'FRAME_PANIC_BOUNDARY: '+name)
        frame_cases.append(dict(name=name,rejected=expected,lines=lines,start=start,schema=schema,enabled=enabled))
    return dict(status='PASS',cases=rows,frame_cases=frame_cases,guest_boots=0,
                authority='Explicit successor collector option; the legacy API remains distinguishable and confers no current boot credit.')


if __name__=='__main__':print(E.canonical(run()).decode(),end='')
