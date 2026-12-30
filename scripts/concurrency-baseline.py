#!/usr/bin/env python3
"""Own the current functional campaign and the independently recorded workloads."""
import argparse
import datetime
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import memory_evidence as E
import concurrency_current as C

ROOT=E.ROOT
CONDITIONS=[('q35','tcg',1,'normal'),('q35','tcg',2,'normal'),('q35','tcg',4,'normal'),
 ('q35','kvm',4,'normal'),('q35','kvm',8,'normal'),('q35','kvm',24,'normal'),('pc','tcg',4,'normal'),
 ('q35','tcg',4,'nx-disabled'),('q35','kvm',4,'xapic'),('q35','tcg',4,'hub-keyboard'),
 ('q35','kvm',4,'hub-keyboard'),('q35','kvm',4,'high'),('q35','tcg',4,'high-fallback')]


def load(name):
    spec=importlib.util.spec_from_file_location('concurrency_'+name.replace('-','_'),ROOT/'scripts'/(name+'.py'))
    module=importlib.util.module_from_spec(spec);sys.modules[spec.name]=module;spec.loader.exec_module(module);return module


def read(path):return json.loads(path.read_text())

def workload_spec_path():
    if __import__('tsc_current').enabled():return __import__('tsc_current').workload_spec_path(ROOT)
    if __import__('lock_validator_current').enabled():return ROOT/'scripts/lock-workload-spec.json'
    return ROOT/('scripts/per-cpu-workload-spec.json' if __import__('per_cpu_current').enabled()
                 else 'scripts/concurrency-workload-spec.json')

def workload_spec():return read(workload_spec_path())

def measurement_candidate(evidence):return evidence/'candidates'/workload_spec()['measurement_candidate']

def control_candidate(evidence):return evidence/'candidates'/workload_spec()['control_candidate']

def workload_directory(evidence):
    spec=workload_spec()
    root=evidence/'workloads'/spec['evidence_series']
    decision=evidence/'mixed-progress-successor.json'
    if not decision.exists():
        return root
    # A diagnosed interruption keeps all four original paths. Collect both
    # full measurement triplets and both controls in one distinct directory.
    E.require(__import__('timer_bases_current').enabled(),'MIXED_PROGRESS_CONTRACT')
    names=['measurement-kvm8-'+str(i) for i in range(1,4)]+['measurement-kvm24-1']
    prefix=[]
    for name in names:
        directory=root/name
        result=read(directory/'result.json')
        failure=name==names[-1]
        frames=[json.loads(line) for line in (directory/'framed.jsonl').read_text().splitlines()]
        E.require(result['cleanup'] and result['status']==('FAIL' if failure else 'COLLECTED') and
                  result['profile']==('q35-kvm-smp24' if failure else 'q35-kvm-smp8') and
                  result['candidate_id']==E.identity(read(measurement_candidate(evidence)/'candidate.json')) and
                  [row['payload'] for row in frames]==spec['command_order'] and
                  [row['handler_status'] for row in frames]==[0,0,int(failure)] and
                  (not failure or (result['error']=='command-3: exit 1' and
                   frames[-1]['classification']=='HANDLER_STATUS_REJECTED' and
                   E.sha(directory/'qemu-serial.log')==
                   '8cdb8d970966972e110de86ba418248b486a69a245bc7be82cfed9b42f79fd57')),
                  'MIXED_PROGRESS_ORIGINAL')
        prefix.append(dict(role=name,credit=0,boot_id=result['boot_id'],
                           result=E.sha(directory/'result.json'),frames=E.sha(directory/'framed.jsonl')))
    E.require({p.name for p in root.iterdir()}==set(names) and
              read(decision)==dict(schema=1,build=spec['build_input_sha256'],prefix=prefix,
                    reason='NORMAL_FIRST_HANDOFF_AFTER_WINDOW',measurements=[8,8,8,24,24,24],
                    controls=[8,24],additional_attempts=0), 'MIXED_PROGRESS_DECISION')
    return evidence/'workloads'/'mixed-progress'


def verify_stack_usage(evidence, candidate, usage=None):
    """Replay the native limit against the exact recorded compiler inventory."""
    import shlex
    import tempfile
    usage=read(candidate/'stack-usage.json') if usage is None else usage
    original=Path(usage['command_receipt'])
    E.require(original.name=='command.json' and original.parent.parent.name=='attempts',
              'stack command receipt location differs')
    command_path=evidence/'attempts'/original.parent.name/'command.json'
    command=read(command_path);frozen=read(candidate/'candidate.json')
    E.require(E.sha(command_path)==usage['command_sha256'] and command['exit_status']==0 and
              command['build_input_sha256']==frozen['source_sha256'] and
              command['stdout_sha256']==E.sha(command_path.with_name('stdout.log')),
              'stack command/source binding differs')
    E.require(usage.get('elf_sha256',frozen['artifacts']['kernel.elf']['sha256'])==
              frozen['artifacts']['kernel.elf']['sha256']==E.sha(candidate/'kernel.elf'),
              'stack rebuild ELF differs from frozen candidate')
    argv=command['argv']
    E.require(argv[:2]==['make','stack-check'] and all(flag in argv for flag in frozen['profile']),
              'stack candidate build role differs')
    output=command_path.with_name('stdout.log').read_text();expected=set()
    for line in output.splitlines():
        if not line.startswith('gcc '):continue
        words=shlex.split(line)
        if '-c' not in words or '-o' not in words:continue
        source=words[words.index('-c')+1]
        if source.startswith('kernel/') and source.endswith('.c'):
            E.require('-fstack-usage' in words,'compiler invocation omitted stack usage')
            expected.add(str(Path(words[words.index('-o')+1]).with_suffix('.su')))
    E.require(expected and expected==set(usage['files']) and 'stack-check: PASS' in output,
              'stack usage compiler inventory is incomplete')
    sizes=[]
    with tempfile.TemporaryDirectory(prefix='concurrency-stack-replay-') as temporary:
        destination=Path(temporary)
        for name,text in usage['files'].items():
            E.safe(name);target=destination/name;target.parent.mkdir(parents=True,exist_ok=True);target.write_text(text)
            for line in text.splitlines():
                parts=line.split('\t')
                E.require(len(parts)==3 and parts[1].isdigit(),'malformed compiler stack record')
                sizes.append(int(parts[1]))
        proc=subprocess.run(['python3','-B',str(ROOT/'scripts/check-stack-usage.py'),
            '--root',str(destination/'kernel'),'--limit','2048','--report',str(destination/'report.txt')],
            capture_output=True,text=True)
        E.require(proc.returncode==0 and 'stack-check: PASS' in proc.stdout,
                  'native stack limit rejected recorded usage: '+proc.stdout)
    return {'status':'PASS','files':len(expected),'functions':len(sizes),'maximum_bytes':max(sizes),
            'limit_bytes':2048,'elf_sha256':frozen['artifacts']['kernel.elf']['sha256']}


