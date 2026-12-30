#!/usr/bin/env python3
"""C11 focal roles and replay over the existing authenticated VM envelope."""
import argparse
import copy
import json
import re
import zlib
from pathlib import Path
import memory_evidence as E
import per_cpu_evidence as V

C3 = ['cpu topology','irq check','lockdiag timing-on','lockdiag stats','taskdiag registry-c3',
      'lockdiag stats','taskmantest check','lockdiag stats','lockdiag timing-off','irq check']
CONTENTION = [command.replace('registry-c3','registry-contention') for command in C3]
READERS = ['cpu topology','irq check','taskdiag rcu-readers','taskdiag rcu','taskdiag rcu-kill',
           'ps','taskmantest check','taskdiag check','mem','irq check']
XAPIC = READERS[:-1]+['killtest all','alloctest census','irq check']
STALL = ['cpu topology','irq check','taskdiag rcu-stall','taskdiag rcu','irq check']


def roles(legacy_registry=False):
    return [dict(name=name,cpus=n,accel=accel,commands=commands,forced=name=='forced-xapic')
            for name,n,accel,commands in [
                ('comparison',8,'kvm',C3 if legacy_registry else CONTENTION),('up',1,'kvm',READERS),
                ('emulated',4,'tcg',READERS),('forced-xapic',4,'kvm',XAPIC),
                ('wide',24,'kvm',READERS),('stall',8,'kvm',STALL)]]


def plan(legacy_registry=False):
    return dict(schema=1,roles=roles(legacy_registry),build=E.identity(E.manifest()),reader=E.sha(Path(__file__)),
        rounds_per_slot=[256,32,64],page_size=4,common_cuts=32,children_per_actor=4,
        issuance='One semaphore turn every 16 renames. All actors report their first operation before the second wave. Only the coordinator polls. All children stay alive until the final installation, then exit by group of four.',
        expected=0,seconds_per_command=180,readers_per_slot=1,irq_per_reader=1,
        stall_ns=2_000_000_000,stall_slot=7,backlog=33,budget=8,
        deadlines_ms=dict(actors=45000,reap=30000,rendezvous=15000,held=10000),
        inherited='The distinct inherited timer, remote and allocator boots supply timer races, remote wake and memory pressure.',
        stop='Every frame and CRC, handler, topology, actual process exit and role-specific checks. No retries.')


def decode(lines):
    rows=[]
    for line in lines:
        if not line.startswith('[RCU]'): continue
        if line.startswith('[RCU][STALL] '): continue
        raw,sep,digest=line.rpartition(' crc=')
        E.require(sep and re.fullmatch('[0-9a-f]{8}',digest) and
                  zlib.crc32(raw.encode('ascii'))==int(digest,16),'RCU_CRC')
        tag,*fields=raw.split()
        r=dict(tag=tag)
        for pair in fields:
            key,value=pair.split('=')
            E.require(key not in r and (value in ('task','sampled') or
                      re.fullmatch(r'0|[1-9][0-9]*',value) and int(value)<2**64),'RCU_FIELD')
            r[key]=int(value) if value.isdecimal() else value
        E.require(r['seq']==1+len(rows) and r['run'] and
                  (not rows or r['run']==rows[0]['run']),'RCU_RECORD_SEQUENCE')
        rows.append(r)
    return rows


def contention(rows,topology,parent=False,*,legacy=False):
    n=len(topology)
    E.require((n==8 if legacy else 0<n<=2048) and len(rows)==3*(n+1),'RCU_C3_POPULATION')
    cpu_tag='[RCU][C3CPU]' if legacy else '[RCU][CONTENTION_CPU]'
    window_tag='[RCU][C3]' if legacy else '[RCU][CONTENTION]'
    identities=set()
    for i,rounds in enumerate((256,32,64)):
        block=rows[i*(n+1):(i+1)*(n+1)]
        for j,r in enumerate(block[:-1]):
            E.require(r['tag']==cpu_tag and r['slot']==j and r['phase']==i
                      and r['apic']==topology[j][0] and r['ids'] and not r['error']
                      and r['done']+r['refused']==rounds and r['done']>0
                      and (i==1 or not r['refused']) and r['births']==(4 if i==2 else 0)
                      and r['reader']==(rounds*5 if parent and i<2 else 0)
                      and r['all']>=r['reader'],'RCU_C3_READER')
            E.require(r['life'] and r['exits']==r['births'],'RCU_C3_EXIT')
            if not i: identities.add(r['ids'])
            else:E.require((r['ids'],r['life'])==(rows[j]['ids'],rows[j]['life']),'RCU_C3_TASK')
            for k in range(4):
                child,life=r['child'+str(k)],r['life'+str(k)]
                E.require((child>0 and life>0) if i==2 else (child==life==0),'RCU_C3_CHILD')
        r=block[-1]
        E.require(r.get('arrived')==n and r.get('issued')==(4*n if i==2 else 0),
                  'RCU_C3_RENDEZVOUS')
        E.require(len(identities)==n and r['tag']==window_tag and r['phase']==i and
                  r['snapshots']+r['refused']==(32 if i==1 else 0) and
                  (i!=1 or r['snapshots']) and (i!=2 or r['acquired']>=n*64),'RCU_C3_WINDOW')
    actors={(r['ids'],r['life']) for r in rows[:n]}
    children={(r['child'+str(k)],r['life'+str(k)]) for r in rows[-n-1:-1] for k in range(4)}
    owners=actors|children
    E.require(len(owners)==len({key[0] for key in owners})==len({key[1] for key in owners})==5*n,
              'RCU_C3_OWNERS')
    return owners


