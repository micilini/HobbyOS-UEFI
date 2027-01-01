#!/usr/bin/env python3
"""Repeat TASKMAN sessions in a single four-CPU QEMU guest using the USB keyboard.
Keep the first failure, including the serial dump after the first panic marker.
A replay checks every command, stack lifetime, frame count and transport receipt.
"""
import argparse, json, os, re, runpy, subprocess, time, traceback
from pathlib import Path

T=runpy.run_path('scripts/test-task-monitor.py')
INPUT, BOOT, HOST, sha, require, checked=(T[x] for x in ('INPUT','BOOT','HOST','sha','require','checked'))
ROLE='taskmantest'
GROUP=['taskmantest all','taskmantest stats-reset','taskmantest auto-session 50 5',
       'taskmantest redraw-profile 100 3','taskmantest auto-session-loop 3 2 1']
LIMIT=1500.0
FATAL=INPUT['FATAL']


def retirement(block, count):
    workers=re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name=taskman-ui .* class=INTERACTIVE source=kthread$',block,re.M)
    allocations=[checked(line) for line in block.splitlines() if '[STACK_GUARD][ALLOC]' in line]
    retired=[checked(line) for line in block.splitlines() if '[STACK_GUARD][RETIRE]' in line]
    free=re.findall(r'^\[REAPER\] FREE id=(\d+) generation=([1-9]\d*) reason=NORMAL stack_bytes=16384$',block,re.M)
    require(len(workers)==len(set(workers))==len(retired)==len(free)==len(allocations)==count and
            sorted(workers)==sorted(i for i,_ in free),'worker count')
    identities=[]
    for worker in workers:
        claims=[x for x in retired if f' task={worker} lifecycle=' in x]
        require(len(claims)==1 and ' requested=f acknowledged=f status=COMPLETE' in claims[0],'retirement acknowledgement')
        t=fields(claims[0])
        require(t['lifecycle']>0 and t['generation']>0 and t['bytes']==16384,'retirement lifetime')
        matches=[x for x in allocations if ' requested=f acknowledged=f status=COMPLETE' in x and
                 all(fields(x)[k]==t[k] for k in ('slot','generation','base','physical','bytes'))]
        require(len(matches)==1 and block.index(matches[0])<block.index(f'[TASK][CREATE] id={worker} ')<
                block.index(f'[REAPER] FREE id={worker} ')<block.index(claims[0]),'allocation or release order')
        identities.append([int(worker),t['lifecycle']])
    return identities


def validate(chunk,seq,env):
    block=chunk.decode('ascii').replace('\r','')
    case=(seq-1)%5
    require(not FATAL.search(block) and [s for s in block.splitlines() if '[HARNESS]' in s]==env,'frame mismatch')
    require(block.endswith('\n'),'partial command record')
    workers=retirement(block,(0,0,1,1,3)[case])
    result=block.split(env[1]+'\n',1)[1].split(env[2]+'\n',1)[0]
    require(block.count('[TASKMANTEST]')==result.count('[TASKMANTEST]'),'result out of frame')
    return result,workers


def capture_diagnostic(folder, monitor, deadline):
    """Read selected state from the failing QEMU guest while serial drains.
    These are separate, best-effort observations. Never claim a common cut.
    """
    elf=folder/'kernel.elf'
    keys=('g_panic_owner','g_source','g_source_epoch','g_source_cpu',
          'g_clock_state','g_reaper_stats','g_ui','g_cpu_local','g_scheduler_cpus')
    symbols={}
    for line in subprocess.check_output(['nm','-S','--defined-only',elf],timeout=2).splitlines():
        cols=line.split()
        if len(cols)==4 and cols[3].decode('ascii','replace') in keys:
            symbols[cols[3].decode()]=(int(cols[0],16),int(cols[1],16))
    for name in keys:
        if name not in symbols:
            continue
        address,total=symbols[name]
        # Bound the read even for arrays sized for 2048 logical processors.
        size=min(total,256*1024)
        if not size or address<0xffff800000000000 or address+size>1<<64:
            continue
        file=folder/('fault-'+name+'.bin')
        began=time.monotonic()
        if began>=deadline:
            break
        monitor.sendall(f'memsave {address:#x} {size} {file.name}\n'.encode())
        while time.monotonic()<deadline:
            if file.exists() and file.stat().st_size==size:
                break
            time.sleep(.005)
        else:
            raise TimeoutError(name)
        record=dict(symbol=name,va=address,total=total,bytes=size,
                    start=began,end=time.monotonic(),sha256=sha(file))
        with (folder/'fault-state.jsonl').open('a') as report:
            print(json.dumps(record,sort_keys=True),file=report)