def controlled_environment():
    # All make experiment knobs are controlled; these assignments are inherited
    # by native role builders, whose explicit command-line role flags take priority.
    names=('ARCH_TEST ARCH_NEGATIVE_GP ASSERT_TEST FORMAT_TEST FRAMEBUFFER_REFERENCE IRQ_LATENCY '
           'IRQ_ENTRY_DIAGNOSTIC IRQ_LOCAL_TSC_ORDER SERIAL_PROOF_DIAGNOSTIC SERIAL_PROOF_ID '
           'SELFTEST SELFTEST_AUTORUN CONCURRENCY_MEASURE TSC_CLOCK_TEST').split()
    for key in list(os.environ):
        if key.startswith('HOBBYOS_') and key not in ('HOBBYOS_REVIEW_SCRATCH',
                'HOBBYOS_ARTIFACT_STORAGE_DECLARATION'):del os.environ[key]
    for key in names:os.environ[key]='0'
    os.environ['CONCURRENCY_WAKE_BATCHES']='1'
    names.append('CONCURRENCY_WAKE_BATCHES')
    os.environ['IRQ_LATENCY_DETAILS']='1'
    names.append('IRQ_LATENCY_DETAILS')
    for key in ('KERNEL_EXTRA_CFLAGS','KERNEL_EXTRA_LDFLAGS','MAKEFLAGS','MFLAGS'):os.environ[key]=''
    os.environ.update(DEBUG_ASSERT='1',PYTHONDONTWRITEBYTECODE='1',
        HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks',CONCURRENCY_VALIDATION_CONTRACT=C.NAME,
        CONCURRENCY_EXPECTED_BRANCH=C.BRANCH,CONCURRENCY_BASE_COMMIT=C.BASE,HOBBYOS_EXPECTED_BRANCH=C.BRANCH)
    return {k:os.environ[k] for k in names+['DEBUG_ASSERT','KERNEL_EXTRA_CFLAGS','KERNEL_EXTRA_LDFLAGS','MAKEFLAGS','MFLAGS',
        'HOBBYOS_VALIDATION_CONTRACT','CONCURRENCY_VALIDATION_CONTRACT','CONCURRENCY_EXPECTED_BRANCH','CONCURRENCY_BASE_COMMIT']}


def candidate_capacity_stage(evidence):
    """Existing candidates remove growth allowance only after native replay.

    This does not reduce any estimate or accept another runtime's artifacts.
    Partial/missing roles retain the entire original candidate allowance.
    """
    gate=load('stack-guard-gate');inherited=gate.reusable(evidence,'build')
    if inherited['state']!='REUSABLE':return inherited
    try:
        spec=workload_spec();source=E.identity(E.manifest());proofs={}
        for role in ('debug','production','selftest','framebuffer-reference',
                     spec['measurement_candidate'],spec['control_candidate']):
            candidate=evidence/'candidates'/role
            identity=gate.G.verify_local_candidate(candidate)
            receipt=read(candidate/'candidate.json')
            E.require(receipt['source_sha256']==source,'capacity candidate source differs')
            if role in (spec['measurement_candidate'],spec['control_candidate']):
                key='measurement' if role==spec['measurement_candidate'] else 'control'
                flags=dict(flag.split('=',1) for flag in receipt['profile'])
                E.require(all(flags.get(k)==str(v) for k,v in spec['role_flags'][key].items()),
                          'capacity candidate role differs')
            proofs[role]={'candidate_id':identity,'stack':verify_stack_usage(evidence,candidate)}
    except (ValueError,KeyError,OSError,AssertionError,subprocess.SubprocessError) as error:
        return {'state':'INVALID','reason':str(error)}
    return {'state':'REUSABLE','reason':'All six current candidates, payloads and native stack predicates replayed.',
            'inherited':inherited,'proofs':proofs}


def plan(evidence):
    C.scope('functional-regression');C.audit_sites();C.source_guard()
    G=load('stack-guard-gate');spec=workload_spec()
    E.require(spec['build_input_sha256']==E.identity(E.manifest()),'workload source identity changed')
    for name,digest in spec['implementation_files'].items():E.require(E.sha(ROOT/name)==digest,'workload implementation drift: '+name)
    value={'schema':1,'task':'functional-regression-and-concurrency-baseline','base_branch':'Kernel-Version',
        'base_commit':C.BASE,'base_tree':C.TREE,'work_branch':C.BRANCH,'build_inputs':E.manifest(),
        'harness_inputs':E.manifest(harness=True),'conditions':[{'machine':m,'accel':a,'cpus':n,'profile':p,'ram':'2G','boots':3} for m,a,n,p in CONDITIONS],
        'functional_required_boots':39,'native_families':read(ROOT/'scripts/memory-current-requirements.json')['requirements'],
        'commands':G.DEVICE.V.COMMANDS,'workload_spec':spec,'workload_spec_sha256':E.sha(workload_spec_path()),
        'physical_baseline':'PENDING_PHYSICAL_CAPTURE','historical_replay':'HISTORICAL_REPLAY_UNAVAILABLE for explicitly retired captures'}
    import per_cpu_current as local
    if local.enabled():
        value.update(task='cpu-local-functional-regression',base_branch=local.BRANCH,
                     base_commit=local.BASE,base_tree=local.TREE)
    import validation_resources as resources
    if not (evidence/spec['plan_receipt']).exists():
        durable={'candidates':2*resources.GIB,'functional':3*resources.GIB,'native':2*resources.GIB,'workloads':resources.GIB,'fixtures':512*resources.MIB}
        stages={k:{'state':'MISSING'} for k in durable}
        if __import__('lock_validator_current').enabled():stages['candidates']=candidate_capacity_stage(evidence)
        resources.admit(evidence,stages=stages,durable=durable,
            temporary=256*resources.MIB,scratch=4*resources.GIB,packaging=2*resources.GIB,minimum=resources.NATIVE_FLOOR)
    path=evidence/spec['plan_receipt']
    if path.exists():
        frozen=read(path)
        # The plan preserves its original harness snapshot. Current replay may
        # use an allowed harness correction; candidate inputs and all coverage
        # geometry remain immutable and every attempt retains its own manifest.
        compare=lambda v:{k:x for k,x in v.items() if k!='harness_inputs'}
        E.require(compare(frozen)==compare(value),'immutable campaign plan changed; use a diagnosed successor campaign')
        value=frozen
    else:E.write(path,value)
    return value