def c3(rows,topology,parent):
    """Exact legacy record names and eight-CPU population for retained captures."""
    return contention(rows,topology,parent,legacy=True)


def contention_retirement(lines,rows,topology,parent=False,*,legacy=False):
    from load_balance_records import retirement
    owners=contention(rows,topology,parent,legacy=legacy)
    proof=retirement(lines,owners,len(topology))
    E.require(len(proof)==5*len(topology),'RCU_C3_RETIREMENT')
    incomplete=[line for line in lines if '[STACK_GUARD][RETIRE]' not in line]
    try:retirement(incomplete,owners,len(topology))
    except ValueError as exc:E.require(str(exc)=='BALANCE_RETIREMENT_POPULATION','RCU_C3_RETIREMENT_CONTROL')
    else:raise ValueError('RCU_C3_ACCEPTED_MISSING_RETIREMENT')
    return proof


def c3_retirement(lines,rows,topology,parent):
    return contention_retirement(lines,rows,topology,parent,legacy=True)


def validate(command,rows,topology,parent=False):
    n=len(topology)
    if command=='taskdiag registry-c3':
        c3(rows,topology,parent)
    elif command=='taskdiag registry-contention':
        contention(rows,topology,parent)
    elif command=='taskdiag rcu-readers':
        E.require(len(rows)==n+1 and len({r['id'] for r in rows[:-1]})==n,'RCU_READER_POPULATION')
        for i,r in enumerate(rows[:-1]):
            E.require(r['tag']=='[RCU][READER]' and r['slot']==i and r['apic']==topology[i][0]
                      and r['id'] and r['lifetime'] and r['irq']==1 and not r['failed'],'RCU_IRQ')
        r=rows[-1]
        E.require(r['tag']=='[RCU][READERS]' and r['cpus']==r['entered']==n and
                  r['callbacks']==33 and r['budget']==8 and r['valid']==1,'RCU_BACKLOG')
    elif command=='taskdiag rcu-kill':
        E.require(len(rows)==1 and rows[0]['tag']=='[RCU][KILL]' and rows[0]['pid']==1 and
                  rows[0]['lifetime'] and rows[0]['status']==66 and rows[0]['valid']==1,'RCU_KILL')
    elif command=='taskdiag rcu-stall':
        E.require(len(rows)==1,'RCU_STALL_POPULATION')
        r=rows[0]
        E.require(r['tag']=='[RCU][HELD]' and r['slot']==7 and r['apic']==topology[7][0]
                  and r['age_ns']>=2_000_000_000 and r['warnings']==1 and r['pending']==128
                  and r['depth'] and r['ack']<r['epoch']<=r['completed'] and r['queued']>=33
                  and r['prior']==0 and r['callbacks']==33 and r['valid']==1,'RCU_RETAIN')
    elif command=='taskdiag rcu':
        E.require(len(rows)==n+1,'RCU_REPORT_POPULATION')
        r=rows[0]
        E.require(r['tag']=='[RCU][STATE]' and r['schema']==1 and r['context']=='task'
                  and r['coherence']=='sampled' and r['participants']==(1<<n)-1 and
                  not (r['pending'] & ~r['participants']) and r['completed']<=r['announced']<=r['requested']
                  and r['claimed']==r['reaped']+r['inflight'] and r['inflight']==r['retired']+r['freeing'],
                  'RCU_DIAGNOSTIC')
        for i,c in enumerate(rows[1:]):
            E.require(c['tag']=='[RCU][CPU]' and c['slot']==i and c['apic']==topology[i][0]
                      and c['submitted']==c['completed']+c['running']+c['queued']
                      and c['submitted']>=c['completed'] and c['sections']>=c['irq'],'RCU_CPU')
    else:E.require(not rows,'RCU_WRONG_COMMAND')


