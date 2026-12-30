"""Bind the simultaneous RCU rendezvous to the new mapping and its retirements."""
import json
from pathlib import Path
import re
import zlib
from numa_verify import require
from serial_defer_evidence import validate_scope
import rcu_guests

PROFILE = 'reader-stack-batch-v1'
PREVIOUS = 'b1adba671610aefc936f2aa18e7ddb8efc5a05e29dfb4f6b27a8993ee804fd56'
LIMIT_NS = 15_000_000_000
STACK_REGION = 0xffffe00000000000
READER = set('tag seq run slot apic id lifetime irq failed stack generation rendezvous_ns'.split())
SUMMARY = set('tag seq run cpus entered callbacks budget valid ready released_ns'.split())
BATCH = re.compile(r'\[STACK_GUARD\]\[BATCH\] count=(\d+) first=([0-9a-f]{16}) end=([0-9a-f]{16}) '
                   r'request=(\d+) targets=(\d+) acknowledgements=(\d+) elapsed_ns=(\d+) status=COMPLETE')
RETIRE = re.compile(r'\[STACK_GUARD\]\[RETIRE\] slot=(\d+) generation=(\d+) task=(\d+) lifecycle=(\d+) '
                    r'base=([0-9a-f]{16}) physical=([0-9a-f]{16}) bytes=16384 request=(\d+) '
                    r'requested=([0-9a-f]+) acknowledged=([0-9a-f]+) status=COMPLETE')

def selected(meta):
    path='kernel/src/core/rcu_test.c'
    source=meta['source_files'].get(path)
    choice=meta.get('reader_preparation_profile')
    if source==PREVIOUS:
        require(choice is None,'READER_PROFILE')
        return False
    current=json.loads(Path(__file__).with_name('numa-integration-runtime.json').read_text())['files']
    require(choice==PROFILE and all(meta['source_files'].get(p)==current[p] for p in
            (path,'kernel/src/memory/kernel_stack.c','kernel/src/core/scheduler.c',
             'kernel/src/core/lock_graph.c','kernel/src/memory/kernel_stack.h','kernel/src/core/scheduler.h')),
            'READER_PROFILE')
    return True

def parse(line,pattern):
    body,sep,crc=line.rpartition(' crc=')
    require(sep and re.fullmatch('[0-9a-f]{8}',crc) and zlib.crc32(body.encode())==int(crc,16),
            'READER_STACK_CRC')
    row=pattern.fullmatch(body)
    require(row,'READER_STACK_FORMAT')
    return row

def verify(raw,topology):
    scope=validate_scope(raw,session=2)
    n=len(topology)
    lines=raw.decode('ascii').splitlines()
    rows=rcu_guests.decode(lines)
    rcu_guests.validate('taskdiag rcu-readers',rows,topology)
    summary=rows[-1]
    require(set(summary)==SUMMARY and summary['ready']==n and all(set(r)==READER for r in rows[:-1]),
            'READER_SCHEMA')
    start=summary['run'];release=summary['released_ns']
    require(0<start<=release<start+LIMIT_NS<2**64,'READER_RELEASE')
    require(all(release<=r['rendezvous_ns']<start+LIMIT_NS for r in rows[:-1]),'READER_RENDEZVOUS')
    require(raw.find(b'[RCU][READER]')>=scope['end'],'READER_BODY_ORDER')
    body=raw[scope['body_start']:scope['body_end']].decode('ascii').splitlines()
    batch='[STACK_GUARD][BATCH]';retire='[STACK_GUARD][RETIRE]'
    records=[s for s in body if batch in s or retire in s]
    require(raw.count(batch.encode())==1 and records and records[0].startswith(batch) and
            raw.count(retire.encode())==len(records)-1 and b'[STACK_GUARD][ALLOC]' not in raw,
            'READER_BATCH_ORDER')
    b=parse(records[0],BATCH)
    first,end=int(b[2],16),int(b[3],16)
    request=int(b[4]);duration=int(b[7])
    require(int(b[1])==int(b[5])==int(b[6])==n and 0<request<2**64 and
            0<duration<1_000_000_000 and duration<=release-start,'READER_ACK')
    owners={(r['id'],r['lifetime']):(r['stack'],r['generation']) for r in rows[:-1]}
    slots={s for s,g in owners.values()}
    require(len(owners)==len(slots)==len({life for _,life in owners})==n and
            all(8192<=s<8192+1536 and 0<g<2**64 for s,g in owners.values()),'READER_STACKS')
    def address(slot):return STACK_REGION+slot*65536+4096
    require(first==address(min(slots)) and end==address(max(slots))+16384,'READER_INTERVAL')
    seen=set();requests=set();physical=set()
    for line in records[1:]:
        r=parse(line,RETIRE)
        owner=int(r[3]),int(r[4])
        if owner not in owners:continue
        slot,gen=int(r[1]),int(r[2])
        require(owner not in seen and owners[owner]==(slot,gen) and int(r[5],16)==address(slot),
                'READER_RETIRE_OWNER')
        ticket=int(r[7]);base=int(r[6],16)
        require(request<ticket<2**64 and ticket not in requests and
                int(r[8],16)==int(r[9],16)==(1<<min(32,n))-1,'READER_RETIRE_ACK')
        pages=set(range(base,base+16384,4096))
        require(0<base and base%4096==0 and base+16384<=1<<48 and not physical&pages,'READER_BACKING')
        physical.update(pages);requests.add(ticket);seen.add(owner)
    require(seen==set(owners),'READER_RETIRE_COUNT')
    return dict(profile=PROFILE,cpus=n,request=request,request_ns=duration,release_ns=release-start,
                rendezvous_ns=max(r['rendezvous_ns'] for r in rows[:-1])-start,
                retired=len(seen),export=scope)
