"""Separate stopped-guest native-time state capture; no writes or boot credit."""
import json
from pathlib import Path
import subprocess
import time
import memory_evidence as E


def layout(root,flags):
    E.require(flags in ([],['-DHOBBYOS_SELFTEST=1']),'TSC_LAYOUT_FLAGS')
    frozen=__import__('retained_layouts').lookup('tsc-test' if flags else 'tsc-production',root)
    if frozen is not None:return frozen
    import tempfile
    with tempfile.TemporaryDirectory(prefix='native-clock-layout-') as temporary:
        binary=Path(temporary)/'layout'
        argv=['gcc','-std=gnu11','-O2','-ffunction-sections','-fdata-sections','-Wl,--gc-sections',
              '-fno-pie','-no-pie','-I.',*flags,'scripts/tsc-readback-layout.c','-o',str(binary)]
        subprocess.run(argv,cwd=root,check=True,capture_output=True)
        return json.loads(subprocess.check_output([str(binary)],text=True))


def capture_sizes(facts,failure):
    sizes={'g_tsc_cpu':facts['cpu']['size']*facts['maximum_cpus'],
           'g_tsc_conversion':facts['conversion']['size'],
           'g_tsc_conversion_guard':facts['conversion']['size'],
           'g_tsc_decided':4,'g_tsc_qualified':4,'g_source':4,'g_source_epoch':8}
    if failure:sizes['g_tsc_fault_record']=facts['fault']['size']
    return sizes


def collect(root,evidence,runtime,candidate,result,run,failure=False):
    E.require(not result['readback'],'TSC_READBACK_SEPARATE_ROLE')
    begin_ns=time.monotonic_ns()
    serial=runtime/'qemu-serial.log'
    original_serial_bytes=serial.stat().st_size if serial.exists() else 0
    flags=[] if result['production'] else ['-DHOBBYOS_SELFTEST=1'];facts=layout(root,flags)
    symbols={}
    for line in (candidate/'symbols.txt').read_text().splitlines():
        parts=line.split()
        if len(parts)==3:symbols[parts[2]]=int(parts[0],16)
    sizes=capture_sizes(facts,failure)
    script=['set pagination off','set confirm off','target remote '+str(runtime/'gdb.sock')]
    captures=[]
    for symbol,size in sizes.items():
        address=symbols[symbol];path=evidence/(symbol+'.bin')
        relative=path.relative_to(root).as_posix()
        E.require(not any(c.isspace() for c in relative),'TSC_READBACK_FILENAME_WHITESPACE')
        script.append(f'dump binary memory {relative} 0x{address:x} 0x{address+size:x}')
        captures.append({'symbol':symbol,'address':address,'bytes':size,'file':path.name})
    script+=['disconnect','quit'];path=evidence/'native-clock-readback.gdb';path.write_text('\n'.join(script)+'\n')
    run('native-clock-readback',['gdb','-q','-batch','-x',str(path),str(candidate/'kernel.elf')])
    import per_cpu_evidence as V
    deadline=time.monotonic()+10
    client=V.module('foundation-qemu').QmpInputClient(runtime/'qmp.sock',evidence/'native-clock-stopped.jsonl',deadline)
    try:
        _,identity=client.command('query-uuid',{},deadline)
        _,state=client.command('query-status',{},deadline)
        E.require(identity['return']['UUID']==result['vm_id'] and not state['return']['running'],
                  'TSC_READBACK_TARGET_RESUMED')
    finally:client.close()
    for row in captures:
        path=evidence/row['file'];E.require(path.stat().st_size==row['bytes'],'TSC_READBACK_TRUNCATED')
        row['sha256']=E.sha(path)
    E.write(evidence/'native-clock-readback.json',{'schema':1,'vm_id':result['vm_id'],
        'boot_id':result['boot_id'],'candidate_id':result['candidate_id'],
        'layout':facts,'flags':flags,'captures':captures,'script_sha256':E.sha(evidence/'native-clock-readback.gdb'),
        'failure':failure,'begin_ns':begin_ns,'end_ns':time.monotonic_ns(),
        'original_serial_bytes':original_serial_bytes,'resumed':False,
        'scope':'POST_FAILURE_INTRUSIVE_TERMINAL_OBSERVATION' if failure else 'PLANNED_STOPPED_READBACK',
        'end':'disconnect','stopped_sha256':E.sha(evidence/'native-clock-stopped.jsonl'),
        'method':'GDB all-stop byte dumps, disconnect and independently confirm stopped QMP state; no guest write or injected call.',
        'ordinary_boot_credit':0,'timing_acceptance':False})