def host_thread_fixtures(evidence):
    import tempfile
    from unittest import mock
    import irq_latency_host_authority as host
    with tempfile.TemporaryDirectory(prefix='concurrency-host-threads-') as temporary:
        root=Path(temporary)
        for tid in (10,11,12):
            path=root/str(tid);path.mkdir()
            for name in ('stat','comm','schedstat'):(path/name).write_text('retained-'+name)
        original=host.read
        def disappearing(tid,exception=FileNotFoundError):
            def read(path):
                if path.parent.name==str(tid) and path.name=='stat':raise exception(2,'synthetic thread exit',str(path))
                return original(path)
            return read
        results=[]
        with mock.patch.object(host.os,'sched_getaffinity',return_value={0,1}),mock.patch.object(host,'cgroups',return_value={}):
            rows,skips=host.snapshot_threads(root,{10,12},allow_transient_auxiliary=True)
            E.require(len(rows)==3 and not skips,'thread fixture positive')
            with mock.patch.object(host,'read',side_effect=disappearing(11)):
                rows,skips=host.snapshot_threads(root,{10,12},allow_transient_auxiliary=True)
                E.require({r['tid'] for r in rows}=={10,12} and [r['tid'] for r in skips]==[11],'auxiliary exit was not precisely recorded')
            for name,tid,required,allow,exception in [('strict-historical',11,{10,12},False,FileNotFoundError),
                ('vanished-vcpu',10,{10,12},True,FileNotFoundError),('vanished-main',12,{10,12},True,FileNotFoundError),
                ('auxiliary-permission',11,{10,12},True,PermissionError),('missing-required',None,{10,12,99},True,FileNotFoundError)]:
                rejected=False
                with mock.patch.object(host,'read',side_effect=disappearing(tid,exception)):
                    try:host.snapshot_threads(root,required,allow_transient_auxiliary=allow)
                    except (OSError,ValueError):rejected=True
                E.require(rejected,'host thread mutation accepted: '+name);results.append(name)
    W=load('verify-concurrency-baseline')
    sample={'vm_pid':12,'qmp_identity':{'cpus':[{'thread-id':10}]},'threads':[{'tid':10},{'tid':12}],
        'collection_begin_ns':1,'collection_end_ns':4,'vanished_auxiliary_threads':[{'tid':11,'errno':2,
        'reason':'AUXILIARY_THREAD_EXITED_DURING_SNAPSHOT','collection_begin_ns':2,'collection_end_ns':3}]}
    W.auxiliary_thread_coverage(sample)
    for name,tid in [('excluded-vcpu',10),('excluded-main',12)]:
        sample['vanished_auxiliary_threads'][0]['tid']=tid;rejected=False
        try:W.auxiliary_thread_coverage(sample)
        except ValueError:rejected=True
        E.require(rejected,'host exclusion accepted: '+name);results.append(name)
    E.write(evidence/'host-thread-fixtures.json',{'status':'PASS','synthetic':True,'negative_cases':results,
        'producer_sha256':E.sha(ROOT/'scripts/irq_latency_host_authority.py'),'verifier_sha256':E.sha(ROOT/'scripts/verify-concurrency-baseline.py')})


