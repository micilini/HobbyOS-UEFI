#!/usr/bin/env python3
"""Replay cache decisions, finite service completion and retained guest operands."""
import importlib.util
import json
from pathlib import Path
import re
import sys
import zlib
import memory_evidence as E
import device_cache_evidence as D
from device_mapping_evidence import number as mapping_number
import irq_latency_evidence as I
import irq_latency_authority as A
import irq_latency_terminal as L
import clocksource_evidence as CLOCK
import request_local_cycles as CYCLES

def module(name):
    spec=importlib.util.spec_from_file_location('cache_verify_'+name.replace('-','_'),E.ROOT/'scripts'/(name+'.py'))
    value=importlib.util.module_from_spec(spec);sys.modules[spec.name]=value;spec.loader.exec_module(value);return value
def read(path):return json.loads(path.read_text())
def portable_observations(value,evidence):
    """Label only verified serial inputs relative to the captured campaign.

    All measured fields retain their exact values. Historical native receipts
    retain their original labels and use their existing transport comparator.
    """
    if isinstance(value,list):return [portable_observations(row,evidence) for row in value]
    if not isinstance(value,dict):return value
    result={key:portable_observations(row,evidence) for key,row in value.items()}
    if 'logfile' in result:
        path=Path(result['logfile']);relative=path.resolve().relative_to(evidence.resolve())
        E.require(path.name=='qemu-serial.log' and path.is_file() and not path.is_symlink(),
                  'cache portable observation is not a regular captured serial')
        result['logfile']=relative.as_posix();result['logfile_sha256']=E.sha(path)
    return result
def rows(serial,group,kind):
    # Cache records declare their version at BEGIN and are enclosed by the
    # native framed command. The page-observation parser requires a different
    # per-row schema and must not be reused for this producer.
    import device_mapping_evidence
    prefix=f'[{group}][{kind}] '
    return [device_mapping_evidence.fields(line,prefix) for line in serial.splitlines() if line.startswith(prefix)]
def nums(row):return {k:int(v,0) for k,v in row.items()}
def one(serial,group,kind):
    values=rows(serial,group,kind);E.require(len(values)==1,'cache record cardinality: '+kind);return values[0]

def coherent_dma(serial,*,pci_expected=True):
    records=[line for line in serial.splitlines() if line.startswith('[PCI][DMA]')]
    if not pci_expected:
        missing=[line for line in serial.splitlines() if re.fullmatch(
            r'\[BOOT\]\[PROGRESS\] stage=PCI_SCAN_COMPLETE monotonic_ms=\d+ clockevent_ticks=\d+ status=MCFG_MISSING',line)]
        E.require(not records and len(missing)==1 and
                  serial.splitlines().count('[PCI] Error: ACPI MCFG Table not found!')==1,
                  'PC compatibility DMA absence lacks its native missing-MCFG cause')
        return {'policy':'NOT_APPLICABLE_MCFG_ABSENT','reason':'MCFG_MISSING'}
    E.require(len(records)==1,'xHCI coherent DMA configuration/readback absent or duplicated')
    match=re.findall(r'^\[PCI\]\[DMA\] policy=coherent-snooped capability=(\d+) before=(\d+) after=(\d+) status=PASS$',records[0])
    E.require(len(match)==1,'xHCI coherent DMA configuration/readback absent or duplicated')
    capability,before,after=map(int,match[0])
    E.require(0<=before<=65535 and after==before & ~(1<<11) and
              (0x40<=capability<=0xf4 and not capability%4 or not capability and not before and not after),
              'xHCI No Snoop or PCI control preservation')
    return {'capability':capability,'before':before,'after':after,'policy':'x86-coherent-snooped'}

