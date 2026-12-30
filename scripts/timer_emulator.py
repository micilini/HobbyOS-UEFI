"""Replay paused QMP comparisons and observations of the separate ordinary executable."""
from pathlib import Path
import json
import re
import os

PLAN='caf543bd2a0ee4812ea3be382a2e389d23d17083b7b15ccc8f621f816f5a8f78'
INSTALLED='8d2c592a87347b64383f01c531c6a1a13775e85396373d9377593cec1b748a99'
PRIVATE='5bd60b0dd46dd2bb56197070bba0fc94656bfbb8f31a740d0ebe12c9ab3462be'
FIRMWARE='603ce35bac668391d946fd0a0cb2e255ea5569db9d35530252e468bbbb8563c3'
POPULATION=['installed-smp1','local-smp1','installed-smp2','local-smp2']
def need(test,why):
    if not test:raise ValueError('QEMU_'+why)
def unique(pairs):
    d=dict(pairs)
    need(len(d)==len(pairs),'DUPLICATE_FIELD')
    return d
def read(path):
    return json.loads(path.read_bytes(),object_pairs_hook=unique)
def objects(path):
    raw=path.read_bytes()
    need(raw.endswith(b'\n'),'TERMINATOR')
    return [json.loads(x,object_pairs_hook=unique) for x in raw.splitlines()]
def exact(a,b):
    return json.dumps(a,sort_keys=True)==json.dumps(b,sort_keys=True)
def prefix(n,firmware):
    return ['-machine','q35','-accel','tcg,thread=multi','-cpu','max','-smp',
            f'{n},sockets=1,cores={n},threads=1','-m','2G','-bios',firmware['path'],'-net','none']
DEVICES=['-device','nec-usb-xhci,id=xhci,msi=on,msix=off','-device','usb-kbd,bus=xhci.0']
def paused(tool,n,fw):
    return [tool['path'],*prefix(n,fw),'-serial','none','-display','none','-monitor','none',*DEVICES,'-qmp','stdio','-S']
def process(p,tool,argv):
    fields=p['stat'].split()
    need(p['args']==argv and p['exe']==tool['path'] and p['sha256']==tool['sha256'],'PROCESS')
    need(len(fields)>21 and str(p['pid'])==fields[0] and int(fields[21])>0,'PID')
    return fields[21]
def parse(messages,n,label):
    expected={'version':{'qemu':dict(major=8,minor=2,micro=2),
              'package':'Debian 1:8.2.2+ds-0ubuntu1.16' if label=='installed' else ''},'capabilities':['oob']}
    need(len(messages)==2*(6+481*n)+2 and exact(messages[0],{'QMP':expected}),'PROTOCOL')
    seq=0
    def call(command,args=None,error=None):
        nonlocal seq
        seq+=1
        obj=dict(id=seq,execute=command)
        if args is not None:obj['arguments']=args
        need(exact(messages[2*seq-1],obj),'REQUEST')
        reply=messages[2*seq]
        if command=='quit':
            need(reply.get('event')=='SHUTDOWN' and reply.get('data')==dict(guest=False,reason='host-qmp-quit'),'SHUTDOWN')
            reply=messages[2*seq+1]
        if error:
            need(exact(reply,{'id':seq,'error':{'class':'GenericError','desc':error}}),'ERROR')
            return reply['error']
        need(set(reply)=={'return','id'} and exact(reply['id'],seq),'RESPONSE')
        return reply['return']
    need(call('qmp_capabilities')=={},'NEGOTIATION')
    stopped=dict(status='prelaunch',singlestep=False,running=False)
    need(exact(call('query-status'),stopped),'PRELAUNCH')
    cpus=call('query-cpus-fast')
    need(len(cpus)==n and len({r['thread-id'] for r in cpus})==n,'COUNT')
    expansion=call('query-cpu-model-expansion',dict(type='full',model=dict(name='max')))
    need(set(expansion)=={'model'} and expansion['model']['name']=='max' and
         len(expansion['model']['props'])==467,'EXPANSION')
    models=[]
    for k,row in enumerate(cpus):
        path=f'/machine/unattached/device[{k*2}]'
        need(row['qom-path']==path and exact(row['cpu-index'],k) and row['target']=='x86_64' and
             row['thread-id']>0 and exact(row['props'],{'socket-id':0,'core-id':k,'thread-id':0}),'GEOMETRY')
        props=call('qom-list',dict(path=path))
        types={p['name']:p['type'] for p in props}
        need(len(types)==len(props)==480 and types.get('legacy-memory')=='str' and
             types.get('crash-information')=='GuestPanicInformation','PROPERTIES')
        data={}
        for key,kind in sorted(types.items()):
            error={'legacy-memory':"Property 'max-x86_64-cpu.legacy-memory' is not readable",
                   'crash-information':'No crash occurred'}.get(key)
            x=call('qom-get',dict(path=path,property=key),error)
            if not error:
                form=(bool if kind=='bool' else int if re.fullmatch('u?int(8|16|32|64)?',kind) else
                      list if kind in ('X86CPUFeatureWordInfo','strList') else str if kind in ('string','str','OnOffAuto')
                      or kind.startswith(('link<','child<')) else None)
                need(type(x) is form,'TYPE')
            data[key]=x
        need(data.get('apic-id')==k==data.get('core-id') and data.get('socket-id')==data.get('thread-id')==0
             and data['realized'] is True and data['feature-words'],'CPU')
        models.append(dict(types=types,properties=data))
    need(exact(call('query-status'),stopped) and call('quit')=={} and 2*seq+2==len(messages),'TERMINAL')
    return dict(expansion=expansion,cpus=models)
