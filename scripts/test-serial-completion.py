#!/usr/bin/env python3
"""Exercise the real collector's bounded serial completion, without a VM."""
import json
from pathlib import Path
import tempfile
import memory_evidence as E
import per_cpu_evidence as V


def run():
    collector=V.module('memory-qemu');cases=[]
    def case(name,initial,updates,deadline,expected):
        with tempfile.TemporaryDirectory(prefix='serial-completion-') as temporary:
            path=Path(temporary)/'serial.log';path.write_bytes(initial)
            clock=[0.0];pending=list(updates);last=[initial]
            def sleep(duration):
                clock[0]+=duration
                while pending and pending[0][0]<=clock[0]:
                    _,data=pending.pop(0);path.write_bytes(data);last[0]=data
            try:
                result=collector.settle_serial(path,deadline,now=lambda:clock[0],sleep=sleep)
            except ValueError as error:
                E.require(expected=='REJECT' and str(error)==
                    'serial completion did not fit the last command deadline','SERIAL_WRONG_REJECTION')
                result={'status':'REJECTED_ORIGINAL_DEADLINE'}
            else:
                E.require(expected=='PASS' and result['quiet_seconds']>=0.5 and
                    result['completed_monotonic']<deadline and result['appended_bytes']==result['guest_pauses']==0,
                    'SERIAL_COMPLETION_ORACLE')
            E.require(path.read_bytes()==last[0],'SERIAL_COMPLETION_CHANGED_BYTES')
            cases.append({'name':name,'result':result})
    case('already-complete',b'complete\n',[],1,'PASS')
    case('producer-finishes',b'partial',[(0.2,b'partial complete\n')],1,'PASS')
    case('new-record-restarts-quiet',b'first\n',[(0.4,b'first\nsecond\n')],1.2,'PASS')
    case('partial-remains-visible',b'partial',[],0.6,'REJECT')
    case('empty-is-not-complete',b'',[],0.6,'REJECT')
    case('deadline-already-expired',b'complete\n',[],0,'REJECT')
    case('continuous-output-is-not-quiescent',b'first\n',
         [(i/10,(str(i)+'\n').encode()) for i in range(1,10)],1,'REJECT')
    return {'status':'PASS','cases':cases,'collector_sha256':E.sha(Path(collector.__file__)),
            'test_sha256':E.sha(Path(__file__)),'new_vm_boots':0,'guest_pauses':0,
            'authority':'Actual collector logic; injected clock and producer file updates only.'}


if __name__=='__main__':print(json.dumps(run(),sort_keys=True))
