"""Independent checks on the 4 C11.5 R1 launch identities, hardware reads and serial captures."""
import json
import re
from pathlib import Path
import subprocess
from serial_topology import verify_topology
from serial_session import encode, boot_hello, digest, read, replay, require

SHELL = b'[SHELL] Shell thread started (waiting for events)'
LOCAL = b'[MEM][SUMMARY] PASS'
HUMAN = [(b'help\r', b'Available Commands:'), (b'mem\r', b'Memory Statistics'),
         (b'cpu\r', b'CPU / Platform'), (b'ps\r', b'HobbyOS TASK SNAPSHOT'),
         (b'mex\x08m\r', b'Memory Statistics'), (b'mem\x1b[2Jmem\r', b'[SERIAL] refused=CHAR'),
         (b'mem\r', b'Memory Statistics')]
ROLES = dict(human=(1,'tcg','03f8'),automatic=(4,'kvm','02f8'),smp24=(24,'kvm','02f8'),
             production=(1,'tcg',None))
DEFAULT_ROLES = tuple(ROLES)
ROLES['smp65'] = (65,'kvm','02f8')
SMP_ROLES = ('smp24','smp65')


def image_role(role):
    return 'automatic' if role in SMP_ROLES else role


def negative_data(role, nonce):
    if role=='automatic':
        return b'mem\r'
    require(role=='production','NEGATIVE_ROLE')
    return b'mem\rhelp\r'+encode(dict(command='@2?'),None,nonce)[0]


def automatic_plan(role):
    plan=read(Path(__file__).with_name('serial-smoke.json'))
    if role in SMP_ROLES:
        return [plan[i] for i in (0,2,5,0)]
    require(role=='automatic','PLAN_ROLE')
    plan.insert(9,dict(command='ps',reject='BUSY'))
    return plan


def inspect_elf(f,elf,role):
    sizes=dict(g_shell_dispatch_count=8,g_buffer=256,g_len=4,g_pos=4,g_shell_active=1)
    virtual=f.elf_symbol_addresses(elf, sizes)
    physical=f.elf_symbol_physical_addresses(elf, virtual)[0]
    at=min(physical.values())
    width=max(physical[k]+v for k,v in sizes.items())-at
    require(width<=2048,'LAYOUT')
    names={s.split()[-1] for s in subprocess.check_output(['nm','-an',str(elf)],text=True).splitlines()
           if s.strip()}
    require({'shell_dispatch_command_line','cmd_mem','cmd_ps','cmd_help','cmd_cpu'}<=names,'SHELL_ELF')
    for sym in ('serial_console_start','shell_serial_dispatch','serial_console_read','cmd_irq',
                'cmd_taskdiag','cmd_tasktest','rcu_test_report'):
        require((sym in names)==(role!='production'), 'PROFILE_'+sym)
    if role=='production':
        require(not any(name.startswith(('serial_console_','shell_serial_')) for name in names) and
                b'[SERIAL] ready' not in elf.read_bytes(), 'PRODUCTION_SURFACE')
    return dict(at=at,width=width,physical=physical,virtual=virtual,sizes=sizes)


def shell_state(mapping,raw):
    def field(name):
        start=mapping['physical'][name]-mapping['at']
        return raw[start:start+mapping['sizes'][name]]
    def number(name):
        return int.from_bytes(field(name),'little')
    return dict(count=number('g_shell_dispatch_count'),length=number('g_len'),cursor=number('g_pos'),
                active=number('g_shell_active'), text=field('g_buffer').split(b'\0',1)[0].decode('ascii'))


def verify(f, root, candidates, roles=DEFAULT_ROLES):
    return [verify_role(f,root/role,candidates/image_role(role)) for role in roles]


def verify_role(f, folder, candidate):
    return review_boot(f,folder,candidate)


def monitor(f,d,identity,events):
    mapping=identity['symbols']
    at,width=mapping['at'],mapping['width']
    query=f'xp /{width}bx 0x{at:x}'
    requests,answers={},{}
    for row in (d/'qmp.jsonl').read_text().splitlines():
        entry=json.loads(row)
        msg=entry['message']
        if entry['direction']=='send':
            require(msg['id'] not in requests and msg['execute'] in
                    ('qmp_capabilities','query-uuid','query-status','human-monitor-command'), 'MONITOR')
            if msg['execute']=='human-monitor-command':
                require(msg['arguments']=={'command-line':query}, 'READ_ONLY')
            requests[msg['id']]=msg['execute']
        elif 'id' in msg:
            key=msg['id']
            require(key in requests and key not in answers,'QMP_REPLY')
            answers[key]=msg['return']
            if requests[key]=='query-uuid':
                require(answers[key]['UUID'].lower()==identity['uuid'],'UUID')
            if requests[key]=='query-status':
                require(answers[key]['running'],'RUNNING')
    require(requests.keys()==answers.keys() and list(requests.values())[:2]==['qmp_capabilities','query-uuid']
            and list(requests.values())[-1]=='query-status','QMP_LIFETIME')
    observations=[]
    for e in events:
        if e['kind']!='observe':
            continue
        raw=f.hmp_physical_bytes(answers[e['qmp']],at,width)
        state=shell_state(mapping,raw)
        require(state==e['state'] and state['active']==1 and
                state['length']==state['cursor']==len(state['text']), 'SHELL_STATE')
        observations.append((e['label'],state['count'],state['text']))
    return observations