def compare(x,y):
    need(exact(x,y),'MISMATCH')
def qualify(b,E):
    q=b/'emulator-qualification'
    plan=read(q/'plan.json')
    old=read(q/'previous.json')
    need(E.sha(q/'previous.json')==plan['prior']==PLAN and
         all(old[key]==plan[key] for key in ('files','population','installed','libraries','firmware','source')) and
         dict(old['local'],path=plan['local']['path'])==plan['local'] and
         plan['current_libs']==E.sha(q/'current-libs.txt') and
         plan['reader']==E.sha(__file__) and plan['deadline_seconds']==120 and not plan['host_tuning'] and
         plan['population']==POPULATION and plan['paused']==4
         and plan['guest_boots']==plan['automatic_retries']==0
         and plan['installed']['sha256']==INSTALLED and plan['local']['sha256']==PRIVATE and
         plan['firmware']['sha256']==FIRMWARE and len(plan['files'])==29 and len(plan['libraries'])==69,'PLAN')
    observed=read(q/'dependencies.json')
    need(observed['libraries']==plan['libraries'] and observed['firmware']==plan['firmware']
         and observed['installed']==plan['installed'] and observed['local']==plan['local'] and
         observed['host_boot']==plan['host_boot'] and observed['time']<=plan['created_ns']
         and len(re.findall(r'(/[^\s]+) \(',(q/'current-libs.txt').read_text()))==69,'DEPENDENCIES')
    for path,digest in plan['files'].items():
        E.safe(path)
        need(E.sha(q/path)==digest,'INPUT')
    need(E.sha(q/'bin/qemu-system-x86_64')==PRIVATE and plan['local']['size']==(q/'bin/qemu-system-x86_64').stat().st_size,'ELF')
    for src in read(q/'source/packages.json')[:3]:
        f=q/'source'/Path(src['Filename']).name
        need(f.stat().st_size==int(src['Size']) and E.sha(f)==src['SHA256'],'SOURCE')
    flags=read(q/'build/compile_commands.json')
    need(len(flags)>1000 and all('-fno-stack-protector' not in f['command'] and '-fsanitize' not in f['command'] for f in flags)
         and sum('-fstack-protector-strong' in f['command'] for f in flags)>1000,'FLAGS')
    last=plan['created_ns']
    processes=set()
    reports={}
    models={}
    for role in POPULATION:
        d=q/role
        label=role.split('-')[0]
        n=int(role[-1])
        start=read(d/'start.json')
        obs=read(d/'process.json')
        end=read(d/'end.json')
        args=paused(plan[label],n,plan['firmware'])
        need(start['argv']==args and start['firmware']==plan['firmware'] and start['tool']==plan[label],'START')
        ticks=process(obs,plan[label],args)
        processes.add((obs['pid'],ticks))
        need(last<start['started_ns']<end['ended_ns']<start['started_ns']+120*10**9
             and end['exit']==0 and end['messages']==6+481*n and end['stderr']==E.sha(d/'stderr.log')
             and not (d/'stderr.log').read_bytes() and end['transcript']==E.sha(d/'exchange.jsonl'),'END')
        last=end['ended_ns']
        model=parse(objects(d/'exchange.jsonl'),n,label)
        if label=='installed':models[n]=model
        else:compare(models[n],model)
        reports[role]=dict(model=E.identity(model),capture=E.sha(d/'exchange.jsonl'),process=E.sha(d/'process.json'))
    need(len(processes)==4,'PROCESS_REUSE')
    return dict(schema=1,plan=E.sha(q/'plan.json'),previous=PLAN,models=reports,last_ns=last,paused=4,guest_boots=0,expansion=467,
                properties_per_cpu=480,readable_per_cpu=478,matching_errors=['legacy-memory','crash-information'])

