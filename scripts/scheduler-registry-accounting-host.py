#!/usr/bin/env python3
"""Actual registry/accounting C and scheduler callers with causal mutations."""
import argparse
import hashlib
import json
from pathlib import Path
import resource
import signal
import subprocess

ROOT=Path(__file__).resolve().parent.parent
REGISTRY='kernel/src/core/task_registry.c'
ACCOUNTING='kernel/src/core/scheduler_accounting.c'
SCHEDULER='kernel/src/core/scheduler.c'
CORE='scripts/scheduler-registry-accounting-host.c'
INTEGRATION='scripts/scheduler-accounting-integration-host.c'
LOCKS='scripts/scheduler-registry-lock-host.c'
FIXTURE='kernel/src/core/scheduler_registry_test.c'
FIXTURE_HOST='scripts/scheduler-registry-fixture-host.c'
LOCK_REJECTION='REGISTRY_LOCK_CYCLE from=task-registry to=scheduler before_ticket_wait=1'
MARKERS={'core':'REGISTRY_ACCOUNTING_HOST status=PASS',
         'integration':'SCHEDULER_ACCOUNTING_INTEGRATION PASS',
         'locks':'REGISTRY_LOCK_ORDER PASS',
         'fixture':'REGISTRY_FIXTURE_PREPARATION PASS'}
TARGETS=('core','integration','locks','fixture')
MODES={'normal':[], 'ubsan':['-fsanitize=undefined','-fno-sanitize-recover=all'],
       'asan':['-fsanitize=address','-fno-omit-frame-pointer']}