def check_memory(text,raw):
    pages=re.findall(rb'Global free: (\d+) pages \| cached: (\d+) pages',text)
    frames=re.findall(rb'\[MEM\]\[RESERVES\] global_frames=(\d+) eligible_free=\d+ cached_frames=(\d+)',raw)
    require(len(pages)==1 and pages==frames and raw.count(LOCAL)==1,'MEM_FRAME_COUNTS')
    free=sum(map(int,pages[0]))*4096
    require(f'pmm_free={free} '.encode() in raw,'MEM_BYTES')


def check_refusal(part):
    # COM1 also carries boot and asynchronous diagnostics with their own
    # status fields. The shell owns [SERIAL], the prompt and the mem reply.
    require(all(token not in part for token in
                (LOCAL, b'[MEM]', b'Memory Statistics', b'[SERIAL] status=', b'completed=')),
            'INVALID_COMMAND')


def human_capture(d,identity,events,raw):
    base=d/'bridge'
    screen=(d/'screen.bin').read_bytes()
    require(b'Terminal ready' in screen and b'Thanks for using picocom' in screen and
            read(d/'picocom-argv.json')[0]=='picocom','PICOCOM')
    tx=(base/'tx.bin').read_bytes()
    require(tx==b''.join(line for line,_ in HUMAN),'PTY_BYTES')
    require(read(base/'bridge.json')['status']=='DISCONNECTED','BRIDGE_EXIT')
    cursor=dict(tx=0,rx=0)
    prev=0
    for row in (base/'events.tsv').read_text().splitlines():
        ns,key,offset,n=row.split()
        require(int(ns)>=prev and int(offset)==cursor[key] and int(n)>0,'BRIDGE_TIMELINE')
        prev=int(ns)
        cursor[key]+=int(n)
    require(cursor==dict(tx=len(tx),rx=len(raw)),'BRIDGE_COVERAGE')
    lines=[e for e in events if e['kind']=='human']
    require(len(lines)==7 and lines[-1]['ns']<next(e['ns'] for e in events if e['kind']=='keyboard'),
            'NO_EARLY_KEYBOARD')
    hello=boot_hello(raw[:lines[0]['uart_bytes']])
    require(hello['port']=='03f8' and hello['build']==identity['source_id'],'BANNER')
    count=0
    expected=[('ready',0,'')]
    reads={e['label']:e for e in events if e['kind']=='observe'}
    for i,((line,content),event) in enumerate(zip(HUMAN,lines),1):
        label='human-'+str(i)
        part=raw[event['uart_bytes']:reads[label]['uart_bytes']]
        stop=lines[i]['screen_bytes'] if i<len(lines) else len(screen)
        shown=screen[event['screen_bytes']:stop]
        # The last picocom buffer also contains the later local keyboard output.
        shown=shown[:shown.index(b'hobby> ')+len(b'hobby> ')]
        require(event['tx']==line.hex() and event['index']==i and
                0 < reads[label]['ns']-event['ns']<=60e9, 'TERMINAL_INPUT')
        if i!=6:
            count+=1
            expected_status=f'[SERIAL] status=0 lost=0 completed={count}'.encode()
        else:
            expected_status=content
            check_refusal(part)
            check_refusal(shown)
        for buf in (part,shown):
            require(buf.count(content)==1 and buf.count(expected_status)==1 and
                    buf.index(content)<=buf.index(expected_status)<buf.index(b'hobby> '), 'TERMINAL_OUTPUT_'+label)
        if i in (2,5,7):
            check_memory(part,part)
            check_memory(shown,shown)
        expected.append((label,count,''))
    require(raw.count(LOCAL)==4 and raw.count(b'[SERIAL] status=')==6, 'HUMAN_TOTAL')
    return expected+[('local',7,'')]