def guest_args(plan,run):
    r=run['runtime_session']+'/r'
    return [plan['local']['path'],*prefix(2,plan['firmware']),'-drive','file='+r+'/working.img,format=raw,cache=writeback',
      '-serial','file:'+r+'/qemu-serial.log','-debugcon','file:'+r+'/qemu-debugcon.log','-global','isa-debugcon.iobase=0x402',
      '-d','guest_errors','-D',r+'/qemu-trace.log',*DEVICES,'-display','none','-monitor','unix:'+r+'/hmp.sock,server=on,wait=off',
      '-qmp','unix:'+r+'/qmp.sock,server=on,wait=off','-chardev','socket,path='+r+'/gdb.sock,server=on,wait=off,id=agent_gdb',
      '-gdb','chardev:agent_gdb','-daemonize','-pidfile',r+'/qemu.pid','-uuid',run['vm_id']]

def binding(plan,series,run,boot,launch,obs,frames):
    need(plan['local']['sha256']==PRIVATE and plan['firmware']['sha256']==FIRMWARE,'AUTHORITY')
    args=guest_args(plan,run)
    need(launch['argv']==args and launch['firmware']==[plan['firmware']] and
         launch['qemu_version'].splitlines()[0]==plan['local']['version'] and not launch['fault_trace'],'LAUNCH')
    ticks=process(obs,plan['local'],args)
    need(boot['pid']==obs['pid']==int(boot['process_stat'].split()[0]) and boot['process_stat'].split()[21]==ticks
         and obs['host_boot']==plan['host_boot']==launch['host_boot_id'] and not obs['overrides'] and not obs['tracer_pid'],'LIFETIME')
    need(all(boot[k]==launch[k]==run[k]==obs[k] for k in ('candidate_id','boot_id','launch_id','vm_id'))
         and run['candidate_id']==series['candidate'] and launch['source_sha256']==series['build']
         and launch['elf']['sha256']==run['candidate_elf']==series['elf']
         and launch['image']['sha256']==run['candidate_image']==series['image'],'CANDIDATE')
    need(series['created_ns']<run['started_ns']<launch['monotonic_ns']<obs['observed_ns']<boot['observed_ns']
         <run['finished_ns'] and run['profile']=='q35-tcg-smp2' and run['serial_backend']=='file' and
         run['status']=='COLLECTED' and run['cleanup'] and not run['trace_enabled'] and not run['readback'],'TIMELINE')
    need(len(frames)==26 and [x['payload'] for x in frames]==series['commands'] and
         all(x['sequence']==k and x['handler_status']==0 and x['end_count']==1 and x['vm_id']==run['vm_id']
             and x['classification']=='PASS' for k,x in enumerate(frames,1)),'COMMANDS')
    return dict(pid=obs['pid'],ticks=ticks,vm=run['vm_id'],boot=run['boot_id'],elf=obs['sha256'],commands=len(frames))

def environment(b, E, candidate, commands, repeat, sequence):
    """Select the private tool only for the planned ordinary SMP2 run."""
    q=b/'emulator-qualification'
    plan=read(q/'plan.json')
    series=read(q/'series.json')
    need(1<=repeat<=3 and series['population']==[10,11,12] and
         sequence==series['population'][repeat-1] and series['retries']==0 and
         series['candidate']==candidate and series['commands']==list(commands) and
         len(commands)==26 and series['build']==E.identity(E.manifest()) and
         series['harness']==E.identity(E.manifest(harness=True)),'ORDINARY_SCOPE')
    need(qualify(b,E)==read(q/'qualified.json') and E.sha(q/'qualified.json')==series['proof']
         and series['plan']==E.sha(q/'plan.json') and series['tool']==PRIVATE and
         plan['host_boot']==Path('/proc/sys/kernel/random/boot_id').read_text().strip(),'REQUALIFY')
    denied=('LD_PRELOAD','LD_LIBRARY_PATH','LD_AUDIT','QEMU_MODULE_DIR','QEMU_AUDIO_DRV','QEMU')
    need(not any(os.environ.get(k) for k in denied),'OVERRIDES')
    need(all(E.sha(t['path'])==t['sha256'] for t in [*plan['libraries'],plan['firmware'],plan['local']])
         and Path(plan['local']['path'])==q/'bin/qemu-system-x86_64','LIVE_TOOL')
    return {'QEMU':plan['local']['path']}