MUTANTS=[
    ('single-reap-scan',FIXTURE,'if (mask && mask!=TASK_REAP_DEFER_REGISTRY_REFS) return false;',
     'if (mask) return false;','foreign_reader_can_drain','fixture'),
    ('reused-registry-id',FIXTURE,'identity.handle.lifecycle_generation!=target.lifecycle_generation',
     'false','never_follow_reused_identity','fixture'),
    ('ignore-mixed-reap-mask',FIXTURE,'if (mask && mask!=TASK_REAP_DEFER_REGISTRY_REFS) return false;',
     'if (mask && !(mask&TASK_REAP_DEFER_REGISTRY_REFS)) return false;',
     'other_reap_obligations_are_final','fixture'),
    ('assume-absent',FIXTURE,'return task_registry_identity(target.id,&identity)==TASK_REGISTRY_NOT_FOUND &&',
     'return task_registry_identity(target.id,&identity)!=TASK_REGISTRY_INVALID &&',
     'missing_mask_is_not_absence','fixture'),
    ('late-removal',FIXTURE,'if (result==TASK_REGISTRY_NOT_FOUND) return clock_monotonic_ns()<deadline;',
     'if (result==TASK_REGISTRY_NOT_FOUND) return true;','late_removal_is_failure','fixture'),
    ('cleanup-budget-extension',FIXTURE,'while (clock_monotonic_ns()<deadline) {\n        (void)scheduler_reap_zombies(0);',
     'while (clock_monotonic_ns()<=deadline) {\n        (void)scheduler_reap_zombies(0);',
     'leaked_reference_hits_deadline','fixture'),
    ('probe-on-clockevent-owner',FIXTURE,'if (cpu_local_slot_raw()!=smp_bsp_cpu_slot()) {',
     'if (cpu_local_slot_raw()==cpu_local_slot_raw()) {',
     'fixture_excludes_bsp_clockevent_dependency','fixture'),
    ('unpinned-probe-identity',FIXTURE,'        preempt_disable();\n        if (cpu_local_slot_raw()!=smp_bsp_cpu_slot())',
     '        /* Mutation: no preparation pin. */\n        if (cpu_local_slot_raw()!=smp_bsp_cpu_slot())',
     'fixture_identity_is_pinned','fixture'),
    ('extended-probe-budget',FIXTURE,'for (uint32_t attempt=0;attempt<REGISTRY_TEST_YIELDS;++attempt) {\n        preempt_disable();',
     'for (uint32_t attempt=0;attempt<=REGISTRY_TEST_YIELDS;++attempt) {\n        preempt_disable();',
     'fixture_preparation_has_fixed_budget','fixture'),
    ('unprotected-registry',REGISTRY,'    spin_lock(&g_task_registry_lock);',
     '    /* Mutation: no registry exclusion. */','!host_if && host_preempt==1','core'),
    ('stale-lifecycle',REGISTRY,'exact && task->lifecycle_generation != handle.lifecycle_generation',
     'exact && false','&untouched)==TASK_REGISTRY_STALE','core'),
    ('reference-after-terminal-gate',REGISTRY,'task->reap_claimed || !task->registry_registered || task->id!=handle.id',
     '!task->registry_registered || task->id!=handle.id','TASK_REGISTRY_NOT_FOUND && !first.task','core'),
    ('claim-with-reference',REGISTRY,'else if (task->registry_references != (uint32_t)owned) result=TASK_REGISTRY_REFERENCED;',
     'else if (false) result=TASK_REGISTRY_REFERENCED;','task_registry_claim(&guard,&task)==TASK_REGISTRY_REFERENCED','core'),
    ('missing-reference',REGISTRY,'__atomic_add_fetch(&task->registry_references,1,__ATOMIC_RELAXED);',
     '/* Mutation: no lifetime increment. */','task_registry_get_id(task.id,&second)==TASK_REGISTRY_OK','core'),
    ('duplicate-interval',ACCOUNTING,'value->active ? now_ns-value->last_ns : 0',
     'value->active ? (now_ns-value->last_ns)*2u : 0','total==50','core'),
    ('lost-interval',ACCOUNTING,'    value->task_total_ns += delta;',
     '    value->task_total_ns += 0;','total==50','core'),
    ('charge-arriving-base',ACCOUNTING,'__atomic_store_n(outgoing_total, value.task_total_ns, __ATOMIC_RELEASE);',
     '__atomic_store_n(outgoing_total, incoming_total, __ATOMIC_RELEASE);','total==100','core'),
    ('partial-private-snapshot',ACCOUNTING,'value = state->buffers[state->reader_index];',
     'value = state->live;','sample.task_id==a.id && sample.task_total_ns==0 && sample.last_ns==100','core'),
    ('output-on-refusal',ACCOUNTING,'    if (!state || !out) return SCHED_ACCOUNT_INVALID;\n    if (!__atomic_load_n(&state->ready, __ATOMIC_ACQUIRE))',
     '    if (!state || !out) return SCHED_ACCOUNT_INVALID;\n    *out=(scheduler_accounting_sample_t){0};\n    if (!__atomic_load_n(&state->ready, __ATOMIC_ACQUIRE))',
     '!memcmp(&missing_out,&missing_before,sizeof(missing_out))','core'),
    ('reference-released-before-copy',SCHEDULER,'static void scheduler_snapshot_reference(task_registry_reference_t *reference, task_snapshot_t *out)\n{',
     'static void scheduler_snapshot_reference(task_registry_reference_t *reference, task_snapshot_t *out)\n{\n    scheduler_reference_put(reference);',
     'reference_survives_lookup_to_state_lock','integration'),
    ('global-lock-in-accounting',SCHEDULER,'    if (irq_is_enabled()) kpanic("SCHED: accounting requires local IRQ exclusion");',
     '    if (irq_is_enabled()) kpanic("SCHED: accounting requires local IRQ exclusion");\n    spin_lock(&g_scheduler_lock); spin_unlock(&g_scheduler_lock);',
     'tick_without_reschedule_uses_no_scheduler_lock','integration'),
    ('debt-retained-after-charge',SCHEDULER,'    cpu->pending_ticks = 0;',
     '    /* Mutation: retain charged debt. */','cpu->charged_ticks==3 && !cpu->pending_ticks','integration'),
    ('lost-reschedule-on-miss',SCHEDULER,'        interrupts_request_reschedule();\n    }\n}\n\nvoid scheduler_preempt_deferred',
     '        (void)0;\n    }\n}\n\nvoid scheduler_preempt_deferred','failed_try_preserves_need_resched','integration'),
]


def sha(path): return hashlib.sha256(Path(path).read_bytes()).hexdigest()
def inputs():
    paths=['kernel/src/core/rcu.c','scripts/rcu-host-runtime.h','scripts/rcu-host-runtime.c',REGISTRY,ACCOUNTING,SCHEDULER,CORE,INTEGRATION,LOCKS,FIXTURE,FIXTURE_HOST,
           'kernel/src/core/task_state.c','kernel/src/core/scheduler_selection.c','kernel/src/core/spinlock.c',
           'kernel/src/core/preempt.c','kernel/src/core/lock_validator.c','kernel/src/core/lock_graph.c',
           'scripts/scheduler-registry-accounting-host.py']
    paths+=sorted(p.relative_to(ROOT).as_posix() for p in (ROOT/'kernel').rglob('*.h'))
    paths+=sorted(p.relative_to(ROOT).as_posix() for p in (ROOT/'shared').rglob('*.h'))
    return {p:sha(ROOT/p) for p in sorted(set(paths))}