def automatic_capture(d,identity,events,raw):
    base=d/'session'
    role=identity['role']
    cpus=ROLES[role][0]
    plan=automatic_plan(role)
    require(read(d/'cases.json')==plan and read(base/'plan.json')==[dict(command='@2?'),*plan],'PLAN')
    summary=replay(base)
    results=summary['results']
    hello=results[0]['response']
    require(hello['build']==identity['source_id'] and hello['port']=='02f8' and
            hello['next']==1 and read(base/'summary.json')['transport']=='unix','COM2_HANDSHAKE')
    require(f'PASS {len(plan)+1} verified transactions'.encode() in (d/'client.log').read_bytes() and
            results[1]['background']>0,'LOG_INTERLEAVING')
    expected=[('ready',0,'')]
    if role=='automatic':
        expected.append(('no-dispatch',0,''))
    require(len(results)==len(plan)+1,'RESULT_COUNT')
    count=0
    steps=[e for e in events if e['kind']=='step']
    require([s['index'] for s in steps]==list(range(1,len(plan)+1)),'STEPS')
    for i,(case,result) in enumerate(zip(plan,results[1:]),1):
        item=base/f'{i:03}'
        receipt=read(item/'result.json')
        after=next(e for e in events if e.get('label')==f'case-{i}')
        require(steps[i-1]['ns']<=receipt['start_ns']<receipt['end_ns']<=after['ns'], 'ORDER')
        if 'reject' in case:
            require(result['reason']=='REFUSED' and result['response']==case['reject'],'REFUSAL')
        else:
            count+=1
            require(result['reason']=='END' and result['handler']==0,'HANDLER')
            data=(item/'output.bin').read_bytes()
            if case['command']=='mem':
                check_memory(data,(item/'rx.bin').read_bytes())
            if case['command']=='cpu topology':
                before=next(e for e in events if e.get('label')==f'case-{i-1}')
                reference=raw[before['uart_bytes']:after['uart_bytes']]
                coverage=verify_topology(data,cpus,reference)
                require(coverage==verify_topology(data,cpus,(item/'rx.bin').read_bytes()),'UART_ROWS')
                require(coverage['CPU']==cpus and coverage['RAW']==37*cpus,'TOPOLOGY_ROWS')
            if case['command']=='taskdiag rcu':
                slots=re.findall(rb'\[RCU\]\[CPU\] seq=\d+ run=\d+ slot=(\d+) ',data)
                require(list(map(int,slots))==list(range(cpus)) and
                        data.count(b'[RCU][CPU]')==cpus,'RCU_ROWS')
                if cpus>32:
                    masks=re.findall(rb'\[RCU\]\[MASK\] run=(\d+) cpus=(\d+) word=(\d+) pending=0x([0-9a-fA-F]+)',data)
                    state=re.search(rb'\[RCU\]\[STATE\] schema=1 seq=1 run=(\d+) .*? participants=(\d+) pending=(\d+)',data)
                    require(state and len(masks)==(cpus+63)//64 and int(state[2])==0xffffffff
                            and int(state[3])==int(masks[0][3],16)&0xffffffff,'RCU_STATE')
                    for word,(run,n,w,bits) in enumerate(masks):
                        require(run==state[1] and int(n)==cpus and int(w)==word
                                and int(bits,16).bit_length()<=min(64,cpus-64*word),'RCU_MASK')
        if i==10:
            expected.extend([('partial',count,'m'),('case-10',count,'m')])
            count+=1
            expected.append(('local',count,''))
        else:
            expected.append(('case-'+str(i),count,''))
    dispatches,local,mem=(9,1,4) if role=='automatic' else (4,0,2)
    require(count==dispatches+local and raw.count(LOCAL)==mem and
            results[-1]['response']['completed']==dispatches,'AUTO_TOTAL')
    return expected