def exercise(folder,monitor,command,wait,text,frames):
    INPUT['wait_for_retirement'](text,0,['usb-activation'])
    root=folder.parent
    begin=time.monotonic()
    fd=os.open(folder,os.O_DIRECTORY|os.O_RDONLY)
    try:
        client=HOST['QmpInputClient'](f'/proc/self/fd/{fd}/qmp',folder/'events.jsonl',time.monotonic()+5)
    finally:
        os.close(fd)
    raw=folder/'console.log'
    offset=raw.stat().st_size
    seq=0
    blocks=[]
    try:
        for seq,frame,_,env in frames:
            case=(seq-1)%5
            loop=(seq-1)//5+1
            source=text()
            require(not FATAL.search(source),'guest diagnostic before dispatch')
            require(time.monotonic()-begin<LIMIT,'campaign time exhausted')
            origin=len(source)
            sent=time.monotonic()
            for events in INPUT['keys'](frame):
                client.input(events,min(time.monotonic()+4,begin+LIMIT,sent+15))
                time.sleep(.022)
            deadline=min(time.monotonic()+75,begin+LIMIT)
            while time.monotonic()<deadline:
                current=text()[origin:]
                require(not FATAL.search(current),'guest fault')
                if re.search(r'^\[HARNESS\]\[END\].*\n',current,re.M):
                    require([s for s in current.splitlines() if '[HARNESS]' in s]==env,f'guest refused {frame}')
                    break
                time.sleep(.05)
            else:
                raise TimeoutError(frame)
            returned=time.monotonic()
            count=(0,0,1,1,3)[case]
            if count:
                INPUT['wait_for_retirement'](text,origin,['taskman-ui']*count)
            retired=time.monotonic()
            require(retired-begin<LIMIT,'campaign time exhausted')
            data=raw.read_bytes()
            chunk=data[offset:]
            (root/f'{seq:03d}.serial').write_bytes(chunk)
            result,workers=validate(chunk,seq,env)
            blocks.append(result)
            record=dict(loop=loop,case=case+1,seq=seq,command=GROUP[case],workers=workers,start=offset,end=len(data),
                        sent=sent,returned=returned,retired=retired,elapsed=retired-begin,
                        serial_sha256=sha(root/f'{seq:03d}.serial'))
            with (root/'progress.jsonl').open('a') as stream:
                print(json.dumps(record,sort_keys=True),file=stream)
            offset=len(data)
            if case==4:
                verify(blocks,loop)
                print(f"loop={loop} seq={seq} elapsed={retired-begin:.3f} sessions={loop*5} frames={loop*14} PASS",flush=True)
                blocks=[]
    except Exception:
        (root/'failure.txt').write_text(f'seq={seq}\n'+traceback.format_exc())
        # The first bytes of OWNER precede the reason and the register dump.
        # Keep capture alive without issuing more commands, even on timeout.
        deadline=time.monotonic()+8
        if '[PANIC]' in text():
            try:
                capture_diagnostic(folder,monitor,deadline)
            except Exception:
                (root/'diagnostic-error.txt').write_text(traceback.format_exc())
        time.sleep(max(0,deadline-time.monotonic()))
        (root/'remaining.serial').write_bytes(raw.read_bytes()[offset:])
        raise
    finally:
        client.close()