def load(directory,failure=False):
    directory=Path(directory);receipt=json.loads((directory/'native-clock-readback.json').read_text())
    run=json.loads((directory/'result.json').read_text());candidate=json.loads((directory/'candidate.json').read_text())
    E.require(all(receipt[k]==run[k] for k in ('vm_id','boot_id','candidate_id')) and
              run.get('native_clock_fault_readback' if failure else 'native_clock_readback') and
              receipt.get('failure') is failure and not run['readback'] and
              receipt['flags']==([] if run['production'] else ['-DHOBBYOS_SELFTEST=1']),
              'TSC_READBACK_ROLE_IDENTITY')
    facts=layout(E.ROOT,receipt['flags']);E.require(facts==receipt['layout'],'TSC_READBACK_LAYOUT')
    expected=capture_sizes(facts,failure)
    E.require(len(receipt['captures'])==len(expected) and
              {r['symbol']:r['bytes'] for r in receipt['captures']}==expected,'TSC_READBACK_COVERAGE')
    data={}
    for row in receipt['captures']:
        E.require(row['file']==row['symbol']+'.bin','TSC_READBACK_FILE_ROLE')
        path=directory/row['file'];E.require(path.is_file() and not path.is_symlink(),'TSC_READBACK_INPUT_MISSING')
        E.require(E.sha(path)==row['sha256'] and path.stat().st_size==row['bytes'],
                                           'TSC_READBACK_BYTES')
        data[row['symbol']]=path.read_bytes()
    E.require(E.sha(directory/'native-clock-readback.gdb')==receipt['script_sha256'],'TSC_READBACK_COMMAND_BYTES')
    symbols={p[2]:int(p[0],16) for line in (directory/'symbols.txt').read_text().splitlines()
             if len(p:=line.split())==3}
    for row in receipt['captures']:E.require(row['address']==symbols[row['symbol']],'TSC_READBACK_SYMBOL')
    E.require(E.sha(directory/'symbols.txt')==json.loads((directory/'elf-facts.json').read_text())['symbols_sha256'],
              'TSC_READBACK_ELF_BINDING')
    script=['set pagination off','set confirm off',
            'target remote '+str(Path(run['runtime_session'])/'r/gdb.sock')]
    calls=[json.loads(line) for line in (directory/'commands.jsonl').read_text().splitlines()]
    matches=[c for c in calls if c['name']=='native-clock-readback']
    E.require(len(matches)==1,'TSC_READBACK_INVOCATION_CARDINALITY');call=matches[0]
    for row in receipt['captures']:
        # The historical output root is bound by the invocation, not the replay root.
        target=(Path(call['argv'][4]).parent/row['file']).relative_to(Path(run['runtime_session']).parent.parent)
        script.append(f'dump binary memory {target.as_posix()} 0x{row["address"]:x} 0x{row["address"]+row["bytes"]:x}')
    end=receipt.get('end','detach');E.require(end in ('detach','disconnect'),'TSC_READBACK_END_MODE')
    script+=[end,'quit']
    E.require((directory/'native-clock-readback.gdb').read_text()=='\n'.join(script)+'\n',
              'TSC_READBACK_READ_ONLY_COMMANDS')
    E.require(call['exit_status']==0 and call['argv'][:4]==['gdb','-q','-batch','-x'],
              'TSC_READBACK_EXECUTION')
    if end=='disconnect':
        path=directory/'native-clock-stopped.jsonl'
        E.require(E.sha(path)==receipt['stopped_sha256'],'TSC_READBACK_STOP_BYTES')
        rows=[json.loads(l) for l in path.read_text().splitlines()]
        sent=[r['message'] for r in rows if r['direction']=='send']
        answers={r['message'].get('id'):r['message'].get('return') for r in rows if r['direction']=='receive' and 'return' in r['message']}
        E.require([r['execute'] for r in sent]==['qmp_capabilities','query-uuid','query-status'] and
                  answers[sent[1]['id']]['UUID']==receipt['vm_id'] and
                  answers[sent[2]['id']]['running'] is False,'TSC_READBACK_STOP_STATE')
    return facts,data,receipt


def value(blob,field):return int.from_bytes(blob[field[0]:field[0]+field[1]],'little')