def review_boot(f,d,candidate):
    role=d.name
    smp,accel,port=ROLES[role]
    identity=read(d/'identity.json')
    elf=candidate/'kernel.elf'
    require(identity['role']==role and identity['kernel']==digest(elf.read_bytes()) and
            inspect_elf(f,elf,role)==identity['symbols'],'ELF_BINDING')
    if (candidate/'candidate.json').exists():
        manifest=read(candidate/'candidate.json')
        require(manifest['image']['sha256']==identity['image'] and manifest['role']==image_role(role) and
                manifest['source_id']==identity['source_id'] and
                manifest['artifacts']['kernel.elf']['sha256']==identity['kernel'],'IMAGE_MANIFEST')
    else:
        require(digest((candidate/'hobbyos.img').read_bytes())==identity['image'],'IMAGE')
    argv=identity['argv']
    env=identity['env']
    require((d/'cmdline.bin').read_bytes()==('\0'.join(argv)+'\0').encode() and
            argv[argv.index('-uuid')+1]==identity['uuid'] and '-gdb' not in argv and
            argv[argv.index('-machine')+1]=='q35' and argv[argv.index('-accel')+1].split(',')[0]==accel
            and argv[argv.index('-smp')+1].split(',')[0]==str(smp) and
            'file='+env['HOBBYOS_IMAGE']+',format=raw,cache=writeback' in argv,'VM_LAYOUT')
    ports=['observed_serial']+(['lab_serial_2'] if role in ('automatic',*SMP_ROLES) else [])
    require([argv[i+1] for i,s in enumerate(argv) if s=='-serial']==['chardev:'+p for p in ports],
            'UART_LAYOUT')
    for p,k in zip(ports,['QEMU_SERIAL_SOCKET','QEMU_SERIAL_SECOND_SOCKET']):
        require('socket,id='+p+',path='+env[k] in argv, 'ENDPOINT')
    launch=(d/'launch.env').read_text()
    require('IMAGE_SHA256='+identity['image'] in launch and 'KERNEL_SHA256='+identity['kernel'] in launch,
            'LAUNCH_HASH')
    exit_line=f"QEMU_EXIT pid={identity['pid']} start_ticks={identity['start_ticks']} via=HMP"
    require(exit_line in (d/'stop.log').read_text(), 'OWNED_EXIT')
    require(read(d/'exits.json')==dict(human={'picocom':0,'bridge':0},automatic={'client':0},
                                     production={})[image_role(role)], 'HOST_EXIT')
    events=read(d/'events.json')
    require(events[0]['kind']=='start' and events[-1]['kind']=='stop' and
            all(a['ns']<b['ns'] for a,b in zip(events,events[1:])), 'CHRONOLOGY')
    if (d/'first.close.json').exists():
        close=read(d/'first.close.json')
        require(role=='production' and events[-2]['kind']=='running' and
                events[-2]['ns']<=close['quit_ns']<=close['reset_ns']<=events[-1]['ns'],
                'RESET_BEFORE_SHUTDOWN')
    observed=monitor(f,d,identity,events)
    raw=(d/('bridge/rx.bin' if role=='human' else 'first.bin')).read_bytes()
    require(raw.count(SHELL)==1 and b'[PANIC' not in raw and b'KERNEL PANIC' not in raw and
            b'[SERIAL] disabled' not in raw, 'BOOT')
    local=[e for e in events if e['kind']=='keyboard']
    keys=[('m',False),('em',True)] if role=='automatic' else [('mem',True)]
    require(raw.count(f'[BOOT][RUNTIME_READY] PASS cpus={smp}/{smp} '.encode())==1,'ONLINE')
    if role in SMP_ROLES:
        keys=[]
    require([(e['text'],e['enter']) for e in local]==keys,'KEYBOARD_CONTROLS')
    if local:
        finished=next(e for e in events if e.get('label')=='local')
        require(raw[local[-1]['uart_bytes']:finished['uart_bytes']].count(LOCAL)==1,'LOCAL_CONTROL')
    if role in SMP_ROLES:
        require(not any(e['kind']=='first-tx' for e in events) and b'@H' not in raw and
                b'[SERIAL] ready' not in raw,'COM1_LOG')
        expected=automatic_capture(d,identity,events,raw)
    elif role=='human':
        expected=human_capture(d,identity,events,raw)
    else:
        tx=[e for e in events if e['kind']=='first-tx']
        negative=next(e for e in events if e.get('label')=='no-dispatch')
        ready=next(e for e in events if e.get('label')=='ready')
        recorded=(d/'tx.bin').read_bytes()
        nonce=recorded.split(b' ')[1].decode() if role=='production' else None
        require(bytes.fromhex(''.join(e['data'] for e in tx))==recorded==negative_data(role,nonce)
                and ready['ns']<tx[0]['ns'] and negative['ns']-tx[-1]['ns']>=1e9 and
                negative['ns']<local[0]['ns'] and SHELL in raw[:ready['uart_bytes']] and
                LOCAL not in raw[:negative['uart_bytes']] and b'@H' not in raw and
                b'[SERIAL] ready' not in raw,'TX_ONLY')
        if role=='automatic':
            expected=automatic_capture(d,identity,events,raw)
        else:
            expected=[('ready',0,''),('no-dispatch',0,''),('local',1,'')]
            require(raw.count(LOCAL)==1,'PRODUCTION_TOTAL')
    require(observed==expected,'DISPATCH_DELTA')
    return dict(status='PASS',role=role,smp=smp,accelerator=accel,uuid=identity['uuid'],port=port,
                dispatches=observed[-1][1],serial_dispatches=observed[-1][1]-int(bool(local)),local_dispatches=int(bool(local)),
                observations=len(observed),exit='HMP')