def replay(root,frames,image,loops):
    folder=root/ROLE
    guest=json.loads((root/'guest.json').read_text())
    require(guest['role']==ROLE and guest['qemu_exit']==0 and guest['inputs']['disk.img']==image and
            guest['serial_sha256']==sha(folder/'console.log') and guest['launch_sha256']==sha(folder/'launch.json'),'guest identity')
    for name in ('disk.img','kernel.elf','BOOTX64.EFI'):
        require(guest['inputs'][name]==sha(folder/name),'image changed')
    launch=json.loads((folder/'launch.json').read_text())
    argv=launch['command']
    require(launch['inputs']==guest['inputs'] and argv[argv.index('-machine')+1]=='q35,accel=kvm,i8042=off'
            and 'usb-kbd,bus=xhci.0' in argv and argv[argv.index('-smp')+1]=='4'
            and argv[argv.index('-serial')+1]=='file:console.log','guest topology')
    INPUT['verify_qmp']([json.loads(line) for line in (folder/'events.jsonl').read_text().splitlines()])
    raw=(folder/'console.log').read_bytes()
    log=raw.decode('ascii',errors='replace').replace('\r','')
    BOOT['verify_log'](ROLE,log.split('[HARNESS]',1)[0])
    require(not FATAL.search(log) and [s for s in log.splitlines() if '[HARNESS]' in s]==
            [r for *_,env in frames for r in env],'guest fault or missing transport')
    records=[json.loads(line) for line in (root/'progress.jsonl').read_text().splitlines()]
    require(len(records)==len(frames) and records[-1]['elapsed']<LIMIT,'campaign length')
    offset=records[0]['start']
    previous=records[0]['sent']
    seen=set()
    blocks=[]
    for rec,(seq,frame,_,env) in zip(records,frames):
        chunk=(root/f'{seq:03d}.serial').read_bytes()
        loop,case=(seq-1)//5+1,(seq-1)%5
        require(rec['seq']==seq and rec['command']==GROUP[case] and rec['loop']==loop and rec['case']==case+1 and
                previous<=rec['sent']<=rec['returned']<=rec['retired'] and rec['returned']-rec['sent']<90 and
                rec['retired']-rec['returned']<21 and rec['serial_sha256']==sha(root/f'{seq:03d}.serial') and
                rec['start']==offset and chunk==raw[offset:rec['end']],'command capture')
        offset=rec['end']
        previous=rec['retired']
        block,workers=validate(chunk,seq,env)
        require(rec['workers']==workers,'workers changed')
        seen.update(map(tuple,workers))
        blocks.append(block)
        if case==4:
            verify(blocks,loop)
            blocks=[]
    require(len(seen)==loops*5 and not raw[offset:].strip(),'workers or trailing bytes')
    return dict(status='PASS',image_sha256=image,serial_sha256=guest['serial_sha256'],
                events_sha256=sha(folder/'events.jsonl'),progress_sha256=sha(root/'progress.jsonl'),
                loops=loops,commands=len(frames),synthetic_churn=loops*10000,
                sessions=len(seen),retired=len(seen),frames=loops*14,elapsed=records[-1]['elapsed'])


