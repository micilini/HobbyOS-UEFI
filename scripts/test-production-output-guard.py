#!/usr/bin/env python3
"""No-device process test: logger continues while the old waiter is paused."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import time

PARENT = r'''
from pathlib import Path
import argparse,json,subprocess,sys,time,os
p=argparse.ArgumentParser();p.add_argument('--plan');p.add_argument('--output');a=p.parse_args()
plan=json.loads(Path(a.plan).read_text());series=Path(a.output);base=series.parent
folder=series/'12-production';capture=folder/'capture';capture.mkdir(parents=True)
raw=Path(plan['test_wire']).read_bytes();offset=raw.index(b'[CPU_TOPOLOGY][SUMMARY]')
(capture/'boot.log').write_bytes(raw[:offset]);(base/'query.bin').write_bytes(raw[offset:])
child=subprocess.Popen([sys.executable,'-B',str(base/'writer.py')])
ticks=int(Path('/proc',str(child.pid),'stat').read_text().rsplit(')',1)[1].split()[19])
def save(p,v):p.write_text(json.dumps(v))
save(series/'plan.json',plan)
save(capture/'pid.json',dict(supervisor=child.pid,picocom=child.pid,proc_start_ticks=ticks,log_inode=(capture/'boot.log').stat().st_ino))
save(capture/'ready.json',dict(picocom=child.pid))
save(folder/'human-cpu-request.json',dict(command='cpu',after_bytes=offset))
while b'[CPU_TOPOLOGY][SUMMARY]' not in (capture/'boot.log').read_bytes()[offset:]:time.sleep(.01)
time.sleep(.5)
(base/'observed.bin').write_bytes((capture/'boot.log').read_bytes())
if child.poll() is None:child.terminate()
child.wait()
'''
WRITER = r'''
from pathlib import Path
import time
b=Path(__file__).resolve().parent
while not (b/'type-cpu').exists():time.sleep(.01)
query=(b/'query.bin').read_bytes();end=query.index(b'\n')+1
with (b/'physical-01/12-production/capture/boot.log').open('ab',buffering=0) as f:
 f.write(query[:end])
 for i in range(end,len(query),576):time.sleep(.05);f.write(query[i:i+576])
'''


def run(wire,output):
    from physical_production_input import cpu_query_complete
    output.mkdir(parents=True,exist_ok=False);rows=[]
    expected=wire.read_bytes();offset=expected.index(b'[CPU_TOPOLOGY][SUMMARY]')
    for guarded in (False,True):
        base=output/('guarded' if guarded else 'legacy');(base/'collector/scripts').mkdir(parents=True)
        runner=base/'collector/scripts/run-grub-workloads-physical.py';runner.write_text(PARENT)
        (base/'writer.py').write_text(WRITER)
        plan=dict(order=['production'],source_ids=dict(production='2f8250f144642c1a'),test_wire=str(wire))
        (base/'physical-plan.json').write_text(json.dumps(plan))
        series=base/'physical-01';series.mkdir()
        argv=['/usr/bin/python3','-B',str(runner),'--plan',str(base/'physical-plan.json'),'--output',str(series)]
        parent=subprocess.Popen(argv,start_new_session=True,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        guard=None
        try:
            deadline=time.monotonic()+5
            while not (series/'12-production/human-cpu-request.json').exists():
                assert parent.poll() is None and time.monotonic()<deadline;time.sleep(.01)
            if guarded:
                command=[sys.executable,'-B',str(Path(__file__).with_name('guard-physical-production-output.py')),
                         '--series',str(series),'--runner-pid',str(parent.pid),'--output',str(base/'guard')]
                wrong=command.copy()
                child_pid=json.loads((series/'12-production/capture/pid.json').read_text())['picocom']
                wrong[wrong.index('--runner-pid')+1]=str(child_pid)
                refusal=subprocess.run(wrong,capture_output=True,timeout=5)
                (base/'wrong-process.err').write_bytes(refusal.stderr)
                assert refusal.returncode!=0 and b'AssertionError' in refusal.stderr
                assert not (base/'guard').exists() and parent.poll() is None
                guard=subprocess.Popen(command,stdout=subprocess.PIPE,stderr=subprocess.PIPE)
                deadline=time.monotonic()+5
                while not (base/'guard/started.json').exists():
                    assert guard.poll() is None and time.monotonic()<deadline;time.sleep(.01)
                assert Path('/proc',str(parent.pid),'stat').read_text().rsplit(')',1)[1].split()[0]=='T'
            (base/'type-cpu').touch()
            if guard:
                stdout,stderr=guard.communicate(timeout=20)
                (base/'guard.out').write_bytes(stdout);(base/'guard.err').write_bytes(stderr)
                assert guard.returncode==0,stderr
            stdout,stderr=parent.communicate(timeout=5)
            (base/'parent.out').write_bytes(stdout);(base/'parent.err').write_bytes(stderr)
            assert parent.returncode==0,stderr
            observed=(base/'observed.bin').read_bytes()
            complete=cpu_query_complete(observed,offset)
            assert complete==guarded
            if guarded:assert observed==expected
            rows.append(dict(guarded=guarded,complete=complete,bytes=len(observed),
                sha256=hashlib.sha256(observed).hexdigest(),serial_opened=False))
        finally:
            if guard and guard.poll() is None:guard.terminate();guard.wait(timeout=5)
            if parent.poll() is None:
                os.killpg(parent.pid,signal.SIGCONT);os.killpg(parent.pid,signal.SIGTERM);parent.wait(timeout=5)
    report=dict(status='PASS_PRODUCTION_OUTPUT_GUARD_PROCESS_CONTROL',cases=rows,
                source_sha256=hashlib.sha256(expected).hexdigest(),wrong_process_refused_before_signal=True,
                new_physical_execution=False)
    (output/'receipt.json').write_text(json.dumps(report,indent=2)+'\n');print(json.dumps(report,indent=2))


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--raw',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True);a=p.parse_args();run(a.raw.resolve(),a.output.resolve())
