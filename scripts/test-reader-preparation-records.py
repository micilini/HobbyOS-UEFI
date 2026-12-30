#!/usr/bin/env python3
"""Challenge integrity, population, mapping coverage and the original 15 s bound."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import zlib
import reader_preparation_evidence as reader
from numa_verify import require

def controls(directory):
    meta=json.loads((directory/'launch.json').read_text())
    require(reader.selected(meta),'READER_CONTROL_SOURCE')
    raw=(directory/'qemu-serial.log').read_bytes()
    matches=[json.loads(line) for line in (directory/'commands.jsonl').read_text().splitlines()]
    matches=[r for r in matches if r['payload']=='taskdiag rcu-readers']
    require(len(matches)==1 and matches[0]['handler_status']==0 and matches[0]['observer_status']=='COMPLETED'
            and matches[0]['deadline_seconds']==180,'READER_CONTROL_HANDLER')
    cmd=matches[0]
    segment=raw[cmd['start_byte_count']:cmd['end_byte_count']]
    topology={int(s):(int(apic),role.decode()) for s,apic,role in re.findall(
        rb'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)',raw)}
    positive=reader.verify(segment,topology)
    scope=positive['export'];body=segment[scope['body_start']:scope['body_end']]
    refused={}
    for name,change in [('no-profile',dict(reader_preparation_profile=None)),
                        ('wrong-profile',dict(reader_preparation_profile='experimental')),
                        ('old-profile',dict(source_files={**meta['source_files'],'kernel/src/core/rcu_test.c':reader.PREVIOUS})),
                        ('foreign-stack',dict(source_files={**meta['source_files'],'kernel/src/memory/kernel_stack.c':'0'*64}))]:
        try:reader.selected(dict(meta,**change))
        except ValueError as exc:
            require(str(exc)=='READER_PROFILE','READER_PROFILE_CAUSE')
            refused[name]=str(exc)
        else:raise ValueError('READER_PROFILE_ESCAPED '+name)
    def challenge(name,data,cause):
        try:reader.verify(data,topology)
        except ValueError as exc:
            require(str(exc)==cause,f'READER_CAUSE {name} {exc}')
            refused[name]=dict(cause=cause,sha256=hashlib.sha256(data).hexdigest())
        else:raise ValueError('READER_MUTATION_ESCAPED '+name)
    def alter(source,tag,key,new):
        row=next(line for line in source.splitlines() if line.startswith(tag))
        payload=row.split(b' crc=')[0]
        edited,n=re.subn(b' '+key+b'=[^ ]+',b' '+key+b'='+str(new).encode(),payload)
        require(n==1 and edited!=payload,'READER_CONTROL_CHANGE '+key.decode())
        fixed=edited+f' crc={zlib.crc32(edited):08x}'.encode()
        return source.replace(row,fixed,1)
    def envelope(changed):
        end=segment[scope['body_end']:scope['end']]
        end=re.sub(rb'(bytes|exported)=\d+',lambda m:m[1]+b'='+str(len(changed)).encode(),end)
        end=re.sub(rb'crc=[0-9a-f]{8}',f'crc={zlib.crc32(changed):08x}'.encode(),end)
        return segment[:scope['body_start']]+changed+end+segment[scope['end']:]
    batch=b'[STACK_GUARD][BATCH]';retire=b'[STACK_GUARD][RETIRE]'
    worker=b'[RCU][READER]';summary=b'[RCU][READERS]'
    n=len(topology)
    for key,value,cause in [('count',n-1,'ACK'),('acknowledgements',n-1,'ACK'),
            ('targets',n-1,'ACK'),('request',0,'ACK'),('elapsed_ns',10**9,'ACK'),
            ('first','ffffe00000001000','INTERVAL'),('end','ffffe00000005000','INTERVAL')]:
        challenge('batch-'+key,envelope(alter(body,batch,key.encode(),value)),'READER_'+cause)
    for key,value,cause in [('generation',0,'OWNER'),('request',positive['request'],'ACK'),
                             ('physical','0000000000000001','BACKING'),('acknowledged','0','ACK')]:
        challenge('retire-'+key,envelope(alter(body,retire,key.encode(),value)),'READER_RETIRE_'+cause if cause!='BACKING' else 'READER_BACKING')
    last=next(line for line in reversed(body.splitlines()) if line.startswith(retire))
    challenge('lost-retirement',envelope(body.replace(last,b'',1)),'READER_RETIRE_COUNT')
    challenge('truncated-export',segment[:scope['body_end']-1],'DEFER_ENVELOPE_POPULATION')
    challenge('broken-crc',envelope(body.replace(b'count=',b'counT=',1)),'READER_STACK_CRC')
    run=int(re.search(rb'\[RCU\]\[READERS\] seq=\d+ run=(\d+)',segment)[1])
    for tag,key,value,cause in [(summary,'ready',n-1,'SCHEMA'),(summary,'released_ns',run-1,'RELEASE'),
            (summary,'released_ns',run+reader.LIMIT_NS,'RELEASE'),(worker,'rendezvous_ns',run+reader.LIMIT_NS,'RENDEZVOUS'),
            (worker,'rendezvous_ns',run-1,'RENDEZVOUS'),(worker,'generation',0,'STACKS'),
            (worker,'stack',8191,'STACKS')]:
        challenge(key+'-'+str(value),alter(segment,tag,key.encode(),value),'READER_'+cause)
    return dict(status='PASS',positive=positive,refused=refused,sha256=hashlib.sha256(segment).hexdigest())

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--native',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args()
    result=controls(a.native)
    with a.output.open('x') as f:json.dump(result,f,indent=2);f.write('\n')
    print(json.dumps(dict(status='PASS',refusals=len(result['refused']),positive=result['positive'])))