def main():
    os.umask(0o077)
    p=argparse.ArgumentParser(allow_abbrev=False)
    p.add_argument('--image',type=Path)
    p.add_argument('--output',type=Path)
    p.add_argument('--replay',type=Path)
    p.add_argument('--rounds',type=int,help='five commands and 14 full frames per round (default 30)')
    p.add_argument('--timeout',type=int,default=90,help='guest boot deadline in seconds')
    p.add_argument('--firmware',type=Path,default=Path('/usr/share/OVMF'))
    args=p.parse_args()
    if args.replay:
        if args.image or args.output or args.rounds is not None:
            p.error('use --replay alone')
        expected=json.loads((args.replay/'receipt.json').read_text())
        image=expected['image_sha256']
        loops=expected['loops']
    else:
        if not args.image or not args.output:
            p.error('provide --image and --output')
        image=sha(args.image)
        loops=30 if args.rounds is None else args.rounds
    require(type(loops) is int and 1<=loops<=30, 'round count outside the 150-command campaign')
    INPUT['frames'].__globals__['COMMANDS']=tuple((cmd,None) for cmd in GROUP*loops)
    frames=list(INPUT['frames']())
    if args.replay:
        result=replay(args.replay,frames,image,loops)
        require(result==expected,'replay mismatch')
    else:
        args.output.mkdir(parents=True,exist_ok=False)
        args.legacy_loader,args.accel=None,'kvm'
        def channels(folder,inputs):
            return ['-serial','file:console.log','-qmp','unix:qmp,server=on,wait=off']
        def observe(folder,monitor,command,wait,text):
            exercise(folder,monitor,command,wait,text,frames)
        guest=BOOT['run'](args,ROLE,uart=channels,exercise=observe,usb_only=True)
        (args.output/'guest.json').write_text(json.dumps(guest,indent=2)+'\n')
        require(sha(args.image)==image,'source image changed')
        result=replay(args.output,frames,image,loops)
        (args.output/'receipt.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result,sort_keys=True))


def fields(line):
    pairs=[token.split('=',1) for token in line.split() if '=' in token]
    data={k:(int(v) if v.isdigit() else v) for k,v in pairs}
    require(len(pairs)==len(data),'duplicate fields')
    return data


def check(line,**expected):
    actual=fields(line)
    require(all(actual.get(k)==v for k,v in expected.items()),f'{line} missing {expected}')
    return actual


def verify(blocks,loop):
    labels=('LAYOUT MODEL SORT PAGINATION REFRESH INPUT FORMATTER ROW FORMATTING_MAX '
            'GEOMETRY GEOMETRY GEOMETRY GEOMETRY CHURN ZOMBIE VISUAL_SCHEMA VISUAL_WIDE '
            'VISUAL_COMPACT SEMANTIC_BOUNDARIES_WIDE SEMANTIC_BOUNDARIES_COMPACT VISUAL_MAX_VALUES '
            'VISUAL_PALETTE VISUAL_SELECTION VISUAL_SPLIT_LINES DIFF_PRESENT DIFF_STYLE_ONLY '
            'DIFF_SHORTER_LINE DIFF_IDENTICAL DIFF_GEOMETRY VISUAL_ALL CHECK').split()
    expected=[labels,['STATS_RESET'],['AUTO_SESSION'],['AUTO_SESSION','REDRAW_PROFILE'],
              ['AUTO_SESSION']*3+['AUTO_SESSION_LOOP'],['STATS'],['CLEAN_REGION'],['CHECK'],[],[]]
    for i,block in enumerate(blocks):
        tags=[s for s in block.splitlines() if '[TASKMANTEST]' in s]
        require(len(tags)==len(expected[i]) and all(re.fullmatch(
            r'\[TASKMANTEST\]\['+kind+r'\]'+('' if kind=='STATS' else ' PASS')+r'(?: .*)?',line)
            for line,kind in zip(tags,expected[i])),f'case list {i}')
    rows=[s for s in blocks[0].splitlines() if s.startswith('[TASKMANTEST]')]
    check(rows[0],wide=1,compact=1,narrow=1,short=1)
    check(rows[1],cases='0,1,20,50,128,129,257,4097',growth='128-256-512',fallback=1)
    check(rows[2],cases=5)
    check(rows[3],cases='0,1,20,50,128,129,257')
    check(rows[4],default=1000,range='50-2000',invalid=7)
    check(rows[5],esc_only=1,ignored_q_enter_left_right=1)
    check(rows[6],name_widths='1,2,3,10',mem_units=4)
    check(rows[7],cases=10)
    check(rows[8],widths='90,160',builder_truncations=0,clipped_delta=0)
    for i,(c,r,v) in enumerate(((160,40,30),(90,25,15),(70,25,0),(160,4,0))):
        check(rows[i+9],cols=c,rows=r,mode=i,visible=v)
    check(rows[13],rounds=10000,violations=0)
    check(rows[14],state='ZOMBIE',kill='ZOMB')
    check(rows[15],wide_min=118,compact_min=71,overlaps=0,separator_mismatches=0,exact=1)
    for i,width in enumerate((118,76)):
        check(rows[16+i],width=width,groups=5,overflows=0,overlap=0,failures=0,row_len=width,row_expected=width,row_sep_mismatch=0)
        check(rows[18+i],boundaries=12,gaps=7,groups=5,touches=0)
    check(rows[20],cases=20,states=5,classes=2,kill_states=6,mem_units=4,overflows=0,separator_mismatches=0,hidden=0)
    check(rows[21],native_cells=1,ansi=0)
    check(rows[22],affected_rows=2)
    check(rows[23],overlap=0,reject_overlap=1)
    check(rows[25],changed=1,style=1)
    check(rows[26],stale=0)
    check(rows[27],changed=0)
    check(rows[28],stale=0,geometry_clears=1)
    for block,sequence in zip(blocks[2:5],([(50,5)],[(100,3)],[(1000,2),(2000,2),(50,2)])):
        autos=[s for s in block.splitlines() if s.startswith('[TASKMANTEST][AUTO_SESSION] PASS ')]
        exits=[s for s in block.splitlines() if s.startswith('[TASKMAN][AUTO_EXIT] PASS ')]
        require(len(autos)==len(exits)==block.count('[MODAL] session_begin OK\n')==
                block.count('[MODAL] session_end OK\n')==
                block.count('[TASKMAN][OWNER_STATE] shell=BLOCKED session=ACTIVE\n')==len(sequence),
                'modal boundary count')
        owners=re.findall(r'^\[TASKMAN\]\[OWNER\] shell_id=(\d+) ui_id=(\d+) distinct=1$',block,re.M)
        starts=re.findall(r'^\[TASK\]\[CREATE\] id=(\d+) name=taskman-ui .* class=INTERACTIVE source=kthread$',block,re.M)
        require(len(owners)==len(sequence) and starts==[ui for shell,ui in owners] and
                all(shell!=ui for shell,ui in owners),'modal identities')
        for (refresh,target),auto,exit_row in zip(sequence,autos,exits):
            a=check(auto,refresh=refresh,target=target,taskman_status=0,sessions_delta=1,auto_exit_delta=1,
                    full_delta=target,fallback_delta=0,render_fail_delta=0,shortfall_delta=0,
                    last_mode='WIDE',modal_scroll=0,shell_exit_scroll=0,clipped=0,model_live=0,
                    pending=0,controls_default=1,valid=1)
            require(a['captured']>0 and a['pages']>0,'missing tasks')
            check(exit_row,target=target,full_frames=target,fallback_frames=0,mode='WIDE',
                  pages=a['pages'],captured=a['captured'],render_failures=0,modal_scroll=0,shell_exit_scroll=0)
    redraw=check(next(s for s in blocks[3].splitlines() if '[REDRAW_PROFILE]' in s),
                 refresh=100,frames=3,stable_clears=0,workspace_live=0)
    require(redraw['changed']>0 and redraw['unchanged']>0,'redraw diff')
    check(next(s for s in blocks[4].splitlines() if '[AUTO_SESSION_LOOP]' in s),
          count=3,completed=3,start=1,frames=2,refresh50=1,refresh1000=1,refresh2000=1,failure_index=0)

    prior=0 if loop==1 else 5
    check(rows[-1],violations=0,model_live=0,last_session_scroll_delta=0,last_session_clipped_writes=0,
          total_scroll_delta=0,clipped_total=0,stale_cells=0,stable_clears=0,separator_mismatches=0,
          field_overflows=0,split_overlaps=0,workspace_live=0,workspace_alloc=prior,workspace_free=prior,
          auto_exit_shortfalls=0,controls_default=1,rejected_regions=0)


if __name__=='__main__':
    main()