def verify(directory,selection):
    facts,data,receipt=load(directory)
    E.require(int.from_bytes(data['g_tsc_decided'],'little')==int.from_bytes(data['g_tsc_qualified'],'little')==1
              and int.from_bytes(data['g_source'],'little')==int.from_bytes(data['g_source_epoch'],'little')==4,
              'TSC_READBACK_SELECTED_STATE')
    config=selection['native']['configuration']
    for key in ('frequency','multiplier','origin_counter','origin_ns'):
        field=facts['conversion'][key];v=value(data['g_tsc_conversion'],field)
        E.require(v==config[key] and v^value(data['g_tsc_conversion_guard'],field)==(1<<64)-1,
                  'TSC_READBACK_CONFIGURATION')
    cpus=[];stride=facts['cpu']['size'];E.require(stride%128==0,'TSC_READBACK_STRIDE')
    for row in selection['cpus']:
        cpu=row['cpu'];blob=data['g_tsc_cpu'][cpu*stride:(cpu+1)*stride]
        state={key:value(blob,facts['cpu'][key]) for key in
               ('status','reason','busy','last_counter','last_ns','last_reference_ns','reads','references')}
        offset=facts['cpu']['capability'][0];cap=blob[offset:offset+facts['capability']['size']]
        E.require(state['status']==3 and state['reason']==0 and state['busy'] in (0,1) and
                  state['reads']>0 and
                  value(cap,facts['capability']['apic'])==row['preparation']['apic'] and
                  value(cap,facts['capability']['invariant_d'])&(1<<8),'TSC_READBACK_CPU_STATE')
        if not state['busy']:
            E.require(state['last_counter']>config['origin_counter'] and state['last_ns']==
                config['origin_ns']+((state['last_counter']-config['origin_counter'])*config['multiplier']>>32),
                'TSC_READBACK_COUNTER_CONVERSION')
        cpus.append(dict(cpu=cpu,**state,consistency='IN_FLIGHT' if state['busy'] else 'QUIESCENT_READER'))
    return {'status':'PASS_INDEPENDENT_NATIVE_READBACK','cpus':cpus,'layout':facts,
            'ordinary_boot_credit':0,'timing_acceptance':False,'candidate_id':receipt['candidate_id']}


def failure(directory,selection,arm,kind,reason):
    import tsc_evidence as T
    facts,data,receipt=load(directory,True)
    f={key:value(data['g_tsc_fault_record'],field) for key,field in facts['fault'].items()
       if key not in ('size','original','sample')}
    E.require(2<=f['state']<=5 and f['kind']==kind and f['slot']==arm['cpu'] and
              f['before_source']==f['before_epoch']==4 and arm['source']==arm['epoch']==4,
              'TSC_FAULT_ARM_IDENTITY')
    slot=f['slot'];E.require(0<=slot<len(selection['cpus']),'TSC_FAULT_SLOT')
    blob=data['g_tsc_cpu'][slot*facts['cpu']['size']:(slot+1)*facts['cpu']['size']]
    cap_start=facts['cpu']['capability'][0];cap=blob[cap_start:cap_start+facts['capability']['size']]
    E.require(f['apic']==value(cap,facts['capability']['apic'])==
              selection['cpus'][slot]['preparation']['apic'],'TSC_FAULT_APIC')
    E.require(int.from_bytes(data['g_source'],'little')==3 and
              int.from_bytes(data['g_source_epoch'],'little')==5 and
              value(blob,facts['cpu']['reason'])==reason,'TSC_FAULT_PERMANENT_STATE')
    E.require(value(data['g_tsc_fault_record'],facts['fault']['original'])==
              value(data['g_tsc_fault_record'],facts['fault']['sample']),'TSC_FAULT_OUTPUT_CHANGED')
    start=facts['fault']['original'][0];original=data['g_tsc_fault_record'][start:start+facts['sample']['size']]
    E.require({k:value(original,v) for k,v in facts['sample'].items() if k!='size'}==
              {'counter':17,'ns':19,'epoch':23,'cpu':slot,'retries':29,'source':4},'TSC_FAULT_OUTPUT_SENTINEL')
    if f['state']>=3:E.require(f['first']==0,'TSC_FAULT_FIRST_RETURN')
    if f['state']>=4:E.require(f['second']==0,'TSC_FAULT_SECOND_RETURN')
    config=selection['native']['configuration'];mask=(1<<64)-1
    for key in ('frequency','multiplier','origin_counter','origin_ns'):
        actual=value(data['g_tsc_conversion'],facts['conversion'][key])
        expected=config[key]^(1 if kind==2 and key=='multiplier' else 0)
        E.require(actual==expected and value(data['g_tsc_conversion_guard'],facts['conversion'][key])==
                  config[key]^mask,'TSC_FAULT_INJECTION_CONFIGURATION')
    if kind==1:E.require(value(blob,facts['cpu']['last_counter'])==mask,'TSC_FAULT_COUNTER_CAUSE')
    if kind==3:E.require(value(blob,facts['cpu']['busy'])==1,'TSC_FAULT_REENTRY_CAUSE')
    reference=None
    if kind==4:
        count=value(blob,facts['cpu']['reference_count'])
        E.require(count==1,'TSC_FAULT_REFERENCE_POPULATION')
        def point(field):
            start=facts['cpu'][field][0];raw=blob[start:start+facts['reference']['size']]
            row={k:value(raw,v) for k,v in facts['reference'].items() if k!='size'}
            row['period']=row.pop('period_fs');return row
        a,b=point('diagnostic_previous'),point('reference')
        outcome=T.reference_outcome(a,b,config['frequency'])
        E.require(outcome in (3,4) and value(blob,(facts['cpu']['reference_result'][0],4))==outcome,
                  'TSC_FAULT_REFERENCE_CAUSE')
        reference={'previous':a,'current':b,'outcome':outcome}
    return {'status':'PASS_INDEPENDENT_NATIVE_FAILURE','record':f,'reference':reference,
            'return_coverage':'TWO_FALSE_RETURNS' if f['state']>=4 else
                              'ONE_FALSE_RETURN' if f['state']>=3 else 'INTERRUPTED_DURING_FIRST_RETURN',
            'limit':'Terminal global rejection and retained output are proven; return completion is reported separately.',
            'ordinary_boot_credit':0,'timing_acceptance':False,'candidate_id':receipt['candidate_id']}


