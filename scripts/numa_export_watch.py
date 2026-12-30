"""Bound the large topology export without extending any guest service deadline."""
import json
import os
from pathlib import Path
import signal
import subprocess
import time
from numa_verify import require

PROFILE='wide-topology-export-v1'
SECONDS=900
STALL_SECONDS=15
MAX_BYTES=4*1024**2

def command_seconds(meta,payload):
    profile=meta.get('topology_export_profile')
    require(profile in (None,PROFILE),'INTEGRATION_EXPORT_PROFILE')
    if profile:
        require(meta['profile']=='c16-wide-129' and not meta['production'] and meta['cpus']==129,
                'INTEGRATION_EXPORT_ROLE')
    return SECONDS if profile and payload=='cpu topology' else 180

def verify_samples(rows,started,ended,base,seconds,stall_seconds,max_bytes,raw_bytes):
    require(len(rows)>=2 and rows[0]==dict(ns=started,bytes=base) and rows[-1]['ns']==ended,
            'EXPORT_OBSERVATION_BOUNDARIES')
    require(started<ended<started+seconds*10**9,'EXPORT_TOTAL_DEADLINE')
    previous=rows[0];progress=started
    for row in rows[1:]:
        require(set(row)=={'ns','bytes'} and type(row['ns']) is int and type(row['bytes']) is int and
                row['ns']>previous['ns'] and previous['bytes']<=row['bytes']<=raw_bytes and
                0<=row['bytes']-base<=max_bytes,'EXPORT_OBSERVATION_ORDER')
        require(row['ns']-progress<stall_seconds*10**9,'EXPORT_STALLED')
        if row['bytes']>previous['bytes']:progress=row['ns']
        previous=row
    require(rows[-1]['bytes']>base,'EXPORT_EMPTY')

def run(argv,env,log,serial,directory,*,seconds=SECONDS,stall_seconds=STALL_SECONDS,max_bytes=MAX_BYTES,poll_seconds=.5):
    directory.mkdir();started=time.monotonic_ns();base=serial.stat().st_size
    rows=[dict(ns=started,bytes=base)];failure=None;child=None
    with (directory/'progress.jsonl').open('x') as stream:
        stream.write(json.dumps(rows[0])+'\n');stream.flush()
        try:
            child=subprocess.Popen(argv,env=env,stdout=log,stderr=subprocess.STDOUT,start_new_session=True)
            progress=started
            while True:
                now=time.monotonic_ns();size=serial.stat().st_size
                row=dict(ns=now,bytes=size);stream.write(json.dumps(row)+'\n');stream.flush()
                previous=rows[-1];rows.append(row)
                require(now<started+seconds*10**9,'EXPORT_TOTAL_DEADLINE')
                require(now-progress<stall_seconds*10**9,'EXPORT_STALLED')
                require(previous['bytes']<=size and size-base<=max_bytes,'EXPORT_BYTE_LIMIT')
                if size>previous['bytes']:progress=now
                if child.poll() is not None:
                    require(child.returncode==0,'EXPORT_OBSERVER_FAILURE');break
                time.sleep(poll_seconds)
            verify_samples(rows,started,rows[-1]['ns'],base,seconds,stall_seconds,max_bytes,serial.stat().st_size)
        except BaseException as exc:
            failure=str(exc);raise
        finally:
            if child is not None and child.poll() is None:
                os.killpg(child.pid,signal.SIGTERM)
                try:child.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    os.killpg(child.pid,signal.SIGKILL);child.wait(timeout=5)
            result=dict(status='FAIL' if failure else 'PASS',failure=failure,profile=PROFILE,
                argv=argv,exit=child.returncode if child else None,started_ns=started,ended_ns=rows[-1]['ns'],
                start_bytes=base,end_bytes=rows[-1]['bytes'],seconds=seconds,stall_seconds=stall_seconds,
                max_bytes=max_bytes,owned_observer_stopped=child is None or child.poll() is not None)
            (directory/'result.json').write_text(json.dumps(result,indent=2)+'\n')

def verify(directory,raw_bytes,command):
    result=json.loads((directory/'result.json').read_text())
    require(result['status']=='PASS' and result['failure'] is None and result['profile']==PROFILE and
            result['exit']==0 and result['owned_observer_stopped'] and result['seconds']==SECONDS and
            result['stall_seconds']==STALL_SECONDS and result['max_bytes']==MAX_BYTES,'EXPORT_RESULT')
    rows=[json.loads(s) for s in (directory/'progress.jsonl').read_text().splitlines()]
    verify_samples(rows,result['started_ns'],result['ended_ns'],result['start_bytes'],
                   SECONDS,STALL_SECONDS,MAX_BYTES,raw_bytes)
    require(rows[-1]['bytes']==result['end_bytes'] and result['start_bytes']<=command['start_byte_count'] and
            command['end_byte_count']<=result['end_bytes'] and
            result['started_ns']/1e9<=command['trigger_monotonic']<=command['completed_monotonic']<=result['ended_ns']/1e9,
            'EXPORT_COMMAND_BINDING')
    return dict(status='PASS',seconds=SECONDS,stall_seconds=STALL_SECONDS,
                elapsed_seconds=(result['ended_ns']-result['started_ns'])/1e9,
                observed_bytes=result['end_bytes']-result['start_bytes'],samples=len(rows))
