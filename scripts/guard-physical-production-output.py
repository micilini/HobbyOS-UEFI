#!/usr/bin/env python3
"""Complete production output before releasing an already-running old waiter.

Only the identified ordinary-UID series supervisor is paused. Its separate
serial capture keeps running. No device is opened and no byte is transmitted.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import time
from physical_production_input import wait_cpu_query


def read(path): return json.loads(path.read_text())
def sha(data): return hashlib.sha256(data).hexdigest()
def save(path, value):
    with path.open('x') as f:
        json.dump(value,f,indent=2);f.write('\n');f.flush();os.fsync(f.fileno())


def process(pid):
    root=Path('/proc')/str(pid)
    fields=(root/'stat').read_text().rsplit(')',1)[1].split()
    return dict(start_ticks=int(fields[19]),state=fields[0],uid=(root/'status').stat().st_uid,
                argv=[v.decode() for v in (root/'cmdline').read_bytes().split(b'\0') if v])


def run(args):
    series=args.series.resolve();base=series.parent;folder=series/'12-production'
    plan=read(series/'plan.json');request=read(folder/'human-cpu-request.json')
    capture=read(folder/'capture/pid.json');ready=read(folder/'capture/ready.json')
    raw=folder/'capture/boot.log';offset=request['after_bytes'];pid=args.runner_pid
    expected=['/usr/bin/python3','-B',str(base/'collector/scripts/run-grub-workloads-physical.py'),
              '--plan',str(base/'physical-plan.json'),'--output',str(series)]
    initial=process(pid)
    assert initial['uid']==os.getuid() and initial['argv']==expected and initial['state']!='T'
    assert request['command']=='cpu' and plan['order'][-1]=='production'
    assert ready['picocom']==capture['picocom']!=pid and capture['supervisor']!=pid
    assert process(capture['picocom'])['start_ticks']==capture['proc_start_ticks']
    assert raw.stat().st_ino==capture['log_inode'] and not (folder/'capture/exit.json').exists()
    assert not (folder/'capture/request-stop').exists()
    data=raw.read_bytes()
    source=plan['source_ids']['production']
    assert (f'[BOOT][IMAGE] schema=2 profile=production source={source} rx=0').encode() in data
    assert b'[BOOT][RUNTIME_READY] PASS cpus=24/24' in data
    assert b'[CPU_TOPOLOGY][SUMMARY]' not in data[offset:]
    args.output.mkdir(parents=True,exist_ok=False)
    record=dict(runner_pid=pid,runner=initial,picocom=capture['picocom'],request=request,
                source_id=source,raw_inode=capture['log_inode'],raw_bytes_before=len(data),
                raw_prefix_sha256=sha(data),started_ns=time.monotonic_ns(),
                serial_opened=False,serial_transmitted=False,kernel_changed=False)
    stopped=False;success=False
    def interrupted(signum,frame): raise RuntimeError('guard signal '+str(signum))
    for s in (signal.SIGINT,signal.SIGTERM):signal.signal(s,interrupted)
    def same_runner():
        try:return process(pid)['start_ticks']==initial['start_ticks']
        except (FileNotFoundError,ProcessLookupError):return False
    def capture_alive():
        return same_runner() and process(pid)['state']=='T' and \
            process(capture['picocom'])['start_ticks']==capture['proc_start_ticks'] and \
            not (folder/'capture/exit.json').exists()
    try:
        os.kill(pid,signal.SIGSTOP);stopped=True
        deadline=time.monotonic()+2
        while process(pid)['state']!='T':
            assert time.monotonic()<deadline;time.sleep(.01)
        assert capture_alive()
        record['paused_ns']=time.monotonic_ns()
        save(args.output/'started.json',dict(status='PRODUCTION_OUTPUT_GUARD_READY',**record))
        print('PRODUCTION_OUTPUT_GUARD_READY',flush=True)
        # Human input has its existing capture lifetime, not the export budget.
        human_deadline=time.monotonic()+10800
        while b'[CPU_TOPOLOGY][SUMMARY]' not in raw.read_bytes()[offset:]:
            assert capture_alive() and time.monotonic()<human_deadline
            time.sleep(.05)
        data=wait_cpu_query(raw.read_bytes,capture_alive,offset)
        record.update(completed_ns=time.monotonic_ns(),complete_cpu_rows=24,
                      raw_bytes_at_completion=len(data),complete_prefix_sha256=sha(data),
                      status='PASS_PRODUCTION_CPU_BOUNDARY_GUARD')
        save(args.output/'result.json',record)
        success=True
    except BaseException as error:
        save(args.output/'failure.json',dict(cause=repr(error),**record))
        raise
    finally:
        if stopped and same_runner():
            if not success:os.kill(pid,signal.SIGINT)
            os.kill(pid,signal.SIGCONT)
    print('PRODUCTION_OUTPUT_COMPLETE_SUPERVISOR_RELEASED',flush=True)


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--series',required=True,type=Path)
    parser.add_argument('--runner-pid',required=True,type=int)
    parser.add_argument('--output',required=True,type=Path)
    run(parser.parse_args())