def controls(q,plan,series,run,boot,launch,obs,frames):
    import copy
    import timer_emulator as T
    raw=T.objects(q/'local-smp2/exchange.jsonl')
    reference=T.parse(T.objects(q/'installed-smp2/exchange.jsonl'),2,'installed')
    T.compare(reference,T.parse(raw,2,'local'))
    controls=dict(parser={},bindings={},guests=0)
    def reject(kind,case,fn,code):
        try:fn()
        except ValueError as ex:
            assert str(ex)=='QEMU_'+code,(case,ex)
            controls[kind][case]=str(ex)
        else:raise AssertionError(case)
    def change(x,prop,val,idx=0):
        y=[i for i,r in enumerate(x) if r.get('execute')=='qom-get' and r['arguments']['property']==prop][idx]
        x[y+1]['return']=val
    for name,fn,code in [
     ('greeting',lambda v:v[0]['QMP']['version']['qemu'].update(micro=3),'PROTOCOL'),
     ('capability',lambda v:v[1].update(execute='cont'),'REQUEST'),
     ('sequence',lambda v:v[3].update(id=42),'REQUEST'),
     ('reply',lambda v:v[4].update(id=1),'RESPONSE'),
     ('running',lambda v:v[4]['return'].update(running=True),'PRELAUNCH'),
     ('mode',lambda v:v[4]['return'].update(status='paused'),'PRELAUNCH'),
     ('cpu-count',lambda v:v[6]['return'].pop(),'COUNT'),
     ('tid',lambda v:v[6]['return'][1].update({'thread-id':v[6]['return'][0]['thread-id']}),'COUNT'),
     ('socket',lambda v:v[6]['return'][1]['props'].update({'socket-id':1}),'GEOMETRY'),
     ('qom',lambda v:v[6]['return'][0].update({'qom-path':'/other'}),'GEOMETRY'),
     ('model',lambda v:v[8]['return']['model'].update(name='host'),'EXPANSION'),
     ('expansion',lambda v:v[8]['return']['model']['props'].popitem(),'EXPANSION'),
     ('prop-duplicate',lambda v:v[10]['return'].__setitem__(1,v[10]['return'][0]),'PROPERTIES'),
     ('lost',lambda v:v[10]['return'].pop(),'PROPERTIES'),
     ('apic',lambda v:change(v,'apic-id',0,1),'CPU'),
     ('core',lambda v:change(v,'core-id',2,1),'CPU'),
     ('flag-type',lambda v:change(v,'cpuid-0xb',1),'TYPE'),
     ('integer-type',lambda v:change(v,'family',True),'TYPE'),
     ('boolean',lambda v:change(v,'cpuid-0xb',False),'MISMATCH'),
     ('vendor',lambda v:change(v,'vendor','Other'),'MISMATCH'),
     ('family',lambda v:change(v,'family',7),'MISMATCH'),
     ('features',lambda v:change(v,'feature-words',[]),'CPU'),
     ('error',lambda v:change(v,'legacy-memory','1'),'ERROR'),
     ('crash',lambda v:change(v,'crash-information','ok'),'ERROR'),
     ('resume',lambda v:v[-2].update(event='RESUME'),'SHUTDOWN'),
     ('eof',lambda v:v.pop(),'PROTOCOL'),
     ('suffix',lambda v:v.append({}),'PROTOCOL'),
     ('exit',lambda v:v[-4]['return'].update(running=True),'TERMINAL')]:
        data=copy.deepcopy(raw)
        fn(data)
        reject('parser',name,lambda:T.compare(reference,T.parse(data,2,'local')),code)
    sample=[plan,series,run,boot,launch,obs,frames]
    assert T.binding(*sample)['commands']==26
    for name,fn,code in [
     ('authority',lambda v:v[0]['local'].update(sha256=T.INSTALLED),'AUTHORITY'),
     ('tool',lambda v:v[5].update(sha256=T.INSTALLED),'PROCESS'),
     ('path',lambda v:v[5].update(exe='other'),'PROCESS'),
     ('args',lambda v:v[5]['args'].append('-S'),'PROCESS'),
     ('firmware',lambda v:v[4]['firmware'][0].update(sha256='bad'),'LAUNCH'),
     ('cpu',lambda v:v[4]['argv'].__setitem__(6,'host'),'LAUNCH'),
     ('ram',lambda v:v[4]['argv'].__setitem__(10,'1G'),'LAUNCH'),
     ('trace',lambda v:v[5].update(tracer_pid=1),'LIFETIME'),
     ('preload',lambda v:v[5].update(overrides=['LD_PRELOAD']),'LIFETIME'),
     ('pid',lambda v:v[3].update(pid=1),'LIFETIME'),
     ('ticks',lambda v:v[3].update(process_stat=' '.join(['1']*30)),'LIFETIME'),
     ('host',lambda v:v[5].update(host_boot='other'),'LIFETIME'),
     ('vm',lambda v:v[3].update(vm_id='other'),'CANDIDATE'),
     ('boot',lambda v:v[5].update(boot_id='other'),'CANDIDATE'),
     ('kernel',lambda v:v[2].update(candidate_elf='other'),'CANDIDATE'),
     ('image',lambda v:v[2].update(candidate_image='other'),'CANDIDATE'),
     ('source',lambda v:v[1].update(build='other'),'CANDIDATE'),
     ('early',lambda v:v[5].update(observed_ns=1),'TIMELINE'),
     ('cleanup',lambda v:v[2].update(cleanup=False),'TIMELINE'),
     ('frames',lambda v:v[6].pop(),'COMMANDS'),
     ('handler',lambda v:v[6][17].update(handler_status=None),'COMMANDS')]:
        data=copy.deepcopy(sample)
        fn(data)
        reject('bindings',name,lambda:T.binding(*data),code)
    return controls