def envelope(directory,commands,cpus,profile='normal',accel='kvm',native_pause=False,native_boot=False,topology_profile=None):
    v=module('verify-memory-observation');r=read(directory/'result.json');launch=read(directory/'launch.json')
    candidate=read(directory/'candidate.json');receipt=read(directory/'build-receipt.json')
    identity=E.verify_candidate(candidate,receipt)
    if native_boot:
        E.require(__import__('tsc_current').enabled() and r['production'] and
                  r.get('native_clock_boot_readback') and r.get('native_clock_readback') and
                  r.get('clock_profile')=='native-tsc' and not r.get('native_clock_pause') and
                  cpus==4 and commands==[],'native production boot-only role')
    E.require(r['status']=='COLLECTED' and r['cleanup'] and not r['readback'] and (not r['production'] or native_boot) and
              (not r['trace_enabled'] or native_pause and r.get('native_clock_pause') and
               __import__('tsc_current').enabled()),'cache ordinary VM completion/observer interference')
    E.require(launch['schema']==2 and launch['candidate_id']==r['candidate_id']==identity and
              launch['source_sha256']==candidate['source_sha256'] and
              launch['build_receipt_sha256']==candidate['build_receipt_sha256'],'cache candidate/source/launch')
    for item in receipt['commands']:
        for key in ('receipt','output'):
            E.safe(item[key]);E.require(E.sha(directory/item[key])==item[key+'_sha256'],'cache raw build receipt')
        E.require(read(directory/item['receipt'])['exit_status']==0,'cache failed build command')
    boot=read(directory/'boot-receipt.json')
    for key in ('launch_id','vm_id','boot_id','candidate_id'):
        E.require(boot[key]==launch[key]==r[key] and boot[key],'cache independent boot identity')
    E.require(E.sha(directory/'vm-identity.jsonl')==boot['qmp_sha256'],'cache QMP transcript identity')
    qmp=[json.loads(line) for line in (directory/'vm-identity.jsonl').read_text().splitlines()]
    queries=[x['message'] for x in qmp if x['direction']=='send' and x['message'].get('execute')=='query-uuid']
    E.require(len(queries)==1,'cache unique QMP UUID query')
    answers=[x['message'] for x in qmp if x['direction']=='receive' and x['message'].get('id')==queries[0]['id']]
    E.require(len(answers)==1 and answers[0]['return']['UUID']==r['vm_id'],'cache actual QMP UUID')
    E.require(r['started_ns']<launch['monotonic_ns']<=boot['observed_ns']<r['finished_ns'] and
              int(boot['process_stat'].split(' ',1)[0])==boot['pid'],'cache process/boot chronology')
    argv=launch['argv']
    def arg(key):
        E.require(argv.count(key)==1,'cache launch duplicate/missing '+key);return argv[argv.index(key)+1]
    expected_cpu='host' if accel=='kvm' else {'normal':'max','clflush':'max,-clflushopt',
                                                         'no-lines':'max,-clflushopt,-clflush','nx-disabled':'max,-nx'}[profile]
    if profile=='nx-disabled':E.require(accel=='tcg' and cpus==4,'image NX-disabled envelope scope')
    clock_profile=r.get('clock_profile','normal')
    if profile=='rcu-xapic':
        import rcu_current,rcu_guests
        E.require(rcu_current.enabled() and accel=='kvm' and cpus==4 and
                  not topology_profile and clock_profile=='normal' and
                  r['profile']=='q35-kvm-smp4-xapic' and commands==rcu_guests.XAPIC,
                  'RCU xAPIC focal role')
        expected_cpu='host,-x2apic'
    if profile=='queue-xapic':
        import queued_spinlock_current
        import queued_spinlock_records
        E.require(queued_spinlock_current.enabled() and accel=='kvm' and cpus==4 and
                  not topology_profile and clock_profile=='normal' and
                  r['profile']=='q35-kvm-smp4-xapic' and any(
                      role['profile']==profile and role['commands']==commands
                      for role in queued_spinlock_records.roles()), 'queued lock xAPIC focal role')
        expected_cpu='host,-x2apic'
    if profile=='timer-xapic':
        import timer_bases_current
        import timer_base_records
        E.require(timer_bases_current.enabled() and accel=='kvm' and cpus==4 and
                  not topology_profile and clock_profile=='normal' and
                  r['profile']=='q35-kvm-smp4-xapic' and commands==timer_base_records.COMMANDS,
                  'timer dispatch xAPIC focal role')
        expected_cpu='host,-x2apic'
    if profile=='placement-xapic':
        import load_balance_current
        import load_balance_records
        E.require(load_balance_current.enabled() and accel=='kvm' and cpus==4 and
                  not topology_profile and clock_profile=='normal' and
                  r['profile']=='q35-kvm-smp4-xapic' and commands==load_balance_records.COMMANDS,
                  'load balance xAPIC focal role')
        expected_cpu='host,-x2apic'
    if profile=='reschedule-xapic':
        import reschedule_current
        import global_class_current
        import remote_wake_current
        allowed=[list(remote_wake_current.COMMANDS) if remote_wake_current.enabled()
                 else ['taskdiag reschedule-ipi'], list(reschedule_current.LOADED_COMMANDS)]
        if global_class_current.enabled():
            allowed.append(list(global_class_current.CLASS_LOADED))
            import idle_pull_current
            if idle_pull_current.enabled() and directory.parent.name=='idle-pull-boots':
                E.require(directory.name=='forced-xapic-kvm-smp4','idle xAPIC role')
                allowed=[list(idle_pull_current.IDLE_COMMANDS)]
            if directory.name=='forced-xapic-yield-pressure' and directory.parent.name=='reschedule-ipi-loaded':
                plan=read(directory.parent.parent/'reschedule-ipi-loaded-pressure.json')
                series=['lockdiag stats',*reschedule_current.LOADED_COMMANDS,'lockdiag stats']
                E.require(plan['role']==directory.name and plan['commands']==series and
                          plan['additional_boots']==1 and plan['automatic_retries']==0,
                          'reschedule xAPIC pressure plan')
                allowed=[series]
        E.require(reschedule_current.enabled() and accel=='kvm' and cpus==4 and
                  clock_profile=='normal' and r['profile']=='q35-kvm-smp4-xapic' and
                  commands in allowed,
                  'reschedule xAPIC focal role')
        expected_cpu='host,-x2apic'
    if clock_profile!='normal':
        import tsc_current
        choices={'native-tsc':'host,migratable=off,+invtsc',
                 'native-hpet':'host,migratable=off,+invtsc,-kvmclock',
                 'kvm-clock':'host,-invtsc','hpet-clock':'host,-invtsc,-kvmclock'}
        E.require(tsc_current.enabled() and clock_profile in choices and accel=='kvm' and
                  profile=='normal','native clock envelope scope')
        expected_cpu=choices[clock_profile]
    expected_smp=f'{cpus},sockets=1,cores={cpus},threads=1'
    E.require(r.get('topology_profile','normal')==(topology_profile or 'normal'), 'topology envelope role')
    if topology_profile:
        import cpu_topology_current as topology_current
        import cpu_topology_profiles
        E.require(topology_current.enabled() and profile=='normal' and clock_profile=='normal' and
                  not native_pause and not native_boot, 'topology envelope scope')
        expected_cpu,expected_smp=cpu_topology_profiles.launch(topology_profile,accel,cpus)
    E.require(arg('-machine')=='q35' and arg('-accel')==('tcg,thread=multi' if accel=='tcg' else accel) and
              arg('-smp')==expected_smp and arg('-m')=='2G' and
              arg('-cpu')==expected_cpu and arg('-uuid')==r['vm_id'],'cache actual machine/capability profile')
    E.require([argv[i+1] for i,x in enumerate(argv) if x=='-device']==
              ['nec-usb-xhci,id=xhci,msi=on,msix=off','usb-kbd,bus=xhci.0'],'cache real device consumer topology')
    for kind,name in (('elf','kernel.elf'),('image','hobbyos.img')):
        E.require(launch[kind]['sha256']==r['candidate_'+kind]==candidate['artifacts'][name]['sha256'],
                  'cache image/ELF identity')
    E.require(launch.get('firmware') and launch.get('qemu_version'),'cache firmware/QEMU provenance')
    raw=(directory/'qemu-serial.log').read_bytes();E.require(raw.endswith(b'\n'),'cache truncated serial')
    serial=raw.decode('ascii');lines=[];ends=[];offset=0
    for line in raw.splitlines(keepends=True):
        offset+=len(line);lines.append(line.rstrip(b'\r\n').decode('ascii'));ends.append(offset)
    E.require(not v.FOUNDATION.boot_errors({'smp':str(cpus)},lines),'cache native CPU/runtime/clockevent boot')
    topology={}
    for line in lines:
        m=re.fullmatch(r'\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)',line)
        if m:
            E.require(int(m[1]) not in topology,'cache duplicate CPU');topology[int(m[1])]=(int(m[2]),m[3])
    E.require(set(topology)==set(range(cpus)) and len({x[0] for x in topology.values()})==cpus and
              sum(x[1]=='BSP' for x in topology.values())==1,'cache CPU/APIC inventory')
    roots=re.findall(r'^\[LOW_ROOT\] ACTIVE root=([0-9a-f]+) ',serial,re.M)
    E.require(len(roots)==1,'cache active root');root=int(roots[0],16)
    transactions=[json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
    E.require([x['payload'] for x in transactions]==commands and
              [x['sequence'] for x in transactions]==list(range(1,len(commands)+1)),'cache exact structured command plan')
    for row in transactions:
        prof=dict(name=r['profile'],smp=str(cpus),vm_id=r['vm_id'],input_profile='framed',
                  command_input_observation='qmp-stable-physical-atomic-stroke-confirmed-bounded-stopped-detach-observer-gdb')
        errors=v.FOUNDATION.validate_transaction(row,lines,ends,prof,r['candidate_elf'],directory)
        E.require(not errors,'cache framed transaction: '+'; '.join(errors))
        E.require(row['handler_status']==0 and row['vm_id']==r['vm_id'],'cache exact handler/VM result')
    v.timing(directory,raw)
    return {'serial':serial,'root':root,'topology':topology,'commands':transactions,'result':r,'launch':launch,
            'identity':{'candidate_id':identity,'boot_id':r['boot_id'],'vm_id':r['vm_id'],'commands':len(commands)}}

def decisions(e):
    data={'CACHE_CPU':rows(e['serial'],'DEVICE_CACHE','CAPABILITY'),
          'CACHE':rows(e['serial'],'DEVICE_CACHE','DECISION')}
    return D.inventory(data,[],e['topology'])

def reconcile(e,proof,samples,primitive=False,reference=False):
    """Every service generation has one causal owner, including calibration."""
    services={I.number(r,'generation'):r for r in I.records(e['serial'])['SERVICE']}
    expected={}
    def add(generation,operation,first,pages):
        E.require(generation not in expected and generation in services,'cache duplicate/foreign causal generation')
        row=services[generation]
        E.require(tuple(mapping_number(row,k) for k in ('operation','first','pages'))==(operation,first,pages),
                  'cache causal operand/operation differs')
        expected[generation]=(operation,first,pages)
    for line in e['serial'].splitlines():
        if not line.startswith(('[STACK_GUARD][ALLOC] ','[STACK_GUARD][RETIRE] ')):continue
        body,sep,crc=line.rpartition(' crc=')
        E.require(sep and re.fullmatch('[0-9a-f]{8}',crc) and zlib.crc32(body.encode())==int(crc,16),
                  'cache stack causal producer CRC')
        row=dict(t.split('=',1) for t in body.split()[1:]);generation=int(row['request'])
        if generation:add(generation,1,int(row['base'],16),int(row['bytes'])//4096)
    if reference:
        # The retained old runtime has two boot device adoptions. Their physical
        # extents are independently consumed by the subsequent common workload.
        for index,origin in enumerate((6,7)):
            r=next(r for r in samples if r['origin']==origin)
            first=r['physical']&~4095;pages=((r['physical']&4095)+r['bytes']+4095)//4096
            generation=index*3+1;va=mapping_number(services[generation+1],'first')
            E.require(0xffffd00000000000<=va<va+pages*4096<=0xffffd00040000000,
                      'reference boot managed operand bounds')
            add(generation,1,first,pages);add(generation+1,1,va,pages);add(generation+2,3,0,1)
    else:
        for r in proof['decisions']:
            if not r['sealed']:continue
            E.require(r['method']==0,'ordinary adoption unexpectedly performed maintenance')
            E.require(r['retired']==r['installed']==0,'fresh mapping emitted an acquisition invalidation')
    for r in samples:
        if primitive:
            if r['method']:add(r['generation'],5 if r['method']==1 else 3,
                              r['va'] if r['method']==1 else 0,r['bytes']//4096 if r['method']==1 else 1)
        else:
            first=r['physical']&~4095;pages=((r['physical']&4095)+r['bytes']+4095)//4096;va=r['va']&~4095
            if reference:
                add(r['before']+1,1,first,pages);add(r['before']+2,1,va,pages);add(r['acquired'],3,0,1)
            add(r['after'],1,va,pages)
    E.require(set(expected)==set(services),'cache unexplained or missing service generation')

def observer_source(directory,raw):
    candidate=read(directory/'candidate.json')
    root=__import__('concurrency_current').tested_source_root(candidate)
    name='kernel/src/memory/irq_latency_test.c';source=root/name
    producers=[r for r in candidate['build_inputs']['files'] if r['path']==name]
    E.require(len(producers)==1 and producers[0]['sha256']==E.sha(source),
              'cache observer producer source binding')
    text=source.read_text()
    operations=5 if 'cache_operations=5' in text else 4
    E.require(text.count(f'for (unsigned operation = 1; operation <= {operations}; ++operation)')==1 and
              text.count('cache_operations=')==(1 if operations==5 else 0),
              'cache observer producer operation geometry')
    E.require(len(raw['BEGIN'])==1 and raw['BEGIN'][0].get('cache_operations')==
              ('5' if operations==5 else None),'cache observer operation source contract')
    timing=module('verify-tlb-shootdown').candidate_timing_contract(directory)
    E.require(timing==CYCLES.CONTRACT and raw['BEGIN'][0].get('request_timing')==timing,
              'cache observer request timing source contract')
    return {'producer':name,'sha256':producers[0]['sha256'],'operations':operations,
            'request_timing':timing}

def measured(directory,e,*,host_placement_plan=None):
    serial=e['serial'];cpus=len(e['topology']);raw=I.records(serial)
    producer=observer_source(directory,raw)
    observer=I.inspect(serial)
    E.require(not observer['observer_post_failures'] and not observer['invalid_cpu_states'] and
              not observer['invalid_boundaries'],'cache calibrated observer state')
    # The retained maximum remains authoritative even if bounded detail rows
    # overflow. Expose that limitation rather than resetting or hiding it.
    closure=L.calibration_closure(raw,cpus)
    selection=CLOCK.boot(serial,cpus);clock=CLOCK.terminal(raw,selection)
    E.require(selection['source']==2,'cache SMP8 timing requires qualified pvclock')
    kinds=('WORK_CUTOFF','SNAPSHOT_CUTOFF','AUDIT_BEGIN','AUDIT_END')
    E.require(all(len(raw[k])==1 for k in kinds),'cache terminal cutoffs')
    work,snapshot,begin,end=(raw[k][0] for k in kinds);n=I.number
    last=n(end,'completed')
    E.require(n(work,'admitted')<=n(snapshot,'admitted')<=n(begin,'admitted')==n(begin,'completed')==
              n(end,'admitted')==last==n(end,'emitted') and mapping_number(begin,'root')==e['root'] and
              end['status']=='COMPLETE','cache service tail closure')
    for row,joined in ((work,0),(snapshot,1)):
        E.require(n(row,'epoch')==1 and n(row,'cpus')==cpus and n(row,'joined')==joined and
                  n(row,'completed')<=n(row,'admitted'),'cache terminal ownership')
    services=module('verify-tlb-shootdown').verify_service_sequence(raw['SERVICE'],e['topology'],e['root'],1,last)
    positions={kind:serial.index('[IRQ_LATENCY]['+kind+']') for kind in kinds}
    E.require(list(positions.values())==sorted(positions.values()),'cache terminal chronology')
    reports=L.R.verify(serial);warnings=L.Q.verify(serial)
    cycles=CYCLES.verify(raw,e['topology'],e['root'])
    E.require(cycles['required_local_valid'] and not cycles['invalid_local'] and not cycles['invalid_send'],
              'cache measured request local timing invalid')
    hosts=[read(p) for p in directory.glob('host-*.json') if p.name!='host-terminal-unavailable.json']
    hosts.sort(key=lambda r:r['monotonic_ns'])
    role='ISOLATED_HOST_DIAGNOSTIC' if host_placement_plan is not None else 'CURRENT_TIMING_QUALIFICATION'
    authority=A.verify_profile_series(hosts,e['launch'],role,cpus,placement_plan=host_placement_plan)
    if host_placement_plan is not None:
        import host_tickless_placement as P
        E.require(read(directory/'placement-plan.json')==host_placement_plan and
                  read(directory/'result.json')['host_placement']=={
                      'contract':role,'plan_sha256':P.identity(host_placement_plan),'timing_acceptance':False},
                  'cache isolated host diagnostic identity')
        P.verify_application(host_placement_plan,read(directory/'placement-application.json'),hosts)
    return {'observer':observer,'observer_source':producer,'clocksource':clock,'clocksource_boot':selection,'calibration_closure':closure,
            'service':services,'request_cycles':cycles,'stack_reports':reports,'warnings':warnings,
            'host':authority,'authority':'ISOLATED_HOST_DIAGNOSTIC' if host_placement_plan is not None else 'QUALIFIED_SMP8_KVM',
            'unexercised_paths':observer['missing_runtime_paths'],
            'continuous_if0_max_ns':max((r['ns'] for r in observer['maxima']),default=0),
            'physical':'PENDING_PHYSICAL_CAPTURE'}

def local_operations(e,generations,timing):
    """Causal executor costs with fences, separate from continuous IF=0 maxima."""
    import irq_latency_pairs as pairs
    raw=I.records(e['serial']);cpus=len(e['topology']);selected=[]
    clock={(r['role'],r['cpu']):r for r in timing['observer']['clock']}
    bounds={(role,cpu):max(I.number(p,'tsc_after') for p in raw['REFERENCE'] if I.number(p,'role')==role and
             I.number(p,'cpu')==cpu and pairs.eligible(p,cpus)==0) for role in (0,1) for cpu in e['topology']}
    for row in raw['REQUEST_CYCLES']:
        decoded=CYCLES.decode(row);g=decoded['generation'];cpu=decoded['cpu']
        if g not in generations:continue
        r=CYCLES.validate(row,e['topology'],e['root'],g,cpu,allow_unavailable=False)
        E.require(r['epoch']==1 and bounds[(0,cpu)]<=r['handler_begin']<r['handler_end']<=bounds[(1,cpu)],
                  'cache operation not enclosed by qualified local calibration')
        selected.append({'generation':g,'operation':generations[g],'cpu':cpu,'apic':r['apic'],
            'operation_cycles':r['operation_cycles'],'operation_upper_ns':CYCLES.upper_ns(r['operation_cycles'],clock[(0,cpu)]['conversion_hz']),
            'handler_cycles':r['handler_cycles'],'whole_window_acceptance':False})
    E.require({(r['generation'],r['cpu']) for r in selected}=={(g,c) for g in generations for c in e['topology']} and
              len(selected)==len(generations)*cpus,'cache executor cost population missing/duplicated')
    return selected

def probe(directory,commands,cpus,profile,measured=False,accel=None):
    e=envelope(directory,commands,cpus,profile,accel or ('kvm' if profile=='normal' else 'tcg'));serial=e['serial']
    proof=decisions(e);cap=proof['capability'];begin=one(serial,'DEVICE_CACHE','BEGIN');end=one(serial,'DEVICE_CACHE','END')
    E.require(begin=={'version':'1','fixture':'layered-owned-wb','transition':'HOSTED','primitive':'GUEST',
              'cpus':str(cpus),'line':str(cap['line']),'instruction':str(cap['method']),'limit':'256','repetitions':'3'} and
              end=={'result':'PASS','backing_released':'1','transition':'HOSTED'},'cache fixture scope/completion')
    E.require(profile!='clflush' or cap['method']==1,'masked CLFLUSH role not executed')
    E.require(profile!='no-lines' or cap['method']==0,'no-capability role unexpectedly executed line instructions')
    samples=[nums(r) for r in rows(serial,'DEVICE_CACHE','SAMPLE')]
    requests=[nums(r) for r in rows(serial,'DEVICE_CACHE','REQUEST')]
    cycles=rows(serial,'DEVICE_CACHE','CYCLES')
    E.require([(r['kind'],r['repetition']) for r in samples]==[(k,r) for k in range(4) for r in range(3)],
              'cache finite sample populations')
    boundary=max(4096,256*(cap['line'] if cap['method'] else 64));sizes=[4096,max(4096,boundary-4096),boundary,boundary+4096]
    expected=[];line_instructions=0
    for r in samples:
        E.require(set(r)==set('kind repetition physical va bytes dirty_bytes lines method instruction line generation admitted completed operation_ns history_remaining integrity'.split()),
                  'cache sample field inventory')
        kind=r['kind'];size=sizes[kind]
        method=0 if not kind else 3 if not cap['method'] else 4 if size//cap['line']>256 else 1
        E.require(r['bytes']==size and r['dirty_bytes']==(size if kind else 0) and
                  r['lines']==(size//cap['line'] if kind and cap['method'] else 0) and
                  (r['method'],r['instruction'],r['line'])==(method,cap['method'],cap['line']) and
                  0xffff800000000000<=r['va']<r['va']+size<=1<<64 and
                  0<r['physical']<r['physical']+size<=1<<48 and not (r['va']|r['physical'])%4096 and
                  r['operation_ns']>0 and r['history_remaining']==0 and r['integrity']==1,
                  'cache actual plan/VA/physical/coverage/completion')
        E.require(r['completed']-r['admitted']==bool(kind) and
                  r['generation']==(r['completed'] if kind else 0),'cache missing/extra request')
        if kind:expected.append((r,5 if method==1 else 3))
        if method==1:line_instructions+=r['lines']*cpus
    E.require(len(requests)==len(expected)==9 and len(cycles)==9*cpus,'cache request/target population')
    for index,(sample,operation) in enumerate(expected):
        request=requests[index];g=sample['generation']
        E.require(set(request)==set('generation operation root first pages targets ack missing failed send_failed status elapsed_ns'.split()),
                  'cache request field inventory')
        E.require(request['generation']==g and request['operation']==operation and request['root']==e['root'] and
                  request['first']==(sample['va'] if operation==5 else 0) and
                  request['pages']==(sample['bytes']//4096 if operation==5 else 1) and
                  request['targets']==request['ack']==(1<<cpus)-1 and
                  not any(request[k] for k in ('missing','failed','send_failed','status')) and
                  0<request['elapsed_ns']<1000000000,'cache real finite request operands/completion')
        for cpu in range(cpus):
            row=cycles[index*cpus+cpu];E.require(set(row)=={'values'},'cache local cycle schema')
            CYCLES.validate({'data':row['values']},e['topology'],e['root'],g,cpu)
    timing=globals()['measured'](directory,e) if measured else None
    if measured:reconcile(e,proof,samples,primitive=True)
    return {'status':'PASS',**e['identity'],'decisions':proof,'samples':samples,'requests':requests,
            'executors':cpus,'actual_line_instructions_total':line_instructions,
            'instruction_executed':cap['method'] if line_instructions else 'NOT_EXECUTED',
            'executor_costs':local_operations(e,{r['generation']:op for r,op in expected},timing) if measured else None,
            'timing':timing,'transition_authority':'HOSTED_ONLY','primitive_authority':'GUEST_INSTRUCTION_EXECUTION'}

def late(directory,commands):
    e=envelope(directory,commands,4);r=one(e['serial'],'DEVICE_CACHE','LATE')
    E.require(r.pop('result')=='PASS','cache late handler result');r=nums(r)
    E.require(r['generation']>0 and r['status']==7 and r['elapsed_ns']>=1000000000 and r['entered']==1 and
              r['targets']==15 and r['initial_missing'].bit_count()==1 and
              r['initial_ack']==15^r['initial_missing'] and r['late_ack']==15 and
              r['late_missing']==r['late_failed']==0 and r['retry']==9 and
              all(r[k]==1 for k in ('present_before','present_after','retained','quarantined')) and
              r['va']>=0xffff800000000000 and r['physical']>0,'cache late claimed handler VA/backing lifetime')
    return {'status':'PASS',**e['identity'],'late':r,'scope':'real claimed handler and retained managed WB fixture VA'}

def mapping_time(directory,commands,reference=False,*,host_placement_plan=None):
    e=envelope(directory,commands,8);serial=e['serial'];timing=measured(directory,e,host_placement_plan=host_placement_plan)
    E.require(one(serial,'DEVICE_MAPPING_TIME','BEGIN')=={'version':'1','clock':'guest-monotonic',
              'operation':'complete-acquire','repetitions':'3'} and
              one(serial,'DEVICE_MAPPING_TIME','END')=={'status':'PASS'},'cache full acquisition measurement lifecycle')
    samples=[nums(r) for r in rows(serial,'DEVICE_MAPPING_TIME','SAMPLE')]
    E.require([(r['index'],r['origin'],r['repetition']) for r in samples]==
              [(i,o,j) for i,(o,j) in enumerate((o,j) for o in (6,7) for j in range(3))],
              'cache mapping measurement ECAM/BAR populations')
    service={I.number(r,'generation'):r for r in I.records(serial)['SERVICE']}
    proof=None if reference else decisions(e)
    bound={} if reference else {r['generation']:r for r in proof['decisions']}
    for sample in samples:
        E.require(set(sample)==set('index origin repetition generation slot physical va bytes begin_ns end_ns released_ns first_cpu last_cpu before acquired after read32'.split()),
                  'cache acquisition sample field inventory')
        E.require(sample['begin_ns']<sample['end_ns']<sample['released_ns'] and
                  sample['first_cpu']<8 and sample['last_cpu']<8 and sample['bytes']>0 and
                  sample['acquired']-sample['before']==(3 if reference else 0) and
                  sample['after']==sample['acquired']+1,'cache acquire/release endpoints/request populations')
        sample['acquisition_ns']=sample['end_ns']-sample['begin_ns']
        sample['release_ns']=sample['released_ns']-sample['end_ns']
        first=sample['physical']&~4095;pages=((sample['physical']&4095)+sample['bytes']+4095)//4096
        virtual=sample['va']&~4095
        expected=([(1,first,pages),(1,virtual,pages),(3,0,1)] if reference else [])+[(1,virtual,pages)]
        sample['requests']=[]
        for generation,(operation,start,count) in zip(range(sample['before']+1,sample['after']+1),expected):
            r=service[generation]
            E.require(tuple(mapping_number(r,k) for k in ('operation','first','pages'))==(operation,start,count),
                      'cache acquisition causal operation chronology')
            sample['requests'].append({'generation':generation,'operation':operation,'elapsed_ns':I.number(r,'elapsed_ns')})
        if not reference:
            r=bound.get(sample['generation']);E.require(r and r['method']==0 and r['physical']==sample['physical'] and
                r['slot']==sample['slot'] and r['requested']==sample['bytes'] and r['origin']==sample['origin'] and
                r['va']==virtual and r['retired']==r['installed']==0,
                'cache measured clean mapping decision binding')
    maxima=[r for r in timing['observer']['maxima'] if r['path'] in ('mapping','shootdown','cache_writeback')]
    E.require(any(r['path']=='mapping' for r in maxima),'cache continuous mapping IF=0 coverage')
    reconcile(e,proof,samples,reference=reference)
    if not reference:E.require(proof['normal_acquisitions']==8,'cache complete boot/workload acquisition count')
    return {'status':'PASS',**e['identity'],'reference':reference,'samples':samples,'timing':timing,
            'executor_costs':local_operations(e,{r['generation']:r['operation'] for s in samples for r in s['requests']},timing),
            'mapping_path_maxima':maxima,'decisions':proof,'normal_acquisitions':8,'normal_releases':6,
            'measured_acquisitions':6,'measured_releases':6,
            'normal_global_writebacks':8 if reference else 0,
            'boot_global_writebacks':2 if reference else 0,'measured_global_writebacks':6 if reference else 0,
            'physical':'PENDING_PHYSICAL_CAPTURE'}

def comparison(evidence,index,proofs):
    """Compare equivalent captured environments and keep each boot population.

    Whole acquisition and request durations never stand in for a continuous
    interrupt-disabled window. Maxima retain the observer's actual path scope.
    """
    environment=None;previous_end=0;populations=[]
    def distribution(values):
        ordered=sorted(values);E.require(bool(ordered),'cache empty measurement population')
        return {'count':len(values),'values_ns':values,'minimum_ns':ordered[0],
                'nearest_rank_median_ns':ordered[(len(ordered)-1)//2],'maximum_ns':ordered[-1]}
    for row,proof in zip(index,proofs):
        E.require(proof['timing']['host']['timing_authority_eligible'],
                  'cache diagnostic cannot supply qualified comparison')
        directory=evidence/row['path'];launch=read(directory/'launch.json');receipt=read(directory/'build-receipt.json')
        candidate=read(directory/'candidate.json');result=read(directory/'result.json')
        hosts=sorted((read(p) for p in directory.glob('host-*.json') if p.name!='host-terminal-unavailable.json'),
                     key=lambda h:h['monotonic_ns'])
        # Volatile frequency/load/scheduler counters remain in the raw capture;
        # equality here binds placement, limits, CPU identity, tools and launch.
        cpu_identity=[]
        for block in hosts[0]['cpuinfo'].strip().split('\n\n'):
            pairs=dict(line.split(':',1) for line in block.splitlines() if ':' in line)
            pairs={k.strip():v.strip() for k,v in pairs.items()}
            cpu_identity.append({k:pairs.get(k) for k in ('processor','vendor_id','cpu family','model',
                'stepping','microcode','physical id','core id','flags')})
        placement={k:hosts[0][k] for k in ('host_boot_id','online','affinity','usable_cpus','topology',
                                          'capacity_numerator','capacity_denominator')}
        placement['limits']=[{'path':g['path'],'fields':{k:g['fields'].get(k) for k in
            ('cpu.max','cpuset.cpus.effective','memory.max','memory.high','cgroup.type',
             'cgroup.controllers','cgroup.subtree_control')}} for g in hosts[0]['cgroup']['ancestors']]
        actual={'host':placement,'cpus':cpu_identity,'qemu':launch['qemu_version'],
                'firmware':[{k:f[k] for k in ('size','sha256')} for f in launch['firmware']],
                'compiler':receipt['compiler'],'linker':receipt['linker'],'profile':candidate['profile']}
        E.require(environment is None or actual==environment,'cache before/after host/tool/profile mismatch')
        environment=actual
        E.require(previous_end<result['started_ns']<result['finished_ns'],'cache comparison boot chronology')
        previous_end=result['finished_ns']
        groups=[]
        for origin,name in ((6,'PCI_ECAM'),(7,'PCI_BAR')):
            samples=[s for s in proof['samples'] if s['origin']==origin]
            E.require(len(samples)==3 and len({(s['physical'],s['bytes'],s['read32']) for s in samples})==1,
                      'cache repeated device consumer changed')
            groups.append({'origin':name,'physical':samples[0]['physical'],'bytes':samples[0]['bytes'],
                           'read32':samples[0]['read32'],
                           'acquisition':distribution([s['acquisition_ns'] for s in samples]),
                           'release':distribution([s['release_ns'] for s in samples]),
                           'requests':[{'sample':s['index'],**request} for s in samples for request in s['requests']]})
        windows={path:[r for r in proof['mapping_path_maxima'] if r['path']==path]
                 for path in ('mapping','shootdown','cache_writeback')}
        populations.append({'role':row['role'],'repeat':row['repeat'],'boot_id':proof['boot_id'],
                            'groups':groups,'continuous_if0_maxima':windows,
                            'continuous_if0_all_paths_max_ns':proof['timing']['continuous_if0_max_ns'],
                            'continuous_if0_path_max_ns':{k:max((r['ns'] for r in v),default=None) for k,v in windows.items()},
                            'observer_detail':{k:proof['timing']['observer'][k] for k in
                                               ('invalid_cpu_states','invalid_boundaries','observer_post_failures',
                                                'auxiliary_trace_incomplete','complete_violation_accounting_fields')},
                            'normal_acquisitions':proof['normal_acquisitions'],'normal_releases':proof['normal_releases'],
                            'normal_global_writebacks':proof['normal_global_writebacks'],
                            'boot_global_writebacks':proof['boot_global_writebacks'],
                            'measured_global_writebacks':proof['measured_global_writebacks']})
    E.require(len(populations)==6,'cache comparison requires all six qualified boots')
    extents=[[(g['origin'],g['physical'],g['bytes'],g['read32']) for g in p['groups']] for p in populations]
    E.require(all(e==extents[0] for e in extents),'cache before/after physical populations differ')
    return {'status':'PASS','authority':'QUALIFIED_SMP8_KVM','unit':'ns','environment':environment,
            'populations':populations,'aggregation':'Per-boot populations; nearest-rank median; no observer-cost subtraction',
            'continuous_window_scope':'Path-tagged maxima across the measured workload; not per-acquisition elapsed time',
            'physical':'PENDING_PHYSICAL_CAPTURE'}

def fixture_run(evidence,row):
    # These are semantic mutations of actual observations, complementing the
    # compiled C mutations. Each rejection must arise in the real predicate.
    E.safe(row['path']);E.require(row['role']=='kvm-native','cache fixture positive role')
    e=envelope(evidence/row['path'],row['commands'],8);actual=decisions(e)
    import copy
    data={'CACHE_CPU':rows(e['serial'],'DEVICE_CACHE','CAPABILITY'),'CACHE':rows(e['serial'],'DEVICE_CACHE','DECISION')}
    cases=[]
    for field,value in [('method','3'),('installed','1'),('va','0x1000'),('requests','1'),('sealed','0'),('selection','1')]:
        mutated=copy.deepcopy(data);target=next(r for r in mutated['CACHE'] if int(r['origin']) in (6,7))
        target[field]=value
        try:D.inventory(mutated,[],e['topology'])
        except ValueError as error:cases.append({'field':field,'value':value,'rejection':str(error)})
        else:raise ValueError('cache causal evidence mutant accepted: '+field)
    raw=I.records(e['serial']);observer_source(evidence/row['path'],raw)
    for field,value,expected in [('cache_operations',None,'operation source contract'),
                               ('cache_operations','4','operation source contract'),
                               ('request_timing','unknown','request timing source contract')]:
        mutated=copy.deepcopy(raw)
        if value is None:mutated['BEGIN'][0].pop(field)
        else:mutated['BEGIN'][0][field]=value
        try:observer_source(evidence/row['path'],mutated)
        except ValueError as error:
            E.require(expected in str(error),'cache observer fixture reached an unrelated rejection')
            cases.append({'field':field,'value':value,'rejection':str(error)})
        else:raise ValueError('cache observer source mutant accepted: '+field)
    dma=coherent_dma(e['serial'])
    line=next(line for line in e['serial'].splitlines() if line.startswith('[PCI][DMA]'))
    replacements=[('missing',''),('duplicate',line+'\n'+line),
        ('no-snoop-retained',line.replace('after='+str(dma['after']), 'after='+str(dma['after'] | (1<<11)))),
        ('unrelated-control-lost',line.replace('after='+str(dma['after']), 'after='+str(dma['after'] ^ 1))),
        ('unaligned-capability',line.replace('capability='+str(dma['capability']), 'capability=65')),
        ('status-failed',line.replace('status=PASS','status=FAIL'))]
    for name,replacement in replacements:
        mutated=e['serial'].replace(line,replacement)
        try:coherent_dma(mutated)
        except ValueError as error:
            E.require('xHCI ' in str(error),'DMA fixture reached an unrelated rejection')
            cases.append({'field':'dma-'+name,'value':replacement,'rejection':str(error)})
        else:raise ValueError('DMA observation mutant accepted: '+name)
    result={'status':'PASS','positive':actual,'coherent_dma':dma,'negatives':cases}
    return result

def fixtures(evidence,publish=True):
    index=read(evidence/'cache-runs.json');row=next(r for r in index['runs'] if r['role']=='kvm-native')
    result=fixture_run(evidence,row)
    if publish:E.write(evidence/'cache-evidence-fixtures.json',result)
    return result

def verify(evidence):
    gate=module('device-mapping-cache');gate.plan(evidence)
    stack=module('stack-guard-gate');baseline=module('concurrency-baseline');native=module('memory-current-regression')
    inherited_host=stack.verify_host(evidence)
    candidates={role:stack.G.verify_local_candidate(evidence/'candidates'/role) for role in
                ('debug','selftest','production','framebuffer-reference','latency','reference')}
    planned=read(evidence/'cache-plan.json')['profiles']
    for role in candidates:
        flags=read(evidence/'candidates'/role/'candidate.json')['profile']
        E.require(len({flag.split('=',1)[0] for flag in flags})==len(flags),'cache duplicate candidate profile flag')
        flags=dict(flag.split('=',1) for flag in flags)
        for item in planned['latency' if role=='reference' else role]:
            key,value=item.split('=',1)
            E.require(flags.get(key,'0')==value,'cache candidate uses the wrong observer/build role')
        E.require(flags.get('SELFTEST_AUTORUN','0')=='0' and flags.get('CONCURRENCY_MEASURE','0')=='0',
                  'cache candidate has an unplanned laboratory observer')
    usage={role:baseline.verify_stack_usage(evidence,evidence/'candidates'/role) for role in candidates}
    native_codegen=module('device-cache-codegen').candidates(evidence)
    usb_codegen=module('xhci-dma-codegen').candidates(evidence)
    ordinary=[];v=module('verify-memory-observation')
    for prefix in ('','nx-disabled','xapic','hub-keyboard','high-ram','high-ram-fallback'):
        root=evidence/prefix;v.verify_series(root)
        for name in read(root/'series.json')['runs']:
            stack.DEVICE.V.verify_complete_run(root/name)
            captured=read(root/name/'result.json')
            coherent_dma((root/name/'qemu-serial.log').read_text(),
                         pci_expected=not captured['profile'].startswith('pc-'))
            ordinary.append(captured)
    baseline.unique_runs(ordinary,39)
    E.require(all(r['candidate_id']==candidates['selftest'] and not r['readback'] for r in ordinary),
              'cache functional campaign candidate/debugger contamination')
    native_proof=native.verify_ledger(evidence,E.identity(E.manifest()))
    additional={name:operation() for name,operation in baseline.additional_roles(evidence)}
    production_dma=[coherent_dma((evidence/name/'qemu-serial.log').read_text())
                    for name in read(evidence/'production.json')['runs']]
    proofs=[];seen={r['boot_id'] for r in ordinary}
    cache_index=read(evidence/'cache-runs.json')['runs'];latency_index=read(evidence/'cache-latency.json')['runs']
    E.require([(r['role'],r['repeat']) for r in cache_index]==[('kvm-native',i) for i in (1,2,3)]+
              [('tcg-clflush',1),('tcg-no-lines',1),('kvm-late',1)],'cache role repetition inventory')
    E.require([(r['role'],r['repeat']) for r in latency_index]==[(role,i) for role in ('reference','latency') for i in (1,2,3)],
              'cache before/after consecutive repetition inventory')
    prefix,active_series=module('device-cache-collect').cache_series(evidence)
    prior_end=0
    for repeat,row in enumerate(cache_index[:3],1):
        path=evidence/row['path'];result=read(path/'result.json')
        E.require(path.name.endswith('-'+prefix+'-'+str(repeat)) and
                  len(list((evidence/'cache-runs').glob('*-'+prefix+'-'+str(repeat))))==1 and
                  prior_end<result['started_ns']<result['finished_ns'] and
                  (active_series is None or result['started_ns']>active_series['planned_ns']),
                  'cache consecutive series selected or reordered its attempts')
        prior_end=result['finished_ns']
    for row in cache_index+latency_index:
        path=evidence/row['path'];role=row['role'];commands=row['commands']
        if role!='reference':coherent_dma((path/'qemu-serial.log').read_text())
        if role in ('reference','latency'):p=mapping_time(path,commands,role=='reference')
        elif role=='kvm-late':p=late(path,commands)
        else:p=probe(path,commands,8 if role=='kvm-native' else 4,
                     'normal' if role=='kvm-native' else role[4:],measured=role=='kvm-native')
        expected_role='latency' if role=='kvm-native' else role if role in ('reference','latency') else 'selftest'
        E.require(p['candidate_id']==candidates[expected_role],'cache run bound to the wrong frozen candidate')
        E.require(json.loads(E.canonical(p))==read(path/'cache-proof.json') and p['boot_id'] not in seen,'cache replay/boot duplication')
        seen.add(p['boot_id']);proofs.append(p)
    compared=comparison(evidence,latency_index,proofs[len(cache_index):])
    # Compile/run again; saved PASS strings do not supply hosted replay credit.
    import contextlib
    import tempfile
    with tempfile.TemporaryDirectory(prefix='device-cache-replay-') as tmp:
        with contextlib.redirect_stdout(sys.stderr):
            host=module('device-cache-host').run(Path(tmp)/'host')
    E.require(read(evidence/'cache-evidence-fixtures.json')==fixtures(evidence,False),
              'cache semantic fixture replay differs')
    native_fixtures=module('device-cache-fixtures').replay(evidence)
    return portable_observations({'status':'READY_FOR_QEMU_REVIEW','functional_boots':39,'native_families':17,'native':native_proof,
            'additional':additional,'candidates':candidates,'stack_usage':usage,'inherited_host':inherited_host,
            'cache_boots':6,'comparison_boots':6,
            'comparison':compared,
            'cache_replays':proofs,'host_executions':len(host['runs']),'causal_c_mutations':len(host['mutations']),
            'native_codegen':native_codegen,'native_codegen_mutations':host['native_codegen']['native_mutations'],
            'usb_codegen':usb_codegen,'usb_codegen_mutations':host['usb_codegen']['native_mutations'],
            'production_dma':production_dma,
            'native_fixtures':native_fixtures,
            'approved_progress':'1/13','maintainer_review':'PENDING','physical':'PENDING_PHYSICAL_CAPTURE'},evidence)
