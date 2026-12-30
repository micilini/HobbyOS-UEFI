#!/usr/bin/env python3
"""Reproduce the host observer race from retained picocom and bridge streams."""
import argparse
import hashlib
import json
from pathlib import Path
import tempfile
import per_cpu_evidence
from serial_session import require

collector=per_cpu_evidence.module('test-serial-qemu')


def run(capture,out):
    out.mkdir(parents=True,exist_ok=False)
    screen=(capture/'screen.bin').read_bytes()
    raw=(capture/'bridge/rx.bin').read_bytes()
    events=json.loads((capture/'events.json').read_text())
    send=next(e for e in events if e['kind']=='human' and e['index']==2)
    require(send['tx']==b'mem\r'.hex(),'PROMPT_COMMAND')
    a,b=send['screen_bytes'],send['uart_bytes']
    prompt=b'hobby> '
    x=screen.index(prompt,a)+len(prompt)
    y=raw.index(prompt,b)+len(prompt)
    require(screen[a:x]==raw[b:y] and raw[b:y].startswith(b'mem\r\n') and
            b'Memory Statistics' in raw[b:y] and b'[SERIAL] status=0 lost=0 completed=2\r\n' in raw[b:y],
            'PROMPT_REPLY')
    def samples(path,kind):
        for line in path.read_text().splitlines():
            row=line.split()
            if kind and row[1]!=kind:continue
            yield int(row[0]),int(row[-2])+int(row[-1])
    displayed=next(ns for ns,end in samples(capture/'screen.tsv',None) if end>=x)
    rows=list(samples(capture/'bridge/events.tsv','rx'))
    recorded=next(ns for ns,end in rows if end>=y)
    previous=max(end for ns,end in rows if ns<=displayed)
    require(send['ns']<displayed<recorded and raw[b:previous]==b'mem\r\n','PROMPT_FLUSH_ORDER')
    with tempfile.TemporaryDirectory(dir=out) as folder:
        s=Path(folder)/'screen';r=Path(folder)/'uart'
        for i,(length_s,length_r,expected) in enumerate(((a,b,False),(x,previous,False),(a,y,False),
                (x,y-1,False),(x-1,y,False),(x,y,True))):
            s.write_bytes(screen[:length_s]);r.write_bytes(raw[:length_r])
            require(collector.human_prompt(s,r,a,b)==expected,'PROMPT_GATE '+str(i))
        require(collector.human_prompt(s,r,0,0),'PROMPT_INITIAL')
        r.write_bytes(raw[:previous])
        try:collector.wait_for(lambda:collector.human_prompt(s,r,a,b),'PROMPT',timeout=0)
        except TimeoutError as exc:require(str(exc)=='PROMPT','PROMPT_TIMEOUT_CAUSE')
        else:raise ValueError('PROMPT_TIMEOUT_ACCEPTED')
    files=['screen.tsv','screen.bin','events.json','bridge/events.tsv','bridge/rx.bin','bridge/tx.bin']
    result=dict(status='PASS',guest_credit=False,screen_observed_ns=displayed,rx_observed_ns=recorded,
        gap_ns=recorded-displayed,at_screen_prompt_bytes=previous-b,complete_reply_bytes=y-b,
        incomplete_refusals=5,timeout_refusals=1,original_status='FAIL',
        inputs={p:hashlib.sha256((capture/p).read_bytes()).hexdigest() for p in files})
    (out/'result.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result,sort_keys=True))


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--capture',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    args=p.parse_args();run(args.capture,args.output)