def clock_repair_host(evidence):
    H=load('irq-latency-host');G=load('memory-observation-gate')
    selected=evidence/'clock-repair-host-selection.json'
    if __import__('per_cpu_current').enabled() and selected.exists():
        verify_clock_repair_host(evidence)
        return
    output=evidence/'clock-repair-host'
    if __import__('per_cpu_current').enabled() and output.exists():
        output=evidence/'clock-repair-host-revisions'/G.stamp()
    output.mkdir(parents=True,exist_ok=False);rows=[]
    for mode,extra in H.MODES.items():
        for subject in ('pvclock','clocksource'):
            binary=output/(subject+'-'+mode)
            argv=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror',
                '-fno-pie','-no-pie',*extra,*H.subject_flags(subject),*H.SUBJECTS[subject],'-o',str(binary)]
            built=G.run(output,binary.name+'-compile',argv)
            executed=G.run(output,binary.name,[str(binary)],
                {'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
            E.require((executed/'stdout.log').read_text()==H.EXPECTED[subject],'clock repair hosted producer result')
            row={'subject':subject,'mode':mode,'binary_sha256':E.sha(binary),
                'sources':{name:E.sha(ROOT/name) for name in H.SUBJECTS[subject]},
                'compile':built.relative_to(output).as_posix(),'execute':executed.relative_to(output).as_posix()}
            if subject=='clocksource':
                reference=G.run(output,binary.name+'-reference-acquisition',[str(binary),'--reference-acquisition'],
                    {'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
                E.require((reference/'stdout.log').read_text()==
                    'KVM reference acquisition: PASS controller_cases=5 tolerance_ppm=10000 max_attempts=4\n',
                    'bounded reference acquisition producer result')
                row['reference_execute']=reference.relative_to(output).as_posix()
            rows.append(row)
    load('request-telemetry-host').run(output/'request-pvclock',actual_pvclock=True)
    load('clocksource-fixtures').run(output/'clocksource-normal',output/'clocksource-fixtures')
    E.write(output/'result.json',{'schema':1,'build_input_sha256':E.identity(E.manifest()),'rows':rows})
    if __import__('per_cpu_current').enabled():
        E.write(selected,{'path':output.relative_to(evidence).as_posix(),
            'receipt_sha256':E.sha(output/'result.json')})


def verify_clock_repair_host(evidence):
    H=load('irq-latency-host');output=evidence/'clock-repair-host'
    selected=evidence/'clock-repair-host-selection.json'
    if __import__('per_cpu_current').enabled() and selected.exists():
        selection=read(selected);E.safe(selection['path']);output=evidence/selection['path']
        E.require(selection['receipt_sha256']==E.sha(output/'result.json'),'clock host selected receipt changed')
    receipt=read(output/'result.json')
    E.require(receipt['schema']==1 and receipt['build_input_sha256']==E.identity(E.manifest()),'clock repair host source binding')
    expected={(subject,mode) for subject in ('pvclock','clocksource') for mode in H.MODES};seen=set()
    for row in receipt['rows']:
        key=row['subject'],row['mode'];E.require(key in expected and key not in seen,'clock host duplicate/missing mode');seen.add(key)
        binary=output/(row['subject']+'-'+row['mode'])
        E.require(E.sha(binary)==row['binary_sha256'],'clock host binary differs')
        E.require(row['sources']=={name:E.sha(ROOT/name) for name in H.SUBJECTS[row['subject']]},
                  'clock host actual producer changed')
        for name in (('compile','execute','reference_execute') if row['subject']=='clocksource' else ('compile','execute')):
            E.safe(row[name]);path=output/row[name];command=read(path/'command.json')
            E.require(command['exit_status']==0 and command['build_input_sha256']==receipt['build_input_sha256'] and
                command['stdout_sha256']==E.sha(path/'stdout.log'),'clock host failed/altered command')
        E.require((output/row['execute']/'stdout.log').read_text()==H.EXPECTED[row['subject']],'clock host semantic output differs')
        argv=read(output/row['compile']/'command.json')['argv']
        required=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
            *H.MODES[row['mode']],*H.subject_flags(row['subject']),*H.SUBJECTS[row['subject']],'-o']
        E.require(argv[:-1]==required and Path(argv[-1]).name==binary.name and
            read(output/row['execute']/'command.json')['argv']==[argv[-1]],'clock host compile/execute identity differs')
        if row['subject']=='clocksource':
            reference=output/row['reference_execute']
            E.require(read(reference/'command.json')['argv']==[argv[-1],'--reference-acquisition'] and
                (reference/'stdout.log').read_text()==
                'KVM reference acquisition: PASS controller_cases=5 tolerance_ppm=10000 max_attempts=4\n',
                'clock reference acquisition execution differs')
    E.require(seen==expected,'clock repair hosted sanitizer coverage incomplete')
    load('request-telemetry-host').verify(output/'request-pvclock',actual_pvclock=True)
    load('clocksource-fixtures').verify(output/'clocksource-fixtures')
    return {'status':'PASS','decoder_controller_executions':6,'reference_acquisition_executions':3,
            'actual_request_executions':3}


def host(evidence):
    clock_repair_host(evidence)
    host_thread_fixtures(evidence)
    G=load('memory-observation-gate');binary=evidence/'host-binaries';binary.mkdir(exist_ok=True)
    attempts=[];recorder_rows=[]
    for mode in ('normal','undefined','address'):
        flags=[] if mode=='normal' else ['-fsanitize='+mode,'-fno-sanitize-recover=all','-fno-omit-frame-pointer','-no-pie']
        target=binary/('recorder-'+mode)
        argv=['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-pthread','-ffunction-sections','-fdata-sections',
              '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_CONCURRENCY_MEASURE=1','-DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32',*flags,'scripts/concurrency-baseline-host.c',
              'kernel/src/core/concurrency_measurement.c','kernel/src/core/spinlock.c','kernel/src/libc/string.c',
              *(['-DHOBBYOS_PREEMPT_HOST_TEST=1','scripts/per-cpu-host-boundary.c','kernel/src/core/preempt.c'] if __import__('per_cpu_current').enabled() else []),
              '-Wl,--gc-sections','-o',str(target)]
        built=G.run(evidence,'recorder-build-'+mode,argv)
        executed=G.run(evidence,'recorder-run-'+mode,[str(target)])
        attempts += [built,executed]
        raw=load('verify-concurrency-baseline').records((executed/'stdout.log').read_text().splitlines())
        reference_proof=load('concurrency-baseline-fixtures').reference_fixtures(raw)
        E.require(reference_proof['positive']['uncertain_rejected_acquisitions']==1 and
            reference_proof['positive']['completed_groups']==1,'actual C producer reference population')
        E.write(executed/'reference-fixtures.json',reference_proof)
        recorder_rows.append({'mode':mode,'binary_sha256':E.sha(target),
            'producer_sha256':E.sha(ROOT/'scripts/concurrency-baseline-host.c'),
            'compile':built.relative_to(evidence).as_posix(),
            'execute':executed.relative_to(evidence).as_posix()})
    attempts.append(G.run(evidence,'command-policy',['python3','-B','scripts/test-command-policy.py']))
    p=subprocess.run(['make','-n','kernel-check','CONCURRENCY_MEASURE=1','SELFTEST=0'],capture_output=True,text=True)
    E.require(p.returncode and 'requires SELFTEST=1' in p.stderr,'invalid recorder role was not rejected')
    E.write(evidence/'invalid-role.json',{'argv':p.args,'exit_status':p.returncode,'stdout':p.stdout,'stderr':p.stderr})
    for name,flags in [('wake-production',['SELFTEST=0','CONCURRENCY_WAKE_BATCHES=32']),('wake-invalid',['SELFTEST=1','CONCURRENCY_WAKE_BATCHES=31'])]:
        checked=subprocess.run(['make','-n','kernel-check',*flags],capture_output=True,text=True)
        E.require(checked.returncode and 'CONCURRENCY_WAKE_BATCHES' in checked.stderr,'invalid wake geometry role accepted')
        E.write(evidence/(name+'.json'),{'argv':checked.args,'exit_status':checked.returncode,'stdout':checked.stdout,'stderr':checked.stderr})
    E.write(evidence/'host.json',{'schema':2,'status':'PASS','actual_c_modes':['normal','ubsan','asan'],
        'build_input_sha256':E.identity(E.manifest()),'recorder_rows':recorder_rows,
        'attempts':[x.relative_to(evidence).as_posix() for x in attempts]})


def verify_host(evidence):
    """Recompute hosted record predicates and bind actual C compile/run inputs."""
    clock=verify_clock_repair_host(evidence);receipt=read(evidence/'host.json')
    E.require(receipt['schema']==2 and receipt['status']=='PASS' and
              receipt['build_input_sha256']==E.identity(E.manifest()),'host recorder source binding')
    E.require([r['mode'] for r in receipt['recorder_rows']]==['normal','undefined','address'],
              'host recorder sanitizer coverage')
    E.require(len(receipt['attempts'])==7 and len(set(receipt['attempts']))==7,'host attempt coverage')
    commands={}
    for name in receipt['attempts']:
        E.safe(name);path=evidence/name;command=read(path/'command.json')
        E.require(command['exit_status']==0 and command['build_input_sha256']==receipt['build_input_sha256'] and
                  command['stdout_sha256']==E.sha(path/'stdout.log'),'host command or raw output differs')
        commands[name]=command
    negatives=0
    for row in receipt['recorder_rows']:
        mode=row['mode'];binary=evidence/'host-binaries'/('recorder-'+mode)
        E.require(E.sha(binary)==row['binary_sha256'] and
                  E.sha(ROOT/'scripts/concurrency-baseline-host.c')==row['producer_sha256'],
                  'host recorder binary/producer differs')
        flags=[] if mode=='normal' else ['-fsanitize='+mode,'-fno-sanitize-recover=all','-fno-omit-frame-pointer','-no-pie']
        expected=['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror','-pthread','-ffunction-sections','-fdata-sections',
            '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_CONCURRENCY_MEASURE=1','-DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32',*flags,
            'scripts/concurrency-baseline-host.c','kernel/src/core/concurrency_measurement.c',
            'kernel/src/core/spinlock.c','kernel/src/libc/string.c',
            *(['-DHOBBYOS_PREEMPT_HOST_TEST=1','scripts/per-cpu-host-boundary.c','kernel/src/core/preempt.c'] if __import__('per_cpu_current').enabled() else []),
            '-Wl,--gc-sections','-o']
        argv=commands[row['compile']]['argv']
        E.require(argv[:-1]==expected and Path(argv[-1]).name==binary.name and
                  commands[row['execute']]['argv']==[argv[-1]],'host recorder compile/execute role differs')
        path=evidence/row['execute'];raw=load('verify-concurrency-baseline').records((path/'stdout.log').read_text().splitlines())
        proof=load('concurrency-baseline-fixtures').reference_fixtures(raw)
        E.require(proof==read(path/'reference-fixtures.json') and
                  proof['positive']['uncertain_rejected_acquisitions']==1 and
                  proof['positive']['completed_groups']==1,'host reference producer replay differs')
        negatives+=len(proof['cases'])
    policy=commands[receipt['attempts'][-1]]
    registry_executions=33 if __import__('lock_validator_current').enabled() else 27
    E.require(policy['argv']==['python3','-B','scripts/test-command-policy.py'] and
        (evidence/receipt['attempts'][-1]/'stdout.log').read_text().endswith(
            f'command-policy: PASS actual_registry_executions={registry_executions}\n'),'real registry role suite differs')
    return {'status':'PASS','clock':clock,'recorder_modes':3,'reference_negative_executions':negatives,
            'actual_registry_executions':registry_executions}


def build(evidence):
    G=load('stack-guard-gate');G.build(evidence)
    flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=0','CONCURRENCY_MEASURE=1','CONCURRENCY_WAKE_BATCHES='+str(workload_spec()['wake_batches'])]
    if __import__('lock_validator_current').enabled():flags.append('LOCK_VALIDATOR=1')
    before=E.identity(E.manifest());attempts=[]
    for target in ('kernel-check','image'):
        attempts.append(G.G.run(evidence,'measurement-'+target,['make',target,'JOBS=4',*flags]))
    G.G.save_candidate(measurement_candidate(evidence),flags,before,attempts)
    G.G.run(evidence,'measurement-stack',['make','stack-check','JOBS=4',*flags])
    control_flags=[str(k)+'='+str(v) for k,v in workload_spec()['role_flags']['control'].items()]
    control_attempts=[G.G.run(evidence,'control-'+target,['make',target,'JOBS=4',*control_flags]) for target in ('kernel-check','image')]
    G.G.save_candidate(control_candidate(evidence),control_flags,before,control_attempts)
    G.G.run(evidence,'control-stack',['make','stack-check','JOBS=4',*control_flags])
    E.write(evidence/'measurement-build.json',{'status':'PASS','candidate_id':G.G.verify_local_candidate(measurement_candidate(evidence))})


def attempt(evidence,name,fn):
    directory=evidence/'steps';directory.mkdir(exist_ok=True)
    stamp=datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%dT%H%M%S.%fZ')
    started=directory/(stamp+'-'+name+'.started.json')
    E.write(started,{'name':name,'status':'STARTED','build_input_sha256':E.identity(E.manifest()),'harness_sha256':E.identity(E.manifest(harness=True))})
    error=None
    try:fn()
    except Exception as caught:error=str(caught)
    E.write(started.with_name(started.name.replace('.started.','.finished.')),
        {'name':name,'status':'FAIL' if error else 'PASS','error':error,'started_sha256':E.sha(started)})
    print(json.dumps({'step':name,'status':'FAIL' if error else 'PASS','error':error}),flush=True)
    return error


def fault_coverage(evidence, family, *, allow_launch=True):
    """Resume complete native fault captures without manufacturing another boot."""
    S=load('stack-guard-gate');V=load('verify-memory-observation')
    import validation_resources as resources
    import validation_retention as retention
    if family=='stack':
        index=evidence/'stack-experiments.json'
        if index.exists():return S.experiment_proof(evidence)
        cases=[(kind,profile,'stacktest '+('overflow' if kind=='stack-overflow' else 'timeout'))
            for kind,profiles in S.plan()['destructive_profiles'].items() for profile in profiles]
        prefix='stack-experiments'
    elif family=='translation':
        index=evidence/'tlb-failure-experiments.json'
        cases=[(kind,'q35-kvm-smp4','tlbtest '+kind) for kind in ('delayed-response','context-failure')]
        prefix='expected-failures'
    else:
        E.require(family=='null','unknown fault family')
        index=evidence/'low-destructive.json'
        if index.exists():return S.D.D.destructive_proof(evidence)
        cases=[('null-read',profile,'lowmap crash') for profile in S.D.D.plan()['null_destructive_profiles']]
        prefix='null-faults'
    selected=[];failures=[]
    for kind,profile,payload in cases:
        chosen=None;proof=None;previous_failure=None
        for path in sorted((evidence/prefix).glob('*/result.json')):
            raw=read(path)
            if raw['profile']!=profile or raw['candidate_id']!=E.identity(read(evidence/'candidates/selftest/candidate.json')):
                continue
            framed=path.parent/'framed.jsonl'
            if not framed.exists():continue
            command_rows=[json.loads(line) for line in framed.read_text().splitlines()]
            if [row['payload'] for row in command_rows]!=[payload]:continue
            try:valid=V.verify_run(path.parent/'qemu-serial.log',failure_experiment=kind)
            except (ValueError,KeyError,OSError,AssertionError) as error:
                if command_rows[0].get('schema')==28:
                    previous_failure={'experiment':kind,'profile':profile,'path':str(path.parent),
                        'reason':'An existing terminal attempt still fails native replay; diagnose before another boot: '+str(error)}
                continue
            E.require(chosen is None,'multiple valid native fault captures require an explicit selection')
            chosen=path.parent;proof=valid
        if chosen is None and previous_failure is not None:
            failures.append(previous_failure);continue
        if chosen is None:
            E.require(allow_launch,'read-only fault replay has incomplete coverage: '+kind+' '+profile)
            _,accel,cpu=profile.split('-');chosen=evidence/prefix/(kind+'-'+profile+'-'+S.G.stamp())
            resources.before_step(evidence,'runtime')
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(chosen),
                '--candidate',str(evidence/'candidates/selftest'),'--machine','q35','--accel',accel,
                '--smp',cpu[3:],'--serial-backend','file','--fault-trace','--command',payload]
            try:S.G.run(evidence,kind+'-'+profile,argv)
            except RuntimeError:
                E.require((chosen/'result.json').is_file(),'fault collection lacks an attempt receipt')
            try:proof=V.verify_run(chosen/'qemu-serial.log',failure_experiment=kind)
            except (ValueError,KeyError,OSError,AssertionError) as error:
                failures.append({'experiment':kind,'profile':profile,'path':str(chosen),'reason':str(error)})
        if proof is not None:
            retention.retire_run(chosen)
            selected.append({'kind':kind,'profile':profile,'path':chosen.relative_to(evidence).as_posix(),'proof':proof})
    E.require(not failures,'native fault coverage incomplete: '+json.dumps(failures))
    if family=='stack':value={'schema':1,'runs':[{'path':row['path'],'experiment':row['kind']} for row in selected]}
    elif family=='translation':value={row['kind']:row['path'] for row in selected}
    else:value={row['profile']:{'path':row['path'],'result_sha256':E.sha(evidence/row['path']/'result.json'),
                              'proof':row['proof']} for row in selected}
    if index.exists():E.require(read(index)==value,'native fault index replay differs')
    else:E.write(index,value)
    return selected


def functional(evidence):
    S=load('stack-guard-gate');G=S.G;D=S.DEVICE
    # Each supplementary series remains independent if another scope fails.
    errors=[]
    scopes=[('tlb-matrix',evidence),('nx-disabled',evidence/'nx-disabled'),('xapic',evidence/'xapic'),
            ('hub-keyboard',evidence/'hub-keyboard'),('high-ram',evidence/'high-ram'),
            ('high-ram-fallback',evidence/'high-ram-fallback'),('framebuffer-reference',evidence/'framebuffer-reference')]
    for scope,path in scopes:
        path.mkdir(exist_ok=True)
        ref=scope=='framebuffer-reference'
        error=attempt(evidence,scope,lambda scope=scope,path=path,ref=ref:G.runtime(path,scope=scope,
            commands=D.V.REFERENCE_COMMANDS if ref else D.V.COMMANDS,
            candidate=evidence/'candidates'/('framebuffer-reference' if ref else 'selftest'),
            validation=(lambda p:D.V.verify_run(p,True)) if ref else D.V.verify_complete_run,serial_backend='file'))
        if error:errors.append([scope,error])
    for name,fn in [('stack-faults',lambda path:fault_coverage(path,'stack')),('taskman-lifetime',S.taskman_peak),
                    ('translation-faults',lambda path:fault_coverage(path,'translation')),('null-faults',lambda path:fault_coverage(path,'null'))]:
        error=attempt(evidence,name,lambda fn=fn:fn(evidence))
        if error:errors.append([name,error])
    native=load('memory-current-regression')
    requirements = native.inventory()['requirements']
    requirements = [r for r in requirements if r['key'] != 'section-layout'] + [r for r in requirements if r['key'] == 'section-layout']
    for requirement in requirements:
        key=requirement['key']
        selection_path=evidence/'regression-selection.json'
        selected=read(selection_path) if selection_path.is_file() else {}
        if key in selected:
            error=attempt(evidence,'replay-native-'+key,
                lambda key=key:native.replay_family(evidence,key,evidence/selected[key]))
            if error:errors.append([key,error])
            continue
        if key=='section-layout':
            error=attempt(evidence,'layout-candidates',lambda:native.layout_roles(evidence))
            if error:errors.append(['layout-candidates',error]);continue
        error=attempt(evidence,'native-'+key,lambda key=key:native.collect_family(evidence,key))
        if error:errors.append([key,error])
    if not errors:native.finalize(evidence)
    E.require(not errors,'functional obligations incomplete: '+json.dumps(errors))


def workload_run(directory,candidate,cpus,control=False):
    V=load('verify-memory-observation');W=load('verify-concurrency-baseline')
    verified_candidate=load('memory-observation-gate').verify_local_candidate(candidate)
    identity=read(candidate/'candidate.json');spec=workload_spec()
    E.require(identity['source_sha256']==spec['build_input_sha256'],'workload candidate source differs from frozen specification')
    flags=dict(flag.split('=',1) for flag in identity['profile'])
    E.require(all(flags.get(key)==str(value) for key,value in spec['role_flags']['control' if control else 'measurement'].items()),'workload role/geometry differs from frozen specification')
    info=read(directory/'result.json');E.require(info['status']=='COLLECTED' and info['cleanup'], 'workload run/cleanup failed')
    E.require(info['candidate_id']==E.identity(read(candidate/'candidate.json')) and info['profile']==f'q35-kvm-smp{cpus}', 'workload candidate/profile mismatch')
    serial,ends=V.FOUNDATION.complete_serial(directory/'qemu-serial.log')
    E.require(not V.FOUNDATION.boot_errors({'smp':str(cpus)},serial),'workload guest boot/fault contract')
    rows=[json.loads(x) for x in (directory/'framed.jsonl').read_text().splitlines()]
    E.require([r['payload'] for r in rows]==workload_spec()['command_order'] and
              [r['sequence'] for r in rows]==[1,2,3], 'workload command order/completeness')
    results=[]
    for row in rows:
        profile={'name':info['profile'],'vm_id':info['vm_id'],'smp':str(cpus)}
        errors=V.FOUNDATION.validate_transaction(row,serial,ends,profile,info['candidate_elf'],directory)
        E.require(not errors,'workload framed transport: '+'; '.join(errors))
        E.require(row['handler_status']==0,'workload handler failed')
        result=W.reduce_workload(V.FOUNDATION.transaction_segment(serial,row),row['payload'].split()[1],cpus,not control,workload_spec()['wake_batches'])
        if not control:
            E.require(result['coverage_status']=='PASS','workload defining behavior inconclusive')
            spec=workload_spec();expected=spec.get('observation_schema_by_source',{}).get(
                str(result['session']['source']),spec['observation_schema'])
            E.require(result['session']['schema']==expected,'workload observation schema differs from frozen specification')
        raw={'serial':'qemu-serial.log','serial_sha256':E.sha(directory/'qemu-serial.log'),
             'framed':'framed.jsonl','framed_sha256':E.sha(directory/'framed.jsonl'),
             'command_sequence':row['sequence'],'candidate_id':info['candidate_id'],'boot_id':info['boot_id']}
        result['raw_evidence']=raw
        if not control:
            for metric in [*result['metrics'].values(),result['accounting'],result['empty_bracket']]:
                metric['raw_evidence']=raw
            for cpu in result['cpus']:
                for key in ('accounting','empty_bracket'):cpu[key]['raw_evidence']=dict(raw,cpu=cpu['slot'])
        results.append(result)
    authority = W.environment_authority(directory,info,results)
    # Match the JSON protocol's string object keys at the publication boundary.
    return json.loads(E.canonical({'status':'PASS','vm_id':info['vm_id'],'boot_id':info['boot_id'],'candidate_id':info['candidate_id'],
            'workloads':results,'timing_authority':authority}))


def workloads(evidence):
    G=load('memory-observation-gate');rows=[]
    for control in (False,True):
        candidate=(control_candidate(evidence) if control else measurement_candidate(evidence))
        for cpus in (8,24):
            for repeat in range(1,2 if control else 4):
                name=f'{"control" if control else "measurement"}-kvm{cpus}-{repeat}'
                path=workload_directory(evidence)/('controls' if control else '')/name
                argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(path),'--candidate',str(candidate),
                      '--machine','q35','--accel','kvm','--smp',str(cpus),'--serial-backend','file']
                for command in workload_spec()['command_order']:argv+=['--command',command]
                def run():
                    if not (path/'workload-proof.json').is_file():G.run(evidence,name,argv)
                    value=workload_run(path,candidate,cpus,control)
                    if (path/'workload-proof.json').is_file():
                        E.require(read(path/'workload-proof.json')==value,'completed workload replay differs')
                    else:E.write(path/'workload-proof.json',value)
                    rows.append({'path':path.relative_to(evidence).as_posix(),'cpus':cpus,'control':control,'repeat':repeat})
                error=attempt(evidence,name,run)
                E.require(not error,'workload series interrupted; retain attempts and diagnose: '+str(error))
    index={'status':'PASS','runs':rows}
    if (evidence/'workloads.json').is_file():E.require(read(evidence/'workloads.json')==index,'workload index changed')
    else:E.write(evidence/'workloads.json',index)
    authority=timing_authority(evidence,index)
    if (evidence/'timing-authority.json').is_file():
        E.require(read(evidence/'timing-authority.json')==authority,'timing authority replay differs')
    else:E.write(evidence/'timing-authority.json',authority)
    effects=observer_effects(evidence,index)
    if (evidence/'observer-effects.json').is_file():
        E.require(read(evidence/'observer-effects.json')==effects,'observer comparison replay differs')
    else:E.write(evidence/'observer-effects.json',effects)


def unique_runs(rows, expected_count):
    E.require(len(rows)==expected_count and
              len({r['boot_id'] for r in rows})==expected_count and
              len({r['vm_id'] for r in rows})==expected_count,
              'missing or duplicated boot/VM identity')


def timing_authority(evidence,index):
    result={'schema':1,'runs':[]}
    measured={8:[],24:[]}
    for row in index['runs']:
        proof=read(evidence/row['path']/'workload-proof.json')
        result['runs'].append(dict(row,authority=proof['timing_authority']))
        if not row['control']:measured[row['cpus']].append(proof['timing_authority']['status'])
    for cpus,values in measured.items():
        E.require(len(values)==3,'timing authority repetition coverage')
        result['smp'+str(cpus)]='QUALIFIED' if all(v=='QUALIFIED' for v in values) else 'NOT_AUTHORITATIVE'
    return result


def observer_effects(evidence,index):
    """Describe matched geometry without subtracting estimated observer cost."""
    rows=[]
    for cpus in (8,24):
        controls=[row for row in index['runs'] if row['cpus']==cpus and row['control']]
        observed=[row for row in index['runs'] if row['cpus']==cpus and not row['control']]
        E.require(len(controls)==1 and len(observed)==3,'observer/control repetition coverage')
        control=read(evidence/controls[0]['path']/'workload-proof.json')
        for name in ('wake-churn','cpu-batch','mixed-priority'):
            baseline=next(row for row in control['workloads'] if row['workload']==name)
            control_rate=baseline['operations']*1e9/baseline['elapsed_ns']
            measurements=[]
            for entry in observed:
                proof=read(evidence/entry['path']/'workload-proof.json')
                work=next(row for row in proof['workloads'] if row['workload']==name)
                rate=work['operations']*1e9/work['elapsed_ns']
                E.require(work['workers']==baseline['workers'],'observer/control geometry differs')
                if name=='wake-churn':E.require(work['operations']==baseline['operations'],'fixed work changed in control')
                measurements.append({'path':entry['path'],'candidate_id':proof['candidate_id'],
                    'boot_id':proof['boot_id'],'elapsed_ns':work['elapsed_ns'],'operations':work['operations'],
                    'operations_per_second':rate,'elapsed_ratio_to_control':work['elapsed_ns']/baseline['elapsed_ns'],
                    'throughput_ratio_to_control':rate/control_rate,
                    'operations_by_class':{str(klass):sum(w['operations'] for w in work['worker_rows'] if w['class']==klass)
                                           for klass in (0,1)},
                    'matched_empty_bracket':work['empty_bracket'],'timing_authority':proof['timing_authority']['status']})
            rows.append({'cpus':cpus,'workload':name,'workers':baseline['workers'],
                'control':{'path':controls[0]['path'],'candidate_id':control['candidate_id'],
                    'boot_id':control['boot_id'],'elapsed_ns':baseline['elapsed_ns'],'operations':baseline['operations'],
                    'operations_per_second':control_rate,'timing_authority':control['timing_authority']['status'],
                    'operations_by_class':{str(klass):sum(w['operations'] for w in baseline['worker_rows'] if w['class']==klass)
                                           for klass in (0,1)}},
                'instrumented':measurements})
    return {'schema':1,'workload_spec_sha256':E.sha(workload_spec_path()),'comparisons':rows,
        'method':'Three instrumented boots and one recorder-disabled boot per topology; identical frozen geometry.',
        'elapsed_boundary':'Barrier release through workload completion, before handle retirement and serial export.',
        'limitation':'One control boot does not isolate observer cost from run variation. Ratios are descriptive, with no correction or subtraction from any measured interval.'}


def production_absence(data,role):
    for token in (b'concurrency_measurement',b'cmd_concurrency',b'[CONCURRENCY]',b'g_concurrency'):
        E.require(token not in data,'concurrency observation linked in '+role)


def production(evidence):
    S=load('stack-guard-gate');S.DEVICE.production(evidence)
    for role in ('production','debug'):
        data=(evidence/'candidates'/role/'kernel.elf').read_bytes()
        production_absence(data,role)


def fixtures(evidence):
    W=read(evidence/'workloads.json');row=next(x for x in W['runs'] if not x['control'])
    fixture=load('concurrency-baseline-fixtures')
    if (evidence/'concurrency-fixtures').exists():
        fixture.replay(evidence/row['path'],evidence/'concurrency-fixtures',measurement_candidate(evidence))
    else:fixture.run(evidence/row['path'],evidence/'concurrency-fixtures',measurement_candidate(evidence))
    terminal=read(evidence/'tlb-failure-experiments.json')['context-failure']
    fixture.terminal_fixtures(evidence/terminal,evidence/'terminal-fixtures.json')


def additional_roles(evidence):
    S=load('stack-guard-gate');V=load('verify-memory-observation')
    def framebuffer():
        root=evidence/'framebuffer-reference';series=V.verify_series(root)
        return {'series':series,'runs':[S.DEVICE.V.verify_complete_run(root/name,True)
            for name in read(root/'series.json')['runs']]}
    def translations():
        rows=read(evidence/'tlb-failure-experiments.json')
        E.require(set(rows)=={'delayed-response','context-failure'},'translation failure coverage')
        return {kind:V.verify_run(evidence/name/'qemu-serial.log',failure_experiment=kind)
                for kind,name in rows.items()}
    def readback():
        rows=[]
        for path in sorted((evidence/'diagnostics').glob('*/result.json')):
            raw=read(path)
            if raw['status']=='COLLECTED' and raw['readback']:
                rows.append(S.DEVICE.V.verify_complete_run(path.parent))
        E.require(rows,'no completed independent readback')
        return rows
    def production():
        rows=read(evidence/'production.json')['runs']
        return [S.DEVICE.V.verify_complete_run(evidence/name) for name in rows]
    return [('stack-faults',lambda:S.experiment_proof(evidence)),
            ('taskman-stack-lifetime',lambda:S.taskman_peak_proof(evidence)),
            ('translation-faults',translations),('null-faults',lambda:S.D.D.destructive_proof(evidence)),
            ('framebuffer-reference',framebuffer),('independent-readback',readback),
            ('production-memory-and-readback',production)]


def verify(evidence):
    # Missing obligations fail closed. Native receipts are replayed, never summed
    # from a retrospective PASS ledger alone.
    plan(evidence);host_proof=verify_host(evidence);S=load('stack-guard-gate');G=S.G;V=load('verify-memory-observation')
    candidates={role:G.verify_local_candidate(measurement_candidate(evidence) if role=='measurement' else control_candidate(evidence) if role=='control' else evidence/'candidates'/role) for role in
                ('debug','production','selftest','measurement','control','framebuffer-reference')}
    stack_usage={role:verify_stack_usage(evidence,measurement_candidate(evidence) if role=='measurement'
        else control_candidate(evidence) if role=='control' else evidence/'candidates'/role) for role in candidates}
    ordinary=[]
    for prefix in ('','nx-disabled','xapic','hub-keyboard','high-ram','high-ram-fallback'):
        base=evidence/prefix;series=read(base/'series.json')
        V.verify_series(base)
        for name in series['runs']:
            path=base/name;S.DEVICE.V.verify_complete_run(path);ordinary.append(read(path/'result.json'))
    unique_runs(ordinary,39)
    E.require(all(row['candidate_id']==candidates['selftest'] and not row['readback'] for row in ordinary),
              'ordinary campaign candidate differs or includes a debugger readback')
    native=load('memory-current-regression').verify_ledger(evidence,E.identity(E.manifest()))
    index=read(evidence/'workloads.json');measured=[];seen=set()
    for row in index['runs']:
        path=evidence/row['path'];candidate=(control_candidate(evidence) if row['control'] else measurement_candidate(evidence))
        result=workload_run(path,candidate,row['cpus'],row['control']);key=result['boot_id']
        E.require(key not in seen,'duplicated measurement boot');seen.add(key)
        E.require(read(path/'workload-proof.json')==result,'workload replay changed')
        if not row['control']:measured.append(row)
    E.require(sorted((row['cpus'],row['control'],row['repeat']) for row in index['runs'])==
        sorted((cpus,control,repeat) for cpus in (8,24) for control in (False,True)
               for repeat in range(1,2 if control else 4)), 'measurement/control series incomplete')
    fixture_run=evidence/next(row['path'] for row in index['runs'] if not row['control'])
    load('concurrency-baseline-fixtures').replay(fixture_run,evidence/'concurrency-fixtures',measurement_candidate(evidence))
    load('concurrency-baseline-fixtures').terminal_fixtures(
        evidence/read(evidence/'tlb-failure-experiments.json')['context-failure'],evidence/'terminal-fixtures.json')
    # Full environmental authority and additional native roles remain separate
    # required receipts, including diagnostic readback and destructive predicates.
    roles={label:operation() for label,operation in additional_roles(evidence)}
    E.require((evidence/'timing-authority.json').is_file(),'timing authority has not been established')
    authority=timing_authority(evidence,index)
    E.require(read(evidence/'timing-authority.json')==authority,'aggregate authority differs from raw run proofs')
    E.require(read(evidence/'observer-effects.json')==observer_effects(evidence,index),'observer/control comparison differs')
    E.require(authority['smp8']=='QUALIFIED','SMP8 timing baseline blocked')
    return {'schema':1,'task':'functional-regression-and-concurrency-baseline','base_branch':'Kernel-Version',
        'base_commit':C.BASE,'base_tree':C.TREE,'work_branch':C.BRANCH,'candidate_source_sha256':E.identity(E.manifest()),
        'functional_required_boots':39,'functional_valid_boots':39,'native_families_required':17,'native_families_passed':17,
        'host_replay':host_proof,'native_replay':native,'additional_roles':roles,'candidates':candidates,'stack_usage':stack_usage,'qemu_timing_authority':authority,
        'physical_baseline':'PENDING_PHYSICAL_CAPTURE','review_status':'READY_FOR_QEMU_REVIEW'}


def report(evidence):
    """Replay completed independent obligations and expose every remaining gap."""
    C.scope('functional-regression-report');S=load('stack-guard-gate');V=load('verify-memory-observation')
    rows=[];seen_boots=set();seen_vms=set();candidate=evidence/'candidates/selftest'
    expected_id=S.G.verify_local_candidate(candidate)
    for machine,accel,cpus,profile in CONDITIONS:
        prefix={'normal':'','nx-disabled':'nx-disabled','xapic':'xapic','hub-keyboard':'hub-keyboard',
                'high':'high-ram','high-fallback':'high-ram-fallback'}[profile]
        native_name=f'{machine}-{accel}-smp{cpus}'+('' if profile=='normal' else
            '-high-ram' if profile=='high' else '-high-ram-fallback' if profile=='high-fallback' else '-'+profile)
        base=evidence/prefix;attempts=[];streak=[]
        for start_path in sorted((base/'campaign-attempts').glob('*.json')):
            if start_path.name.endswith('.result.json'):continue
            start=read(start_path)
            if start['profile']!=native_name:continue
            directory=base/start['path'];finish_path=start_path.with_suffix('.result.json')
            failure=None;raw=None
            try:
                E.require(finish_path.is_file(),'attempt is still open')
                finish=C.replay_attempt(base,start_path,read(finish_path),S.DEVICE.V.verify_complete_run)
                E.require(finish['status']=='PASS' and finish['start_sha256']==E.sha(start_path),
                          'original attempt has no successful execution or diagnosed replay')
                S.DEVICE.V.verify_complete_run(directory);raw=read(directory/'result.json')
                E.require(raw['candidate_id']==start['candidate_id']==expected_id and
                    raw['profile']==native_name and raw['readback'] is False and
                    raw['boot_id'] not in seen_boots and raw['vm_id'] not in seen_vms,
                    'functional candidate, ordinary profile or fresh-boot identity differs')
                seen_boots.add(raw['boot_id']);seen_vms.add(raw['vm_id'])
            except (ValueError,KeyError,OSError,AssertionError) as error:failure=str(error)
            row={'path':directory.relative_to(evidence).as_posix(),'status':'REJECTED' if failure else 'PASS',
                 'reason':failure,'boot_id':raw.get('boot_id') if raw else None,
                 'vm_id':raw.get('vm_id') if raw else None}
            attempts.append(row)
            if failure:streak=[]
            else:streak.append(row)
        valid=min(len(streak),3)
        rows.append({'condition':native_name,'required':3,'valid_consecutive_boots':valid,
                     'status':'PASS' if valid==3 else 'INCOMPLETE','attempts':attempts})
    native=load('memory-current-regression');families=[]
    selected=read(evidence/'regression-selection.json') if (evidence/'regression-selection.json').is_file() else {}
    for requirement in native.inventory()['requirements']:
        key=requirement['key'];reason=None;path=selected.get(key)
        try:
            E.require(path is not None,'no completed selected native family')
            native.replay_family(evidence,key,evidence/path)
        except (ValueError,KeyError,OSError,AssertionError,subprocess.CalledProcessError) as error:reason=str(error)
        history=[]
        for result_path in sorted((evidence/'regression-attempts').glob('*-'+key+'/result.json')):
            result=read(result_path)
            history.append({'path':result_path.relative_to(evidence).as_posix(),
                            'status':result['status'],'reason':result.get('reason')})
        families.append({'key':key,'status':'INCOMPLETE' if reason else 'PASS','reason':reason,
                         'selected':path,'attempts':history,'requirement':requirement})
    special=[]
    for label,operation in additional_roles(evidence):
        try:value=operation();error=None
        except (ValueError,KeyError,OSError,AssertionError) as caught:value=None;error=str(caught)
        special.append({'role':label,'status':'INCOMPLETE' if error else 'PASS','reason':error,'proof':value})
    measured=[]
    for cpus in (8,24):
        for control in (False,True):
            for repeat in range(1,2 if control else 4):
                name=f'{"control" if control else "measurement"}-kvm{cpus}-{repeat}'
                path=workload_directory(evidence)/('controls' if control else '')/name;proof=None;error=None
                try:proof=workload_run(path,(control_candidate(evidence) if control else measurement_candidate(evidence)),cpus,control)
                except (ValueError,KeyError,OSError,AssertionError) as caught:error=str(caught)
                measured.append({'run':name,'cpus':cpus,'control':control,'repeat':repeat,
                                 'status':'INCOMPLETE' if error else 'PASS','reason':error,'proof':proof})
    return {'schema':1,'task':'functional-regression-and-concurrency-baseline',
        'base_branch':'Kernel-Version','base_commit':C.BASE,'base_tree':C.TREE,'work_branch':C.BRANCH,
        'candidate_source_sha256':E.identity(E.manifest()),'functional_required_boots':39,
        'functional_valid_boots':sum(r['valid_consecutive_boots'] for r in rows),'conditions':rows,
        'native_families_required':17,'native_families_passed':sum(r['status']=='PASS' for r in families),
        'native_families':families,'additional_roles':special,'workload_runs':measured,
        'qemu_timing_authority':'See separately replayed authority in each complete workload run.',
        'physical_baseline':'PENDING_PHYSICAL_CAPTURE','review_status':'NOT_COMPLETE',
        'limitation':'This partial replay cannot grant acceptance; verify requires every virtual obligation.'}


def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('mode',choices=('plan','host','build','functional','workloads','production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',type=Path,default=Path(os.environ.get('CONCURRENCY_EVIDENCE_DIR','backups/concurrency-baseline/campaign')))
    args=parser.parse_args();env=controlled_environment();evidence=args.evidence.resolve()
    if args.mode not in ('verify','report'):
        evidence.relative_to(ROOT/'backups');evidence.mkdir(parents=True,exist_ok=True)
        if not (evidence/'environment.json').exists():E.write(evidence/'environment.json',env)
    if args.mode=='all':
        for mode in ('plan','host','build'):
            globals()[mode](evidence)
        failures=[]
        for mode in ('functional','workloads','production','fixtures'):
            error=attempt(evidence,'complete-'+mode,lambda mode=mode:globals()[mode](evidence))
            if error:failures.append({'mode':mode,'reason':error})
        E.require(not failures,'independent collection finished with unresolved obligations: '+json.dumps(failures))
        result=verify(evidence);E.write(evidence/'result.json',result)
    else:result=globals()[args.mode](evidence)
    print(json.dumps(result or {'mode':args.mode,'status':'PASS'}),flush=True)

if __name__=='__main__': main()