def write(path,value): path.write_text(json.dumps(value,indent=2,sort_keys=True)+'\n')
def no_core(): resource.setrlimit(resource.RLIMIT_CORE,(0,0))


def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
    argv=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread','-no-pie',
          '-ffunction-sections','-fdata-sections','-DHOBBYOS_LOCK_VALIDATOR=0',
          '-iquote',str(Path(source_root)/'kernel/src/core'),*MODES[mode]]
    units=[CORE,ACCOUNTING,'kernel/src/core/spinlock.c'] if target=='core' else [INTEGRATION,ACCOUNTING,REGISTRY]
    if target=='integration': argv+=['-DHOBBYOS_SELFTEST=1']
    if target=='fixture':
        argv+=['-DHOBBYOS_SELFTEST=1'];units=[FIXTURE_HOST]
    if target=='locks':
        argv.remove('-DHOBBYOS_LOCK_VALIDATOR=0')
        argv+=['-DHOBBYOS_LOCK_VALIDATOR=1','-DHOBBYOS_IRQ_LATENCY=1']
        units=[LOCKS,REGISTRY,'kernel/src/core/spinlock.c','kernel/src/core/preempt.c','kernel/src/core/lock_graph.c']
    if mutation:
        subject,replacement=mutation
        if subject==REGISTRY and target=='core':
            argv+=['-DTASK_REGISTRY_IMPLEMENTATION="'+str(replacement)+'"']
        elif subject==FIXTURE:
            argv+=['-DREGISTRY_FIXTURE_IMPLEMENTATION="'+str(replacement)+'"']
        elif subject==SCHEDULER:
            argv+=['-DSCHEDULER_IMPLEMENTATION="'+str(replacement)+'"']
        else: units=[str(replacement) if p==subject else p for p in units]
    if target!='fixture': units+=['kernel/src/core/task_state.c','kernel/src/core/rcu.c','scripts/rcu-host-runtime.c']
    if target=='integration': units+=['kernel/src/core/scheduler_selection.c']
    return argv+units+['-Wl,--gc-sections','-o',str(binary)]


def run(directory):
    directory=Path(directory).resolve();directory.mkdir(parents=True,exist_ok=False)
    original=inputs();commands=[];rows=[]
    write(directory/'inputs.json',original)
    def command(name,argv,expected=0,reason=None):
        try:
            result=subprocess.run(argv,cwd=ROOT,capture_output=True,timeout=120,preexec_fn=no_core)
            status,stdout,stderr=result.returncode,result.stdout,result.stderr
        except subprocess.TimeoutExpired as error:
            status,stdout,stderr='HOST_TIMEOUT',error.stdout or b'',error.stderr or b''
        for kind,data in [('stdout',stdout),('stderr',stderr)]: (directory/(name+'.'+kind)).write_bytes(data)
        row={'name':name,'argv':argv,'exit':status,'stdout_sha256':sha(directory/(name+'.stdout')),
             'stderr_sha256':sha(directory/(name+'.stderr'))}
        commands.append(row);write(directory/'commands.json',commands)
        if status!=expected or (reason and reason.encode() not in stderr):
            raise ValueError('REGISTRY_ACCOUNTING_HOST_COMMAND: '+name+': '+str(status)+' '+stderr.decode(errors='replace')[-1600:])
        return stdout.decode()
    def execute(name,target,mode,mutation=None,reason=None,arguments=()):
        binary=directory/name
        command(name+'-compile',compile_arguments(target,mode,binary,mutation))
        output=command(name+'-execute',[str(binary),*arguments],-signal.SIGABRT if reason else 0,reason)
        if not reason:
            marker=MARKERS[target]
            if marker not in output: raise ValueError('REGISTRY_ACCOUNTING_HOST_MARKER: '+name)
        rows.append({'name':name,'target':target,'mode':mode,'assertion':reason,'binary_sha256':sha(binary)})
    try:
        for mode in MODES:
            for target in TARGETS: execute(target+'-'+mode,target,mode)
            execute('lock-cycle-'+mode,'locks',mode,reason=LOCK_REJECTION,arguments=('inverse',))
        for name,path,before,after,reason,target in MUTANTS:
            source=(ROOT/path).read_text()
            if source.count(before)!=1: raise ValueError('REGISTRY_ACCOUNTING_MUTANT_ANCHOR: '+name)
            replacement=directory/(name+'.c');replacement.write_text(source.replace(before,after,1))
            for mode in MODES: execute(name+'-'+mode,target,mode,(path,replacement),reason)
        if inputs()!=original: raise ValueError('REGISTRY_ACCOUNTING_HOST_INPUT_CHANGED')
        result={'schema':1,'status':'PASS_ACTUAL_C','source_root':str(ROOT),'inputs':original,'executions':rows,
            'new_guest_boots':0,'authority':'Actual registry/accounting, scheduler callers and concurrent lock order. Lock subjects use the real validator, graph, preemption and queued lock. Core threads host CPU/IF; integration uses real GS with controlled lock delivery, clock and physical stack exchange. No guest switch or physical CPU evidence.'}
    except BaseException as error:
        write(directory/'result.json',{'schema':1,'status':'FAIL','inputs':original,'executions':rows,'reason':str(error),'new_guest_boots':0})
        raise
    write(directory/'result.json',result)
    return result