def verify(b,V,E):
    q=b/'emulator-qualification'
    plan=read(q/'plan.json')
    series=read(q/'series.json')
    proof=qualify(b,E)
    need(proof==read(q/'qualified.json') and E.sha(q/'qualified.json')==series['proof']
         and proof['last_ns']<series['created_ns'] and proof['plan']==series['plan']
         and series['tool']==PRIVATE and series['profile']=='q35-tcg-smp2'
         and series['population']==[10,11,12] and series['retries']==0
         and series['commands']==list(V.module('verify-device-mapping').COMMANDS)
         and series['build']==E.identity(E.manifest()),'SERIES')
    receipts=[read(p) for p in (b/'guest-processes').glob('*.json')]
    private=[p for p in receipts if p['binary']['sha256']==PRIVATE]
    need(len(private)==3 and all(r['binary']['sha256'] in (PRIVATE,INSTALLED) for r in receipts),'EXCLUSIVE_TOOL')
    reports=[]
    previous=series['created_ns']
    for i,number in enumerate(series['population'],1):
        start=read(b/'campaign-attempts'/f'{number:04d}.json')
        finish=read(b/'campaign-attempts'/f'{number:04d}.result.json')
        name='q35-tcg-smp2-'+str(i)
        need(start['sequence']==number and start['profile']==series['profile'] and
             start['candidate_id']==series['candidate'] and start['host_boot_id']==plan['host_boot'] and
             start['path']=='profiles/'+name and finish['status']=='PASS' and
             finish['start_sha256']==E.sha(b/'campaign-attempts'/f'{number:04d}.json'),'START_GUEST')
        directory=b/start['path']
        run=read(directory/'result.json')
        boot=read(directory/'boot-receipt.json')
        launch=read(directory/'launch.json')
        frames=objects(directory/'framed.jsonl')
        rows=[r for r in private if r.get('launch_id')==boot['launch_id']]
        need(len(rows)==1,'UNIQUE_PROCESS')
        r=rows[0]
        obs=dict(r,args=r['argv'],exe=r['binary']['path'],sha256=r['binary']['sha256'])
        need(previous<start['started_ns']<run['started_ns']<run['finished_ns']<finish['finished_ns']
             and finish['result_sha256']==E.sha(directory/'result.json')
             and r['launch_sha256']==E.sha(directory/'launch.json') and
             r['kernel']['sha256']==run['candidate_elf'] and r['firmware'][0]['sha256']==FIRMWARE,
             'PROCESS_RECEIPT')
        previous=finish['finished_ns']
        reports.append(binding(plan,series,run,boot,launch,obs,frames))
        attempts=list((b/'attempts').glob('*-'+name+'/command.json'))
        need(len(attempts)==1,'ATTEMPTS')
        job=read(attempts[0])
        need(job['environment']=={'QEMU':plan['local']['path']} and job['exit_status']==0 and
             job['build_input_sha256']==series['build'] and job['harness_sha256']==series['harness'] and
             job['stdout_sha256']==E.sha(attempts[0].parent/'stdout.log'),'INVOCATION')
    check=controls(q,plan,series,run,boot,launch,obs,frames)
    return dict(qualification=proof,series=E.sha(q/'series.json'),processes=reports,controls=check)