def pause_failure(directory,selection):
    import tsc_evidence as T
    facts,data,receipt=load(directory,True)
    E.require(int.from_bytes(data['g_source'],'little')==3 and
              int.from_bytes(data['g_source_epoch'],'little')==5 and
              not any(data['g_tsc_fault_record']),'TSC_PAUSE_PERMANENT_UNINJECTED_FAILURE')
    config=selection['native']['configuration'];mask=(1<<64)-1
    for key in ('frequency','multiplier','origin_counter','origin_ns'):
        E.require(value(data['g_tsc_conversion'],facts['conversion'][key])==config[key] and
                  value(data['g_tsc_conversion_guard'],facts['conversion'][key])==config[key]^mask,
                  'TSC_PAUSE_CONFIGURATION_CHANGED')
    failures=[]
    for slot,row in enumerate(selection['cpus']):
        blob=data['g_tsc_cpu'][slot*facts['cpu']['size']:(slot+1)*facts['cpu']['size']]
        start=facts['cpu']['capability'][0];cap=blob[start:start+facts['capability']['size']]
        E.require(value(cap,facts['capability']['apic'])==row['preparation']['apic'],'TSC_PAUSE_CPU_IDENTITY')
        reason=value(blob,facts['cpu']['reason'])
        E.require(reason in (0,13),'TSC_PAUSE_UNEXPLAINED_REASON')
        if not reason:continue
        count=value(blob,facts['cpu']['reference_count'])
        E.require(1<=count<=4,'TSC_PAUSE_REFERENCE_COVERAGE')
        def point(offset):
            raw=blob[offset:offset+facts['reference']['size']]
            p={k:value(raw,v) for k,v in facts['reference'].items() if k!='size'}
            p['period']=p.pop('period_fs');return p
        previous=point(facts['cpu']['diagnostic_previous'][0]);attempts=[]
        T.point(previous)
        for index in range(count):
            current=point(facts['cpu']['reference'][0]+index*facts['reference']['size'])
            T.point(current)
            E.require(current['period']==previous['period'] and current['ticks']>previous['ticks'] and
                      current['before']>previous['after'] and current['ns']>previous['ns'],
                      'TSC_PAUSE_REFERENCE_CHRONOLOGY')
            outcome=T.reference_outcome(previous,current,config['frequency'])
            E.require(outcome==value(blob,(facts['cpu']['reference_result'][0]+4*index,4)),
                      'TSC_PAUSE_REFERENCE_DECISION')
            E.require(outcome==2 if index<count-1 else outcome in (3,4),'TSC_PAUSE_REFERENCE_NOT_MISMATCH')
            attempts.append(dict(point=current,outcome=outcome))
        failures.append({'cpu':slot,'apic':row['preparation']['apic'],'previous':previous,'attempts':attempts})
    E.require(failures,'TSC_PAUSE_NO_CAUSAL_REFERENCE')
    return {'status':'PASS_PERMANENT_REFERENCE_FAILURE','failures':failures,
            'source':3,'epoch':5,'configuration_changed':False,'fault_injection':False}