def verify(directory):
    directory=Path(directory).resolve();record=json.loads((directory/'result.json').read_text())
    if record['inputs']!=inputs(): raise ValueError('REGISTRY_ACCOUNTING_HOST_SOURCE')
    expected=[]
    for mode in MODES:
        expected += [(t+'-'+mode,t,mode,None,None) for t in TARGETS]
        expected.append(('lock-cycle-'+mode,'locks',mode,LOCK_REJECTION,None))
    expected += [(n+'-'+m,t,m,r,(p,directory/(n+'.c'))) for n,p,b,a,r,t in MUTANTS for m in MODES]
    for name,path,before,after,reason,target in MUTANTS:
        source=(ROOT/path).read_text()
        if source.count(before)!=1 or (directory/(name+'.c')).read_text()!=source.replace(before,after,1):
            raise ValueError('REGISTRY_ACCOUNTING_MUTANT_SOURCE: '+name)
    rows=record['executions'];commands=json.loads((directory/'commands.json').read_text())
    lookup={c['name']:c for c in commands}
    if len(rows)!=len(expected) or len(lookup)!=len(commands) or set(lookup)!={n+x for n,*_ in expected for x in ('-compile','-execute')}:
        raise ValueError('REGISTRY_ACCOUNTING_HOST_POPULATION')
    for row,(name,target,mode,reason,mutation) in zip(rows,expected):
        if (row['name'],row['target'],row['mode'],row['assertion'])!=(name,target,mode,reason):
            raise ValueError('REGISTRY_ACCOUNTING_HOST_ORACLE')
        compiled,executed=lookup[name+'-compile'],lookup[name+'-execute']
        # Original locations are retained in argv. Only the replay directory is
        # projected; flags, source order and mutation macro remain exact.
        binary=Path(compiled['argv'][-1]);origin=binary.parent
        local_mutation=(mutation[0],origin/mutation[1].name) if mutation else None
        arguments=[str(binary),*(['inverse'] if target=='locks' and reason else [])]
        if compiled['argv']!=compile_arguments(target,mode,binary,local_mutation,record['source_root']) or compiled['exit']!=0 or executed['argv']!=arguments:
            raise ValueError('REGISTRY_ACCOUNTING_HOST_BUILD: '+name)
        if sha(directory/name)!=row['binary_sha256']: raise ValueError('REGISTRY_ACCOUNTING_HOST_BINARY')
        for command in (compiled,executed):
            for kind in ('stdout','stderr'):
                if sha(directory/(command['name']+'.'+kind))!=command[kind+'_sha256']:
                    raise ValueError('REGISTRY_ACCOUNTING_HOST_RAW')
        stderr=(directory/(name+'-execute.stderr')).read_text()
        stdout=(directory/(name+'-execute.stdout')).read_text()
        if executed['exit']!=(-signal.SIGABRT if reason else 0) or (reason and reason not in stderr):
            raise ValueError('REGISTRY_ACCOUNTING_HOST_TERMINAL')
        if not reason and MARKERS[target] not in stdout:
            raise ValueError('REGISTRY_ACCOUNTING_HOST_POSITIVE')
    return {'status':'PASS','c_executions':len(TARGETS)*len(MODES),'mutant_executions':len(MUTANTS)*len(MODES),
            'lock_cycle_rejections':3,'new_guest_boots':0}


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'));parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args()
    if args.mode=='run': run(args.evidence)
    print(json.dumps(verify(args.evidence),sort_keys=True))