def check(directory,role,parent=False):
    env=V.module('verify-device-mapping-cache').envelope(directory,role['commands'],role['cpus'],
        'rcu-xapic' if role['forced'] else 'normal',role['accel'])
    segment=V.module('verify-memory-observation').FOUNDATION.transaction_segment
    serial=env['serial']
    lines=serial.splitlines()
    if role['forced'] or role['accel']=='tcg':
        E.require(lines.count('[LAPIC] System using XAPIC')==1,'RCU_XAPIC')
    else:E.require(lines.count('[LAPIC] System using X2APIC')==1,'RCU_X2APIC')
    records={}
    for frame in env['commands']:
        E.require(frame['handler_status']==0 and frame['deadline_seconds']==180 and
                  frame['checksum_verified'],'RCU_HANDLER')
        command=frame['payload']
        group=segment(lines,frame)
        rows=decode(group)
        validate(command,rows,env['topology'],parent)
        if command=='taskdiag registry-c3':
            c3_retirement(group,rows,env['topology'],parent)
        elif command=='taskdiag registry-contention':
            contention_retirement(group,rows,env['topology'],parent)
        if rows:
            records[command]=rows
            # A recomputed outer frame alone cannot validate guest semantics.
            reject=copy.deepcopy(rows)
            last=reject[-1]
            if 'valid' in last:last['valid']=0
            elif 'submitted' in last:last['submitted']+=1
            else:reject[0]['reader']+=1
            try:validate(command,reject,env['topology'],parent)
            except ValueError:pass
            else:raise ValueError('RCU_ACCEPTED_MUTATED_ROLE')
    alerts=[line for line in lines if line.startswith('[RCU][STALL]')]
    if role['name']=='stall':
        r=records['taskdiag rcu-stall'][0]
        m=re.fullmatch(r'\[RCU\]\[STALL\] schema=1 generation=(\d+) age_ns=(\d+) pending=128 slot=7 apic=(\d+)',alerts[0])
        E.require(len(alerts)==1 and m and int(m[1])==r['epoch'] and
                  r['age_ns']>=int(m[2])>=2_000_000_000 and int(m[3])==r['apic'] and
                  serial.index(alerts[0])<serial.index('[RCU][HELD]'),'RCU_WARNING')
    else:E.require(not alerts,'RCU_UNEXPECTED_STALL')
    E.require(serial.count('[RCU]')==len(alerts)+sum(map(len,records.values())),'RCU_BOUNDARIES')
    if 'taskdiag rcu-readers' in records:
        E.require(all(r['irq'] for r in records['taskdiag rcu'][1:]),'RCU_INTERRUPT_SECTIONS')
    result=env['result']
    E.require(result['exit_wait_started_ns']<=result['exit_observed_ns']<=result['finished_ns'],'RCU_EXIT')
    return dict(role=role,identity=env['identity'],records=records,alerts=alerts,
                start=result['started_ns'],end=result['finished_ns'],serial=E.sha(directory/'qemu-serial.log'))


def main():
    parser=argparse.ArgumentParser()
    parser.add_argument('mode',choices=['plan','collect','verify','parent'])
    parser.add_argument('root',type=Path)
    parser.add_argument('--legacy-registry',action='store_true',
                        help='Replay retained registry-c3 captures; never collect old command names.')
    args=parser.parse_args()
    E.require(not args.legacy_registry or args.mode in ('verify','parent'),'RCU_LEGACY_REPLAY_ONLY')
    root=args.root.resolve()
    if args.mode=='parent':
        E.require(json.loads((root/'plan.json').read_bytes())['commands']==
                  (C3 if args.legacy_registry else CONTENTION),'RCU_C3_PARENT')
        print(json.dumps(check(root/'guest',roles(args.legacy_registry)[0],True),sort_keys=True))
        return
    V.module('reschedule-ipi').inherited()
    if args.mode=='plan':
        root.mkdir(parents=True)
        E.write(root/'plan.json',plan(args.legacy_registry))
        return
    E.require(json.loads((root/'plan.json').read_text())==plan(args.legacy_registry),'RCU_PLAN')
    candidate=root.parent/'candidates/selftest'
    cid=E.verify_candidate(json.loads((candidate/'candidate.json').read_text()),
                           json.loads((candidate/'build-receipt.json').read_text()))
    results=[]
    for role in roles(args.legacy_registry):
        folder=root/'boots'/role['name']
        if args.mode=='collect':
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(folder),'--candidate',str(candidate),
                  '--machine','q35','--accel',role['accel'],'--smp',str(role['cpus']),
                  '--serial-backend','file','--settle-serial']
            if role['forced']:argv+=['--control-profile','xapic']
            for command in role['commands']:argv+=['--command',command]
            V.module('memory-observation-gate').run(root,role['name'],argv)
        result=check(folder,role)
        E.require(result['identity']['candidate_id']==cid and
                  all(prev['end']<result['start'] and all(prev['identity'][k]!=result['identity'][k]
                      for k in ('boot_id','vm_id')) for prev in results),'RCU_UNIQUE_BOOT')
        results.append(result)
    E.require({p.name for p in (root/'boots').iterdir()}=={r['name'] for r in roles()},'RCU_ROLES')
    if args.mode=='collect':E.write(root/'results.json',results)
    E.require(json.loads((root/'results.json').read_text())==results,'RCU_REPLAY')
    print('PASS RCU',len(results),'boots',sum(len(r['role']['commands']) for r in results),'commands')


if __name__=='__main__':
    main()
