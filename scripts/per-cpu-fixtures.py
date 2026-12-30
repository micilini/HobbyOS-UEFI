#!/usr/bin/env python3
"""Causal controls for actual CPU-local C and independently captured records."""
import copy
import json
from pathlib import Path
import re
import resource
import shutil
import shlex
import subprocess
import tempfile
import zlib
import memory_evidence as E
import per_cpu_evidence as V
import tlb_current as T

FAULTS={'underflow':'Preemption counter underflow',
        'overflow':'Preemption counter overflow',
        'late-gdt':'CPU local: GDT reload after GS binding',
        'bad-gs':'NMI Non-Maskable Interrupt',
        'handoff':'SCHED: invalid switch finish state',
        'stack-owner':'SCHED: invalid next context'}
FAULT_COMMANDS={name:'cpulocal '+name for name in ('underflow','overflow','late-gdt','bad-gs')}
FAULT_COMMANDS.update(handoff='schedtest negative-finish',**{'stack-owner':'schedtest negative-guard'})


def read(path):return json.loads(Path(path).read_text())


def request_boundary_controls(output):
    output=Path(output);output.mkdir(parents=True,exist_ok=False)
    source=E.ROOT/'scripts/request-telemetry-service-host.c'
    functions=T.functions(source.read_text())
    # Compile the exact new fail-closed seam bodies. The real dispatcher/clock
    # positive executes in the inherited fixture, with its original cases.
    body='#include <assert.h>\n#include "memory/mapping_probe.h"\n#include "cpu/cache_maintenance.h"\n'
    body+=functions['cpu_cache_execute_local']+'\n'+functions['mapping_reuse_load']
    body+='\nint main(int argc,char **argv) { (void)argv; return argc==1 ? cpu_cache_execute_local(0,0,0,0) : mapping_reuse_load(0,0); }\n'
    path=output/'boundaries.c';path.write_text(body);binary=output/'boundaries'
    argv=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-I'+str(E.ROOT/'kernel/src'),str(path),'-o',str(binary)]
    built=subprocess.run(argv,capture_output=True,text=True);(output/'build.log').write_text(built.stdout+built.stderr)
    E.require(built.returncode==0,'REQUEST_BOUNDARY_NEGATIVE_COMPILE')
    cases=[]
    for name,args,expected in [('cache-range',[],'request fixture unexpected cache-range operation'),
        ('device-window',['sample'],'request fixture unexpected device-window sample')]:
        result=subprocess.run([str(binary),*args],capture_output=True,text=True,
            preexec_fn=lambda:resource.setrlimit(resource.RLIMIT_CORE,(0,0)))
        log=output/(name+'.log');log.write_text(result.stdout+result.stderr)
        E.require(result.returncode==-6 and expected in result.stderr,'REQUEST_BOUNDARY_NEGATIVE_WRONG_REASON')
        cases.append({'name':name,'exit':result.returncode,'expected':expected,'log':log.name,'sha256':E.sha(log)})
    result={'status':'PASS','source_sha256':E.sha(source),'fixture_sha256':E.sha(path),
        'binary_sha256':E.sha(binary),'build_exit':built.returncode,'argv':argv,'cases':cases,
        'authority':'Actual fail-closed hosted seam bodies; no kernel mechanism or boot credit.'}
    E.write(output/'result.json',result);return result


def verify_request_boundaries(output):
    result=read(output/'result.json')
    E.require(result['source_sha256']==E.sha(E.ROOT/'scripts/request-telemetry-service-host.c') and
        result['fixture_sha256']==E.sha(output/'boundaries.c') and
        result['binary_sha256']==E.sha(output/'boundaries') and result['build_exit']==0,
        'REQUEST_BOUNDARY_NEGATIVE_IDENTITY')
    E.require({r['name'] for r in result['cases']}=={'cache-range','device-window'},'REQUEST_BOUNDARY_NEGATIVE_COVERAGE')
    for row in result['cases']:
        E.require(row['exit']==-6 and row['expected'] in (output/row['log']).read_text() and
            row['sha256']==E.sha(output/row['log']),'REQUEST_BOUNDARY_NEGATIVE_REPLAY')
    return result


def verify_host(directory,kind):
    result=read(directory/'result.json')
    E.require(result['status']=='PASS' and result['executions']==3 and
              result['negative_executions']==(10 if kind=='counter' else 12),'LOCAL_HOST_POPULATION')
    if kind=='counter':
        for p,digest in result['source'].items():E.require(E.sha(E.ROOT/p)==digest,'LOCAL_HOST_SOURCE')
    else:
        E.require(result['source_sha256']==E.sha(E.ROOT/'kernel/src/smp/cpu_local.c') and
            result['test_sha256']==E.sha(E.ROOT/'scripts/tests/cpu_local_binding_test.c') and
            result['build_inputs']==E.manifest() and
            result['producer_sha256']==E.sha(E.ROOT/'scripts/per-cpu-binding-host.py'),'LOCAL_HOST_SOURCE')
    for row in result['commands']:
        log=directory/row.get('output',row.get('log'))
        E.require(E.sha(log)==row['sha256'],'LOCAL_HOST_RAW_LOG')
        negative=row.get('diagnostic',row.get('expected_rejection'))
        status=row.get('exit_status',row.get('exit'))
        E.require(status==(-6 if negative else 0),'LOCAL_HOST_EXIT')
        if negative:E.require(negative in log.read_text(),'LOCAL_HOST_WRONG_REJECTION')
    E.require(len(result['commands'])==2*(3+result['negative_executions']),'LOCAL_HOST_COMMAND_COVERAGE')
    return {'status':'PASS','c_executions':3,'negative_executions':result['negative_executions'],
        'receipt_sha256':E.sha(directory/'result.json'),'boot_credit':0}


def queue_handoff_source_predicate(sched, state):
    """Follow the current factored guards through the exact local transfer."""
    ready=state['transfer_ready']
    E.require('pair_held(pair)' in ready and 'pair->stage == TASK_STATE_PAIR_HELD' in ready and
        'pair_members(pair, outgoing, incoming)' in ready and
        'preempt_count() == pair->count + 1u' in ready, 'LOCAL_HANDOFF_REFERENCE_SET')
    for name in ('task_state_transfer_begin','task_state_transfer_begin_observed'):
        E.require('!transfer_ready(pair,outgoing,incoming,sequence)' in state[name],
                  'LOCAL_HANDOFF_REFERENCE_SET')
    finish=state['task_state_transfer_finish']
    E.require('preempt_count() != pair->count + 1u' in finish and
        '!pair_members(pair, outgoing, incoming)' in finish, 'LOCAL_HANDOFF_REFERENCE_SET')
    switch=sched['scheduler_switch_locked']
    E.require('preempt_count()!=pair->count+dispatch->queues.count+1u' in switch and
        'task_state_transfer_begin_observed(' in switch and
        'task_state_transfer_finish(' in sched['scheduler_finish_switch'] and
        'lock_validator_runqueue_handoff_finish(' in sched['scheduler_finish_switch'] and
        'preempt_count() != 2u' in sched['scheduler_begin_wait_selection'] and
        'task_state_held(&token->state_guard)' in sched['scheduler_begin_wait_selection'] and
        'scheduler_runqueue_owned(token->queue_guard.queue)' in sched['scheduler_begin_wait_selection'] and
        'scheduler_begin_wait_selection(token)' in sched['scheduler_commit_block'],
        'LOCAL_HANDOFF_REFERENCE_SET')
    E.require('scheduler_coordination_unlock();' in switch and
        switch.index('scheduler_coordination_unlock();') <
        switch.index('task_state_transfer_begin_observed(') and
        'if (guard->queue==&cpu->runqueue) handoff->queue_guard=*guard;' in switch and
        'else scheduler_runqueue_require(scheduler_runqueue_leave(guard));' in switch and
        '.queue={(uintptr_t)&cpu->runqueue.lock,cpu->runqueue.lock.validator_generation,slot}' in switch,
        'LOCAL_HANDOFF_QUEUE_SET')
    observe=state['task_state_transfer_observe'];begin=state['task_state_transfer_begin_observed']
    E.require('irq_is_enabled() || preempt_count()' in observe and 'lapic_get_id()' in observe and
        'apic != cpu_local_apic_raw()' in observe and 'witness->active != 1' in begin and
        'sequence != witness->previous_sequence + 1u' in begin and
        'witness->slot != cpu_local_slot_raw()' in begin and
        '!handle_matches(witness->outgoing,outgoing)' in begin and 'witness->active = 0;' in begin,
        'LOCAL_HANDOFF_DEPARTURE_WITNESS')
    E.require('cpu_local_slot_raw()!=slot' in switch and 'pair->apic != lapic_get_id()' in finish and
        'handoff->owner_apic_id != handoff->state_pair.apic' in sched['scheduler_finish_switch'],
        'LOCAL_HANDOFF_PHYSICAL_CPU')


def source_predicate(sources):
    pre=T.functions(sources['preempt']);locks=T.functions(sources['locks']);sched=T.functions(sources['scheduler'])
    E.require('"cmpxchgl %3,%%gs:%c2; sete %0"' in pre['replace_count'] and
              'cpu_local_self_raw' not in pre['preempt_disable'],'LOCAL_PROTECT_BEFORE_POINTER')
    E.require(pre['preempt_enable'].index('preempt_enable_no_resched();')<
              pre['preempt_enable'].index('check_masked();'),'LOCAL_ENABLE_BALANCE_ORDER')
    check=pre['check_masked']
    E.require('!preempt_count()' in check and '!area->exception_depth' in check and
              '!context.depth' in check and '!context.preempt_epilogue' in check,'LOCAL_RESCHEDULE_CONTEXT')
    E.require('area->' not in check[check.index('scheduler_preempt_deferred();'):],
              'LOCAL_POINTER_AFTER_ENABLE')
    unlock=locks['spin_unlock_irqrestore']
    E.require(all(token in unlock for token in ('spin_release(lock);','irq_latency_lock_released(',
              'preempt_enable_no_resched();','irq_restore(flags);')),'LOCAL_RELEASE_OBSERVER_ORDER')
    E.require(unlock.index('spin_release(lock);')<unlock.index('irq_latency_lock_released(')<
              unlock.index('preempt_enable_no_resched();')<unlock.index('irq_restore(flags);'),
              'LOCAL_RELEASE_OBSERVER_ORDER')
    irq=sched['scheduler_preempt_from_irq']
    E.require(irq.index('++cpu->pending_ticks;')<irq.index('if (preempt_count())')<
              irq.index('interrupts_consume_reschedule()') and
              irq[irq.index('if (preempt_count())'):irq.index('interrupts_consume_reschedule()')].count('return;')==1,
              'LOCAL_IRQ_REQUEST_RETAINED')
    deferred=sched['scheduler_preempt_deferred']
    if __import__('reschedule_current').enabled():
        external=sched['scheduler_preempt_reschedule_irq']
        request=sched['scheduler_preempt_request']
        E.require('scheduler_preempt_request(0);' in deferred and
                  'scheduler_preempt_request(vector);' in external,
                  'LOCAL_DEFERRED_ENTRY_ROUTE')
        timer_fields=('pending_ticks','received_ticks','test_accounting_ticks',
                     'scheduler_account_local(', 'scheduler_charge_pending_ticks_locked(',
                     'scheduler_preempt_from_irq(')
        E.require(not any(token in body for body in (deferred,external,request)
                          for token in timer_fields), 'LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK')
        E.require(re.search(r'if \(!interrupts_consume_reschedule\(\)\) return;.*'
                            r'if \(!schedule_impl_at\(0, 0, false[^{}]*\)\) \{[^{}]*'
                            r'\+\+cpu->deferred_misses;\s*interrupts_request_reschedule\(\);\s*\}',
                            request,re.S), 'LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK')
        deferred=request
    E.require('interrupts_request_reschedule();' in deferred and
              '++cpu->pending_ticks' not in deferred and '++cpu->received_ticks' not in deferred,
              'LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK')
    state=T.functions(sources['task_state'])
    queues=__import__('runqueue_current').enabled()
    if queues:
        queue_handoff_source_predicate(sched,state)
    else:
        for name in ('task_state_transfer_begin','task_state_transfer_finish'):
            E.require('preempt_count() != pair->count + 1u' in state[name] and
                      'pair_members(pair, outgoing, incoming)' in state[name],
                      'LOCAL_HANDOFF_REFERENCE_SET')
        E.require('preempt_count()!=pair->count+1u' in sched['scheduler_switch_locked'] and
              'task_state_transfer_begin(' in sched['scheduler_switch_locked'] and
              'task_state_transfer_finish(' in sched['scheduler_finish_switch'] and
              'lock_validator_task_handoff_finish(' in sched['scheduler_finish_switch'] and
              'preempt_count() != 2u' in sched['scheduler_begin_wait_selection'] and
              'task_state_held(&token->state_guard)' in sched['scheduler_begin_wait_selection'] and
              'scheduler_begin_wait_selection(token)' in sched['scheduler_commit_block'],
              'LOCAL_HANDOFF_REFERENCE_SET')
    for name in ('scheduler_switch_locked','scheduler_finish_switch','scheduler_commit_block'):
        E.require(not re.search(r'preempt_count\s*=\s*0',sched[name]),'LOCAL_HANDOFF_RESET')
    prepare=sched['scheduler_prepare_block_common']
    E.require('preempt_count() != admission->object_references' in prepare,
              'LOCAL_WAIT_ADMISSION_BEFORE_MUTATION')
    if queues:
        transaction=sched['scheduler_task_enter_mode']
        E.require(prepare.index('preempt_count() != admission->object_references')<
            prepare.index('scheduler_task_enter_coordinated(t)')<prepare.index('t->wait_generation++') and
            'scheduler_task_enter_mode(task,true,false)' in sched['scheduler_task_enter_coordinated'] and
            transaction.index('task_state_enter(')<transaction.index('scheduler_runqueue_enter(')<
            transaction.index('scheduler_coordination_lock();') and
            'spin_lock(&g_scheduler_lock);' in sched['scheduler_coordination_lock'],
            'LOCAL_WAIT_ADMISSION_BEFORE_MUTATION')
    else:
        E.require(prepare.index('preempt_count() != admission->object_references')<
                  prepare.index('scheduler_task_enter(t)')<prepare.index('t->wait_generation++') and
                  sched['scheduler_task_enter'].index('task_state_enter(')<
                  sched['scheduler_task_enter'].index('spin_lock(&g_scheduler_lock);'),
                  'LOCAL_WAIT_ADMISSION_BEFORE_MUTATION')
    E.require('if (preempt_count()) return false;' in sched['scheduler_current_context_can_block'],
              'LOCAL_EXTERNAL_BLOCKING_GUARD')
    if not queues:
        E.require('cpu_local_slot_raw() != slot' in sched['scheduler_switch_locked'] and
                  'lapic_get_id()' in sched['scheduler_finish_switch'],'LOCAL_HANDOFF_PHYSICAL_CPU')
    finish=sched['scheduler_finish_switch']
    E.require('actual_slot != slot' in finish and 'cpu_local_self_raw()->scheduler != cpu' in finish and
        ('handoff->owner_apic_id != handoff->state_pair.apic' if queues else
         'handoff->owner_apic_id != lapic_get_id()') in finish and
        'handoff->sequence != expected_sequence' in finish and
        re.search(r'if \(owns_handoff && state_transfer_valid\)\s*\{',finish) and
        ('lock_validator_runqueue_handoff_finish(&handoff->lock_transfer,expected_sequence,true)' if queues else
         'lock_validator_task_handoff_finish(&handoff->lock_transfer,expected_sequence,true)') in finish,
        'LOCAL_HANDOFF_OWNER_SEQUENCE')
    inputs=T.functions(sources['input'])
    boundary=inputs['boundary_run_workers'];producer=inputs['boundary_producer_worker']
    tokens=('boundary_producer_worker,','input_router_test_hook_arm(hook);',
        'boundary_transition_worker,','while (ok && !input_router_test_hook_entered())',
        '__atomic_store_n(&g_boundary_producer_start, 1, __ATOMIC_RELEASE);')
    E.require(all(boundary.count(token)==1 for token in tokens) and
              [boundary.index(token) for token in tokens]==sorted(boundary.index(token) for token in tokens),
              'INPUT_BOUNDARY_PREPARATION_ORDER')
    E.require('if (__atomic_load_n(&g_boundary_producer_cancel, __ATOMIC_ACQUIRE))' in producer and
              producer.index('g_boundary_producer_start')<producer.index('__asm__ volatile("pause");')<
              producer.index('g_boundary_producer_cancel')<producer.index('&g_boundary_attempted, 1'),
              'INPUT_BOUNDARY_PRODUCER_ADMISSION')
    E.require('timer_sleep(' not in producer and 'schedule(' not in producer,
              'INPUT_BOUNDARY_NO_CLOCKEVENT_DEPENDENCY')
    E.require('!__atomic_load_n(&g_boundary_producer_done, __ATOMIC_ACQUIRE)' in boundary and
              boundary.index('&g_boundary_attempted, __ATOMIC_ACQUIRE)')<
              boundary.index('input_router_test_hook_release();'),'INPUT_BOUNDARY_CAUSAL_CONTENTION')
    E.require(all(token in boundary for token in ('boundary_wait_worker_exit(transition, 1000)',
              'boundary_wait_worker_exit(producer, 1000)','if (!quiescent) g_boundary_quarantined = true;')),
              'INPUT_BOUNDARY_WORKER_LIFETIME')
    return {'status':'PASS','authority':'Static control-flow guards from actual C; guest execution remains separate.'}


def source_controls(output):
    sources={key:(E.ROOT/path).read_text() for key,path in {
        'preempt':'kernel/src/core/preempt.c','locks':'kernel/src/core/spinlock.c',
        'scheduler':'kernel/src/core/scheduler.c',
        'task_state':'kernel/src/core/task_state.c',
        'input':'kernel/src/shell/commands/cmd_inputtest.c'}.items()}
    positive=source_predicate(sources)
    mutations=[
        ('pointer-before-protection','preempt','uint32_t count = preempt_count();',
         'cpu_local_t *unsafe = cpu_local_self_raw();\n    uint32_t count = unsafe->preempt_count;','LOCAL_PROTECT_BEFORE_POINTER'),
        ('pointer-after-enable','preempt','scheduler_preempt_deferred();',
         'scheduler_preempt_deferred(); area->restore_check=0;','LOCAL_POINTER_AFTER_ENABLE'),
        ('intermediate-enable','preempt','!preempt_count() &&','true &&','LOCAL_RESCHEDULE_CONTEXT'),
        ('nmi-context','preempt','!area->exception_depth &&','true &&','LOCAL_RESCHEDULE_CONTEXT'),
        ('hook-after-enable','locks','    preempt_enable_no_resched();\n    irq_restore(flags);',
         '    preempt_enable();\n    irq_restore(flags);','LOCAL_RELEASE_OBSERVER_ORDER'),
        ('lost-deferred-request','scheduler','        interrupts_request_reschedule();',
         '        /* dropped request */','LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK'),
        ('duplicate-tick','scheduler','    ++cpu->deferred_checks;',
         '    ++cpu->deferred_checks; ++cpu->received_ticks;','LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK'),
        ('handoff-external-reference','task_state','preempt_count() != pair->count + 1u',
         'preempt_count() > pair->count + 2u','LOCAL_HANDOFF_REFERENCE_SET'),
        ('block-with-external-scope','scheduler','if (preempt_count()) return false;',
         'if (false) return false;','LOCAL_EXTERNAL_BLOCKING_GUARD'),
        ('reject-internal-object-lock','scheduler','preempt_count() != admission->object_references',
         'preempt_count() != 0','LOCAL_WAIT_ADMISSION_BEFORE_MUTATION'),
        ('wrong-physical-cpu','scheduler','actual_slot != slot','false','LOCAL_HANDOFF_OWNER_SEQUENCE'),
        ('wrong-local-link','scheduler','cpu_local_self_raw()->scheduler != cpu','false','LOCAL_HANDOFF_OWNER_SEQUENCE'),
        ('wrong-apic','scheduler','handoff->owner_apic_id != lapic_get_id()','false','LOCAL_HANDOFF_PHYSICAL_CPU'),
        ('wrong-handoff-sequence','scheduler','handoff->sequence != expected_sequence','false','LOCAL_HANDOFF_OWNER_SEQUENCE'),
        ('release-unowned-handoff','scheduler','if (owns_handoff && state_transfer_valid)',
         'if (true)','LOCAL_HANDOFF_OWNER_SEQUENCE'),
        ('boundary-before-worker-preparation','input','    bool producer_created = thread_create_named_with_class_flags_handle(',
         '    input_router_test_hook_arm(hook);\n    bool producer_created = thread_create_named_with_class_flags_handle(',
         'INPUT_BOUNDARY_PREPARATION_ORDER'),
        ('producer-before-transition-observed','input','    while (ok && !input_router_test_hook_entered()) {',
         '    __atomic_store_n(&g_boundary_producer_start, 1, __ATOMIC_RELEASE);\n    while (ok && !input_router_test_hook_entered()) {',
         'INPUT_BOUNDARY_PREPARATION_ORDER'),
        ('producer-cancel-ignored','input','if (__atomic_load_n(&g_boundary_producer_cancel, __ATOMIC_ACQUIRE))',
         'if (false)','INPUT_BOUNDARY_PRODUCER_ADMISSION'),
        ('producer-needs-masked-clockevent','input','    /* The router hook may mask',
         '    timer_sleep(1);\n    /* The router hook may mask','INPUT_BOUNDARY_NO_CLOCKEVENT_DEPENDENCY'),
        ('boundary-contention-not-checked','input','!__atomic_load_n(&g_boundary_producer_done, __ATOMIC_ACQUIRE)',
         'true','INPUT_BOUNDARY_CAUSAL_CONTENTION'),
        ('boundary-worker-not-joined','input','boundary_wait_worker_exit(producer, 1000)',
         'true','INPUT_BOUNDARY_WORKER_LIFETIME'),
    ]
    if __import__('reschedule_current').enabled():
        mutations.extend([
            ('deferred-caller-disconnected','scheduler','    scheduler_preempt_request(0);',
             '    (void)0;','LOCAL_DEFERRED_ENTRY_ROUTE'),
            ('irq-caller-disconnected','scheduler','    scheduler_preempt_request(vector);',
             '    (void)vector;','LOCAL_DEFERRED_ENTRY_ROUTE'),
            ('deferred-caller-charges-tick','scheduler','    scheduler_preempt_request(0);',
             '    scheduler_preempt_from_irq(0); scheduler_preempt_request(0);',
             'LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK'),
            ('irq-caller-charges-tick','scheduler','    scheduler_preempt_request(vector);',
             '    scheduler_preempt_from_irq(0); scheduler_preempt_request(vector);',
             'LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK'),
            ('miss-request-made-unconditional','scheduler',
             '        ++cpu->deferred_misses;\n        interrupts_request_reschedule();\n    }',
             '        ++cpu->deferred_misses;\n    }\n    interrupts_request_reschedule();',
             'LOCAL_DEFERRED_REQUEST_AND_NO_EXTRA_TICK'),
        ])
    if __import__('runqueue_current').enabled():
        mutations=[(name,key,
            'handoff->owner_apic_id != handoff->state_pair.apic' if name=='wrong-apic' else old,
            new,expected) for name,key,old,new,expected in mutations]
        mutations.extend([
            ('departure-reference-set','task_state','preempt_count() == pair->count + 1u',
             'preempt_count() >= pair->count + 1u','LOCAL_HANDOFF_REFERENCE_SET'),
            ('departure-readiness-omitted','task_state','!transfer_ready(pair,outgoing,incoming,sequence)',
             'false','LOCAL_HANDOFF_REFERENCE_SET'),
            ('selection-reference-set','scheduler','preempt_count()!=pair->count+dispatch->queues.count+1u',
             'false','LOCAL_HANDOFF_REFERENCE_SET'),
            ('wait-queue-ownership-omitted','scheduler','!scheduler_runqueue_owned(token->queue_guard.queue)',
             'false','LOCAL_HANDOFF_REFERENCE_SET'),
            ('remote-queue-transferred','scheduler','else scheduler_runqueue_require(scheduler_runqueue_leave(guard));',
             'else { /* retain remote queue */ }','LOCAL_HANDOFF_QUEUE_SET'),
            ('wrong-queue-transfer-instance','scheduler','.queue={(uintptr_t)&cpu->runqueue.lock,cpu->runqueue.lock.validator_generation,slot}',
             '.queue={0,0,slot}','LOCAL_HANDOFF_QUEUE_SET'),
            ('departure-with-external-reference','task_state','irq_is_enabled() || preempt_count() ||',
             'irq_is_enabled() ||','LOCAL_HANDOFF_DEPARTURE_WITNESS'),
            ('reused-departure-witness','task_state','witness->active = 0;',
             'witness->active = 1;','LOCAL_HANDOFF_DEPARTURE_WITNESS'),
            ('stale-departure-sequence','task_state','sequence != witness->previous_sequence + 1u',
             'false','LOCAL_HANDOFF_DEPARTURE_WITNESS'),
            ('wrong-departure-task','task_state','!handle_matches(witness->outgoing,outgoing)',
             'false','LOCAL_HANDOFF_DEPARTURE_WITNESS'),
            ('cached-arrival-apic','task_state','pair->apic != lapic_get_id()',
             'pair->apic != cpu_local_apic_raw()','LOCAL_HANDOFF_PHYSICAL_CPU'),
            ('uncoordinated-wait','scheduler','scheduler_task_enter_mode(task,true,false)',
             'scheduler_task_enter_mode(task,false,false)','LOCAL_WAIT_ADMISSION_BEFORE_MUTATION'),
        ])
    cases=[]
    for name,key,old,new,expected in mutations:
        E.require(old in sources[key],'LOCAL_STATIC_MUTATION_SITE: '+name)
        altered=dict(sources);altered[key]=altered[key].replace(old,new);reason=None
        try:source_predicate(altered)
        except (ValueError,KeyError) as error:reason=str(error)
        E.require(reason is not None,'LOCAL_STATIC_MUTATION_ACCEPTED: '+name)
        E.require(reason==expected,'LOCAL_STATIC_UNRELATED_REJECTION: '+name)
        cases.append({'name':name,'expected':expected,'actual':reason,'status':'REJECTED_STATIC',
            'before_sha256':E.identity(sources[key]),'after_sha256':E.identity(altered[key])})
    result={'status':'PASS','positive':positive,'cases':cases}
    E.write(output,result);return result


def migration_record_controls(envelope,bases):
    native=V.module('verify-memory-observation').FOUNDATION
    frame=next(row for row in envelope['commands'] if row['payload']=='cpulocal migration')
    lines=native.transaction_segment(envelope['serial'].splitlines(),frame)
    normalized=V.identity_atomic_lines(lines,('[MIGRATION] ','[MIGRATION_CHECK] ','[MIGRATION_PRESSURE] '))
    records=[line for line in normalized if line.startswith('[CPU_LOCAL][MIGRATION] ')]
    pressure=[line for line in normalized if line.startswith('[CPU_LOCAL][MIGRATION_PRESSURE] ')]
    end='[CPU_LOCAL][MIGRATION_CHECK] PASS';topology=envelope['topology']
    positive=V.segment_proof(lines,'cpulocal migration',topology,bases)
    complete=pressure+records+[end]
    atomic=['[REAPER] FREE id='+line for line in complete]
    E.require(positive==V.segment_proof(complete,'cpulocal migration',topology,bases)==
              V.segment_proof(atomic,'cpulocal migration',topology,bases),'LOCAL_ATOMIC_PREFIX_CHANGED_MEANING')
    controls=[
        ('missing-migration',records[:-1]+[end],'LOCAL_MIGRATION_POPULATION'),
        ('duplicate-migration',records+[records[0],end],'LOCAL_MIGRATION_POPULATION'),
        ('reordered-migration',[records[1],records[0],*records[2:],end],'LOCAL_MIGRATION_POPULATION'),
        ('foreign-prefix',['unexpected'+records[0],*records[1:],end],'LOCAL_ATOMIC_PREFIX'),
        ('wrong-atomic-kind',['[REAPER] FREE id=[CPU_LOCAL][SAMPLE] slot=0',*records,end],
            'LOCAL_ATOMIC_RECORD_KIND'),
        ('missing-migration-end',records,'LOCAL_MIGRATION_COVERAGE'),
        ('migration-error',[records[0].replace('errors=0','errors=1'),*records[1:],end],
            'LOCAL_MIGRATION_SAMPLE'),
        ('empty-migration',[records[0].replace('samples=128','samples=0'),*records[1:],end],
            'LOCAL_MIGRATION_SAMPLE'),
        ('split-migration',[records[0].replace('samples=128','samples=\n128'),*records[1:],end],None)]
    controls=[(name,pressure+changed,expected) for name,changed,expected in controls]
    if pressure:
        controls.extend([
            ('missing-pressure',records+[end],'LOCAL_MIGRATION_PRESSURE_POPULATION'),
            ('duplicate-pressure',pressure+complete,'LOCAL_MIGRATION_PRESSURE_POPULATION'),
            ('invalid-pressure',[pressure[0].replace('valid=1','valid=0'),*records,end],
             'LOCAL_MIGRATION_PRESSURE_COMPLETION')])
    cases=[]
    for name,changed,expected in controls:
        reason=None
        try:V.segment_proof('\n'.join(changed).splitlines(),'cpulocal migration',topology,bases)
        except ValueError as error:reason=str(error)
        if expected is None:
            E.require(reason is not None and reason.startswith('invalid literal for int()'),
                      'LOCAL_SPLIT_RECORD_WRONG_REASON')
        else:E.require(reason==expected,'LOCAL_MIGRATION_NEGATIVE_WRONG_REASON: '+name+': '+str(reason))
        cases.append({'name':name,'status':'REJECTED','reason':reason,'mutated_lines':changed})
    return {'positive':positive,'atomic_prefix_positive':True,'cases':cases}


def record_controls(evidence,output):
    commands=V.focal_commands(evidence)
    index=read(evidence/'local-boots.json');path=evidence/index['runs'][0]['path'];V.verify(path,commands)
    serial=(path/'qemu-serial.log').read_text().splitlines()
    native=V.module('verify-memory-observation').FOUNDATION
    frame=next(json.loads(line) for line in (path/'framed.jsonl').read_text().splitlines()
               if json.loads(line)['payload']=='cpulocal preemption')
    lines=native.transaction_segment(serial,frame);positive=V.preemption(lines,'preemption');cases=[]
    def modify(group,key,value,index=0):
        changed=list(lines);matches=[i for i,line in enumerate(changed) if line.startswith('[CPU_LOCAL]['+group+'] ')]
        at=matches[index];changed[at]=re.sub(r'\b'+re.escape(key)+r'=\S+',key+'='+str(value),changed[at]);return changed
    handoff_reason=('LOCAL_TRANSFERRED_TASK_LOCK_SET' if positive['handoff'].get('schema',1)==2
                    else 'LOCAL_HISTORICAL_TRANSFERRED_LOCK_SET')
    controls=[('masked-section',modify('PREEMPT','if',0,1),'LOCAL_PROTECTED_COUNT_IF_REQUEST'),
        ('early-migration',modify('PREEMPT','slot',31,1),'LOCAL_PROTECTED_IDENTITY'),
        ('lost-request',modify('PREEMPT','request',0,2),'LOCAL_PROTECTED_COUNT_IF_REQUEST'),
        ('missing-ticks',modify('PREEMPT','received',0,3),'LOCAL_DEFERRED_TICK_ACCOUNTING'),
        ('double-charge',modify('PREEMPT','charged',1+positive['samples'][0]['charged'],2),'LOCAL_DEFERRED_TICK_ACCOUNTING'),
        ('competitor-not-ready',modify('DEFERRED','ready',0),'LOCAL_READY_COMPETITOR_OR_IF'),
        ('wrong-task',modify('DEFERRED','from',0),'LOCAL_PHYSICAL_HANDOFF'),
        ('extra-handoff-reference',modify('DEFERRED','count',positive['handoff']['count']+1),handoff_reason),
        ('unwitnessed-irq-delay',modify('DEFERRED','reason',1),'LOCAL_DEFERRED_CAUSE'),
        ('unpaid-tick-debt',modify('DEFERRED','pending',1),'LOCAL_HANDOFF_TICK_ACCOUNTING')]
    for name,changed,expected in controls:
        reason=None
        try:V.preemption(changed,'preemption')
        except ValueError as error:reason=str(error)
        E.require(reason==expected,'LOCAL_RECORD_NEGATIVE_WRONG_REASON: '+name+': '+str(reason))
        cases.append({'name':name,'status':'REJECTED','reason':reason,'mutated_lines':changed})
    envelope=V.module('verify-device-mapping-cache').envelope(path,commands,8,'normal','kvm')
    original=envelope['serial'];topology=envelope['topology'];root=envelope['root']
    bindings,bases=V.boot_binding(original,topology,root)
    bsp=next(slot for slot,(_,role) in topology.items() if role=='BSP')
    ap=next(slot for slot,(_,role) in topology.items() if role=='AP')
    bsp_line=next(line for line in original.splitlines() if line.startswith('[CPU_LOCAL][BIND] slot='+str(bsp)+' '))
    ap_line=next(line for line in original.splitlines() if '[CPU_LOCAL][BIND] slot='+str(ap)+' ' in line)
    normalized=original.replace(ap_line,ap_line.removeprefix('RPL'))
    V.boot_binding(normalized,topology,root)
    binding_cases=[]
    for name,changed,expected in (
        ('trampoline-prefix-on-bsp',original.replace(bsp_line,'RPL'+bsp_line),'LOCAL_TRAMPOLINE_PREFIX_ROLE'),
        ('unknown-trampoline-prefix',normalized.replace('[CPU_LOCAL][BIND] slot='+str(ap)+' ',
            'RPX[CPU_LOCAL][BIND] slot='+str(ap)+' '),'LOCAL_BIND_CPU_COVERAGE'),
        ('missing-ap-binding',original.replace(ap_line,'[TEST_FIXTURE] omitted binding'),'LOCAL_BIND_CPU_COVERAGE'),
        ('duplicate-binding',original+'\n'+bsp_line+'\n','LOCAL_BIND_CPU_COVERAGE'),
        ('foreign-root',original.replace(bsp_line,re.sub(r' root=0x[0-9a-f]+',' root=0x1000',bsp_line)),
            'LOCAL_BIND_IDENTITY_GEOMETRY'),
    ):
        E.require(changed!=original,'LOCAL_BINDING_MUTATION_SITE');reason=None
        try:V.boot_binding(changed,topology,root)
        except ValueError as error:reason=str(error)
        E.require(reason==expected,'LOCAL_BINDING_NEGATIVE_WRONG_REASON: '+name+': '+str(reason))
        binding_cases.append({'name':name,'status':'REJECTED','reason':reason,'mutated_sha256':E.identity(changed)})
    result={'status':'PASS','origin':path.relative_to(evidence).as_posix(),
        'serial_sha256':E.sha(path/'qemu-serial.log'),'frame_sha256':E.sha(path/'framed.jsonl'),
        'positive':positive,'cases':cases,'binding_cases':binding_cases,
        'migration':migration_record_controls(envelope,bases),
        'authority':'Decoder negatives from actual raw records, no additional boot credit.'}
    E.write(output,result);return result


def codegen_controls(evidence,output):
    decoder=V.module('per-cpu-codegen');elf=evidence/'candidates/selftest/kernel.elf'
    original=decoder.captured_seed(evidence)
    decoder.inspect_kernel(original);cases=[]
    for name,altered,expected in (
        ('late-selector-writer',original+'\n0000000000000001 <unapproved_writer>:\n   1:\tmov %ax,%gs\n',
         'GS_UNAUTHORIZED_SELECTOR_WRITER'),
        ('late-base-writer',original+'\n0000000000000001 <unapproved_writer>:\n   1:\twrmsr\n',
         'GS_UNREVIEWED_MSR_WRITER'),
        ('fsgsbase-enabled',original+'\n0000000000000001 <unapproved_writer>:\n   1:\twrgsbase %rax\n',
         'GS_UNAUTHORIZED_OPCODE'),
        ('swapgs-introduced',original+'\n0000000000000001 <unapproved_writer>:\n   1:\tswapgs\n',
         'GS_UNAUTHORIZED_OPCODE'),
        ('counter-elided',original.replace('<preempt_disable>:', '<counter_removed>:'),
         'GS_PRODUCTION_MECHANISM_MISSING'),
    ):
        reason=None
        try:decoder.inspect_kernel(altered)
        except ValueError as error:reason=str(error)
        E.require(reason==expected,'LOCAL_CODEGEN_NEGATIVE_WRONG_REASON: '+name)
        cases.append({'name':name,'status':'REJECTED','reason':reason,'fixture_sha256':E.identity(altered)})
    result={'status':'PASS','elf_sha256':E.sha(elf),'cases':cases,
        'authority':'Synthetic opcode/control-flow decoder mutations seeded from the actual ELF; not executed guest code.'}
    E.write(output,result);return result


def async_controls(output):
    decoder=V.module('per-cpu-scheduler')
    launch='schedtest yield 4 20000';wait='schedtest async-wait 7 900000'
    start='[SCHED][STRESS] YIELD_START';complete='[SCHED][STRESS] YIELD_COMPLETE'
    waited='[SCHED][ASYNC_WAIT] PASS run=7 kind=YIELD'
    def accept(sequence,payload):
        return f'[HARNESS][FRAME] ACCEPT seq={sequence} crc={zlib.crc32(payload.encode())&0xffffffff:08x} len={len(payload.encode())}'
    lines=[accept(2,launch),'[HARNESS][BEGIN] seq=2',start+' run=7',
        '[HARNESS][END] seq=2 status=0',accept(3,wait),'[HARNESS][BEGIN] seq=3',
        complete+' run=7',waited,'[HARNESS][END] seq=3 status=0']
    journal=[{'kind':'before','sequence':2,'value':0,'args':[launch,start,'900','stress','0'],'ns':1},
        {'kind':'after','sequence':2,'value':0,'args':['0','COMPLETE'],'ns':2},
        {'kind':'before','sequence':3,'value':4,'args':[wait,waited,'900','stress','0'],'ns':3},
        {'kind':'after','sequence':3,'value':0,'args':['0','COMPLETE'],'ns':4}]
    record='[CL13][ASYNC] PASS kind=YIELD run=7 marker_order=END_BEFORE_COMPLETE launch_status=0 completion_status=0 elapsed_ms=10 start_line=3 end_line=4 completion_line=7\n'
    with tempfile.TemporaryDirectory(prefix='cpu-local-async-control-') as temporary:
        path=Path(temporary)
        (path/'frames.jsonl').write_text(''.join(json.dumps(row)+'\n' for row in journal))
        (path/'async.log').write_text(record)
        positive=decoder.async_records(path,lines,decoder.frames(path,lines));cases=[]
        controls=[('wrong-completion-run',lines[:6]+[complete+' run=8']+lines[7:],record,'SCHEDULER_ASYNC_RUN_IDENTITY'),
            ('missing-completion',lines[:6]+['unrelated record']+lines[7:],record,'SCHEDULER_ASYNC_RUN_IDENTITY'),
            ('wrong-recorded-order',lines,record.replace('END_BEFORE_COMPLETE','COMPLETE_BEFORE_END'),'SCHEDULER_ASYNC_RECORDED_ORDER'),
            ('missing-completion-journal',lines,'','SCHEDULER_ASYNC_COMPLETION_COVERAGE'),
            ('duplicate-completion-journal',lines,record+record,'SCHEDULER_ASYNC_COMPLETION_COVERAGE'),
            ('invalid-launch-boundary',lines,record.replace('end_line=4','end_line=6'),'SCHEDULER_ASYNC_LAUNCH_IDENTITY')]
        for name,changed,raw,expected in controls:
            (path/'async.log').write_text(raw);reason=None
            try:decoder.async_records(path,changed,decoder.frames(path,changed))
            except ValueError as error:reason=str(error)
            E.require(reason==expected,'SCHEDULER_ASYNC_NEGATIVE_WRONG_REASON: '+name+': '+str(reason))
            cases.append({'name':name,'status':'REJECTED','reason':reason})
    result={'status':'PASS','positive':positive,'cases':cases,
        'authority':'Synthetic transport records test completion identity and chronology; no guest execution credit.'}
    E.write(output,result);return result


def stack_profile_controls(output):
    """Resolve actual GNU make flags; reject loss of a frozen test macro."""
    decoder=V.module('per-cpu-scheduler');cases=[]
    def expanded(flags):
        body='.PHONY: stack-profile-observe\nstack-profile-observe:\n\t@$(info PROFILE_FLAGS=$(CFLAGS_KERNEL)):\n'
        result=subprocess.run(['make','--no-print-directory','-s','-f','makefile','-f','-',
                               'stack-profile-observe',*flags],input=body,text=True,
                              capture_output=True,cwd=E.ROOT,check=True)
        rows=[line.removeprefix('PROFILE_FLAGS=') for line in result.stdout.splitlines()
              if line.startswith('PROFILE_FLAGS=')]
        E.require(len(rows)==1,'STACK_PROFILE_MAKE_OUTPUT')
        return shlex.split(rows[0])
    def recursive(flags):
        return [v for v in flags if not v.startswith('KERNEL_EXTRA_CFLAGS=')]+[
                'KERNEL_EXTRA_CFLAGS=-fstack-usage']
    def same_policy(original,stack):
        E.require(sorted(stack)==sorted([*original,'-fstack-usage']),
                  'STACK_PROFILE_FLAG_LOSS')
    for name,extra in [('default',''),('quantum1','-DHOBBYOS_SCHED_TEST_QUANTUM=1'),
                       ('quantum7','-DHOBBYOS_SCHED_TEST_QUANTUM=7'),
                       ('negative','-DHOBBYOS_SCHED_NEGATIVE_STALE_SLOT_CAPTURE')]:
        flags=['DEBUG_ASSERT=1','SELFTEST=1','SELFTEST_AUTORUN=1']
        if extra:flags+=['KERNEL_EXTRA_CFLAGS='+extra]
        original=expanded(flags);stack=expanded(recursive(decoder.stack_flags(flags)))
        same_policy(original,stack)
        cases.append({'name':name,'status':'PASS','original_flags':original,'stack_flags':stack})
        if extra:
            reason=None
            try:same_policy(original,expanded(recursive(flags)))
            except ValueError as error:reason=str(error)
            E.require(reason=='STACK_PROFILE_FLAG_LOSS','STACK_PROFILE_NEGATIVE_REASON')
            cases.append({'name':name+'-lost-macro','status':'REJECTED','reason':reason})
    for name,flags,expected in [
        ('unknown-macro',['KERNEL_EXTRA_CFLAGS=-DHOBBYOS_UNKNOWN_TEST'],'SCHEDULER_STACK_UNKNOWN_TEST_MACRO'),
        ('policy-override',['KERNEL_C_POLICY_FLAGS=-O0'],'SCHEDULER_STACK_POLICY_OVERRIDE'),
        ('duplicate-flags',['SELFTEST=1','SELFTEST=0'],'SCHEDULER_STACK_DUPLICATE_FLAG')]:
        reason=None
        try:decoder.stack_flags(flags)
        except ValueError as error:reason=str(error)
        E.require(reason==expected,'STACK_PROFILE_ADAPTER_NEGATIVE_REASON: '+name)
        cases.append({'name':name,'status':'REJECTED','reason':reason})
    result={'status':'PASS','cases':cases,'makefile_sha256':E.sha(E.ROOT/'makefile'),
            'authority':'Actual GNU make flag expansion and causal flag loss; no new VM or runtime credit.'}
    if output:E.write(output,result)
    return result


def async_status_controls(output):
    """Exercise the real Bash adapter/oracle and raw transaction decoder."""
    decoder=V.module('per-cpu-scheduler');cases=[]
    payload='schedtest async-wait 7 900000'
    marker='[SCHED][ASYNC_WAIT] PASS run=7 kind=YIELD'
    prefix='source '+shlex.quote(str(E.ROOT/'scripts/harness-framed.sh'))+'\n'
    with tempfile.TemporaryDirectory(prefix='scheduler-status-controls-') as temporary:
        path=Path(temporary)
        # Replace only event delivery. The real wrapper must preserve payload,
        # timeout, profile, status and native marker authority arguments.
        script=prefix+'framed_send_transaction(){ printf "%s\\n" "$@"; }\n'+decoder.completion_bridge()
        for name,args,expected,reason in [
            ('scheduler-wait',[payload,marker,'900','stress','0'],
             [payload,marker,'900','stress','0','0','1'],None),
            ('sync-wait',['synctest async-wait 7 900000','[SYNC][ASYNC_WAIT] PASS run=7 kind=TIMER_CANCEL','900','stress','0'],
             ['synctest async-wait 7 900000','[SYNC][ASYNC_WAIT] PASS run=7 kind=TIMER_CANCEL','900','stress','0','0','1'],None),
            ('ordinary-stays-strict',['schedtest check','[SCHED][CHECK] PASS','90','stress','0'],
             ['schedtest check','[SCHED][CHECK] PASS','90','stress','0','1','0'],None),
            ('wrong-run',[payload,marker.replace('run=7','run=8'),'900','stress','0'],None,'ASYNC_WAIT_CONTRACT_MISMATCH'),
            ('wrong-family',[payload,marker.replace('[SCHED]','[SYNC]'),'900','stress','0'],None,'ASYNC_WAIT_CONTRACT_MISMATCH'),
            ('allow-failure',[payload,marker,'900','stress','0 1'],None,'ASYNC_WAIT_CONTRACT_MISMATCH'),
        ]:
            command='framed_send_complete '+' '.join(shlex.quote(v) for v in args)
            run=subprocess.run(['bash','-c',script+'if '+command+'; then exit 0; else printf "%s\\n" "$HARNESS_FRAME_LAST_CLASSIFICATION"; exit 1; fi'],
                               capture_output=True,text=True)
            E.require((run.returncode==0 and run.stdout.splitlines()==expected) if reason is None else
                      (run.returncode==1 and run.stdout.strip()==reason),'ASYNC_STATUS_ADAPTER_CONTROL: '+name+': '+run.stderr)
            cases.append({'name':name,'status':'PASS' if reason is None else 'REJECTED','reason':reason})
        accept=f'[HARNESS][FRAME] ACCEPT seq=3 crc={zlib.crc32(payload.encode())&0xffffffff:08x} len={len(payload)}'
        lines=[accept,'[HARNESS][BEGIN] seq=3',
            '[SCHED][ASYNC_WAIT] PASS run=[REAPER] FREE id=7 kind=YIELD workers=8',
            '[HARNESS][END] seq=3 status=0']
        log=path/'serial.log';log.write_text('\n'.join(lines)+'\n')
        def classify(raw,legacy=False):
            log.write_text('\n'.join(raw)+'\n')
            call=(['framed_evaluate_log_contract','SYNC',str(log),'unused',marker] if legacy else
                  ['framed_evaluate_status_log_contract',str(log),'3','0',marker])
            run=subprocess.run(['bash','-c',prefix+'if '+' '.join(shlex.quote(v) for v in call)+
                '; then printf "PASS"; else printf "%s" "$HARNESS_FRAME_LAST_CLASSIFICATION"; fi'],capture_output=True,text=True)
            E.require(run.returncode==0,'ASYNC_STATUS_ORACLE_EXECUTION');return run.stdout
        E.require(classify(lines,True)=='GUEST_COMMAND_CONTRACT_FAILURE','ASYNC_STATUS_ORIGINAL_NOT_REPRODUCED')
        E.require(classify(lines)=='PASS','ASYNC_STATUS_INTERLEAVING_REJECTED')
        for name,changed,expected in [
            ('handler-failed',lines[:-1]+['[HARNESS][END] seq=3 status=1'],'GUEST_COMMAND_FAILURE'),
            ('marker-cannot-hide-failure',lines[:-1]+[marker,'[HARNESS][END] seq=3 status=1'],'GUEST_COMMAND_FAILURE'),
            ('missing-begin',[lines[0],*lines[2:]],'GUEST_COMMAND_CONTRACT_FAILURE'),
            ('missing-accept',lines[1:],'GUEST_COMMAND_CONTRACT_FAILURE'),
            ('missing-end',lines[:-1],'GUEST_COMMAND_STALL'),
            ('wrong-end-sequence',lines[:-1]+['[HARNESS][END] seq=4 status=0'],'GUEST_COMMAND_STALL'),
        ]:
            reason=classify(changed);E.require(reason==expected,'ASYNC_STATUS_ORACLE_CONTROL: '+name)
            cases.append({'name':name,'status':'REJECTED','reason':reason})
        # The offline consumer still proves payload checksum and exact framing;
        # native status authority does not make those identity checks optional.
        before={'kind':'before','sequence':2,'value':0,'args':[payload,marker,'900','stress','0','0','1'],'ns':1}
        after={'kind':'after','sequence':2,'value':0,'args':['0',''],'ns':2}
        raw=[line.replace('seq=3','seq=2') for line in lines]
        (path/'frames.jsonl').write_text(json.dumps(before)+'\n'+json.dumps(after)+'\n')
        E.require(len(decoder.frames(path,raw))==1,'ASYNC_STATUS_RAW_POSITIVE')
        for name,changed in [('wrong-checksum',[raw[0].replace('crc=','crc=0'),*raw[1:]]),
                             ('duplicate-end',[*raw,raw[-1]]),
                             ('missing-end-raw',raw[:-1])]:
            reason=None
            try:decoder.frames(path,changed)
            except ValueError as error:reason=str(error)
            E.require(reason=='SCHEDULER_FRAME_CRC_ORDER','ASYNC_STATUS_RAW_CONTROL: '+name)
            cases.append({'name':name,'status':'REJECTED','reason':reason})
    result={'status':'PASS','cases':cases,'strict_original_rejection':'GUEST_COMMAND_CONTRACT_FAILURE',
        'authority':'Actual Bash wrapper and existing status oracle plus independent raw frame decoder; synthetic delivery only, no new VM.',
        'completion_controls':'The original separate async completion identity/order negatives remain required.'}
    if output is not None:E.write(output,result)
    return result


def async_yield_controls(output):
    """Real Bash completion adapter plus closed raw launch/wait identities."""
    decoder=V.module('per-cpu-scheduler');cases=[]
    launch='schedtest yield 4 250000';wait='schedtest async-wait 7 1800000'
    start='[SCHED][STRESS] YIELD_START';complete='[SCHED][STRESS] YIELD_COMPLETE'
    waited='[SCHED][ASYNC_WAIT] PASS run=7 kind=YIELD'
    def accept(sequence,payload):
        return f'[HARNESS][FRAME] ACCEPT seq={sequence} crc={zlib.crc32(payload.encode())&0xffffffff:08x} len={len(payload)}'
    launch_lines=[accept(2,launch),'[HARNESS][BEGIN] seq=2',
                  start+' run=7 workers=4 iterations=250000','[HARNESS][END] seq=2 status=0']
    mixed=complete+' run=[SCHED][ASYNC_WAIT] PASS run=7 workers=74 iterations= kind=YIELD250000'
    final_lines=[accept(3,wait),'[HARNESS][BEGIN] seq=3',mixed,'[HARNESS][END] seq=3 status=0']
    journal=[{'kind':'before','sequence':2,'value':0,'args':[launch,start,'1800','stress','0'],'ns':1},
        {'kind':'after','sequence':2,'value':0,'args':['0','COMPLETE'],'ns':2},
        {'kind':'before','sequence':3,'value':4,'args':[wait,waited,'1800','stress','0','0','1'],'ns':3},
        {'kind':'after','sequence':3,'value':0,'args':['0','COMPLETE'],'ns':4}]
    with tempfile.TemporaryDirectory(prefix='scheduler-yield-controls-') as temporary:
        path=Path(temporary);serial=path/'serial.log';log=path/'async.log'
        prefix='source '+shlex.quote(str(E.ROOT/'scripts/harness-framed.sh'))+'\n'
        prefix+='serial='+shlex.quote(str(serial))+'\nHARNESS_ASYNC_RECORD_LOG='+shlex.quote(str(log))+'\n'
        # Delivery is synthetic; parsing, adapter, exact status oracle and
        # offline checksum/sequence validation are the production collectors.
        delivery='''
framed_send_launch(){
  printf '%s\\n' %s >>"$serial"
  HARNESS_FRAME_LAST_SEQUENCE=2; HARNESS_FRAME_LAST_STATUS=0
}
framed_send_complete(){
  [[ $1 == %s && $2 == %s && $3 == 1800 && $4 == stress && $5 == 0 ]] || return 1
  printf '%%s\\n' %s >>"$serial"
  HARNESS_FRAME_LAST_SEQUENCE=3; HARNESS_FRAME_LAST_STATUS=%s
  framed_evaluate_status_log_contract "$serial" 3 0 "$2"
}
'''
        arguments=['YIELD',launch,start,complete,'1800','stress']
        for name,tail,status,arguments_override,expected in [
            ('interleaved-completion',final_lines,'0',None,None),
            ('unprinted-completion',final_lines[:2]+final_lines[-1:],'0',None,None),
            ('complete-line-present',final_lines[:2]+[complete+' run=7 workers=4 iterations=250000']+final_lines[-1:],'0',None,None),
            ('failed-wait',final_lines[:-1]+['[HARNESS][END] seq=3 status=1'],'1',None,'GUEST_COMMAND_FAILURE'),
            ('missing-wait-end',final_lines[:-1],'0',None,'GUEST_COMMAND_STALL'),
            ('wrong-wait-sequence',final_lines[:-1]+['[HARNESS][END] seq=4 status=0'],'0',None,'GUEST_COMMAND_STALL'),
            ('wrong-yield-command',final_lines,'0',['YIELD','schedtest cpu-pin 250000',start,complete,'1800','stress'],'YIELD_COMPLETION_CONTRACT_MISMATCH'),
            ('wrong-completion-kind',final_lines,'0',['YIELD',launch,start,'[SCHED][CPU_PIN] PASS','1800','stress'],'YIELD_COMPLETION_CONTRACT_MISMATCH'),
        ]:
            serial.write_text('');log.write_text('')
            body=delivery % ('%s',' '.join(shlex.quote(s) for s in launch_lines),
                 shlex.quote(wait),shlex.quote(waited),' '.join(shlex.quote(s) for s in tail),status)
            command='framed_schedtest_async '+' '.join(shlex.quote(v) for v in (arguments_override or arguments))
            result=subprocess.run(['bash','-c',prefix+decoder.yield_completion_bridge()+body+
                'if '+command+'; then exit 0; else printf "CONTROL_REASON=%s\\n" "$HARNESS_FRAME_LAST_CLASSIFICATION"; exit 1; fi'],
                capture_output=True,text=True)
            E.require((result.returncode==0 and 'completion_authority=WAIT_HANDLER_STATUS wait_sequence=3' in result.stdout)
                if expected is None else (result.returncode==1 and 'CONTROL_REASON='+expected in result.stdout),
                'YIELD_ADAPTER_CONTROL: '+name+': '+result.stdout+result.stderr)
            cases.append(dict(name=name,status='PASS' if expected is None else 'REJECTED',reason=expected))
            if expected is None:
                (path/'frames.jsonl').write_text(''.join(json.dumps(r)+'\n' for r in journal))
                decoded=decoder.async_records(path,serial.read_text().splitlines(),
                    decoder.frames(path,serial.read_text().splitlines()),True)
                E.require(len(decoded)==1 and decoded[0]['completion_authority']=='WAIT_HANDLER_STATUS',
                          'YIELD_ADAPTER_RECORD_ROUNDTRIP')
        lines=launch_lines+final_lines
        record='[CL13][ASYNC] PASS kind=YIELD run=7 marker_order=OBSERVED_AT_WAIT_RETURN launch_status=0 completion_status=0 elapsed_ms=10 start_line=3 end_line=4 completion_line=8 completion_authority=WAIT_HANDLER_STATUS wait_sequence=3\n'
        (path/'frames.jsonl').write_text(''.join(json.dumps(r)+'\n' for r in journal))
        for name,changed,raw,expected in [
            ('stale-record-run',lines,record.replace('run=7','run=8'),'SCHEDULER_ASYNC_RUN_IDENTITY'),
            ('wrong-completion-sequence',lines,record.replace('wait_sequence=3','wait_sequence=4'),'SCHEDULER_YIELD_WAIT_RETURN'),
            ('missing-status-authority',lines,record.replace(' completion_authority=WAIT_HANDLER_STATUS',''),'SCHEDULER_ASYNC_RECORD_FIELDS'),
            ('unknown-record-field',lines,record.strip()+' invented=1\n','SCHEDULER_ASYNC_RECORD_FIELDS'),
            ('wrong-workload-population',lines[:2]+[lines[2].replace('workers=4','workers=3')]+lines[3:],record,'SCHEDULER_YIELD_WORKLOAD_IDENTITY'),
            ('premature-completion-observation',lines,record.replace('completion_line=8','completion_line=7'),'SCHEDULER_YIELD_WAIT_RETURN'),
            ('claim-physical-marker-order',lines,record.replace('OBSERVED_AT_WAIT_RETURN','END_BEFORE_COMPLETE'),'SCHEDULER_ASYNC_RECORDED_ORDER'),
            ('missing-completion-journal',lines,'','SCHEDULER_ASYNC_COMPLETION_COVERAGE'),
            ('duplicate-completion-journal',lines,record+record,'SCHEDULER_ASYNC_COMPLETION_COVERAGE'),
            ('wrong-payload-crc',[lines[0].replace('crc=','crc=0')]+lines[1:],record,'SCHEDULER_FRAME_CRC_ORDER'),
        ]:
            log.write_text(raw);reason=None
            try:decoder.async_records(path,changed,decoder.frames(path,changed),True)
            except ValueError as error:reason=str(error)
            E.require(reason==expected,'YIELD_RECORD_CONTROL: '+name+': '+str(reason))
            cases.append(dict(name=name,status='REJECTED',reason=reason))
        # Preserve the legacy marker refusal as a distinct control. No guest
        # timeout is classified as a negative kernel detection.
        serial.write_text('\n'.join(lines)+'\n')
        body=prefix+'framed_qemu_alive(){ return 0; }; harness_diagnose(){ :; };\n'
        command='framed_wait_marker_after_end '+shlex.quote(complete+' run=7')+' 1 0 control'
        result=subprocess.run(['bash','-c',body+'if '+command+'; then exit 0; else echo "$HARNESS_FRAME_LAST_CLASSIFICATION"; exit 1; fi'],capture_output=True,text=True)
        E.require(result.returncode==1 and 'GUEST_ASYNC_COMPLETION_TIMEOUT' in result.stdout,
                  'YIELD_ORIGINAL_REFUSAL_NOT_REPRODUCED')
    result=dict(status='PASS',cases=cases,original_refusal='GUEST_ASYNC_COMPLETION_TIMEOUT',
        authority='Actual Bash adapter/status oracle and raw decoder with synthetic delivery; actual C publication is a separate required proof.',guest_boots=0)
    if output:E.write(output,result)
    return result


def returned_stack_fault(directory,commands,lines,ends,result,foundation):
    """The inherited guard command may return before a remote CPU panics."""
    import concurrency_current as current
    import zlib
    E.require(len(commands)==1,'LOCAL_RETURNED_FAULT_CARDINALITY');row=commands[0]
    E.require(row['payload']=='schedtest negative-guard' and row['schema']==28 and
              row['classification']=='HANDLER_STATUS_REJECTED' and row['handler_status']==1,
              'LOCAL_RETURNED_FAULT_HANDLER')
    frame=f"tasktest exec {row['sequence']} {zlib.crc32(row['payload'].encode())&0xffffffff:08x} {row['payload']}"
    errors=current.live_input_errors(row,directory,frame,vars(foundation),terminal=True)
    E.require(not errors,'LOCAL_RETURNED_FAULT_INPUT: '+'; '.join(errors))
    profile=dict(name=result['profile'],smp='4',vm_id=result['vm_id'])
    errors=foundation.validate_transaction(row,lines,ends,profile,result['candidate_elf'],directory)
    E.require(errors==['command record schema is unsupported for the profile',
                      'command collector classification is not PASS'],
              'LOCAL_RETURNED_FAULT_FRAME: '+'; '.join(errors))
    raw=(directory/'qemu-serial.log').read_bytes()
    marker=b'[PANIC][DUMP_END] status=complete channel=serial'
    E.require(raw.count(marker)==1 and
              lines.count('[TASK][STACK][NEGATIVE] STACK_GUARD_CORRUPTION_DETECTED')==1 and
              lines.count('[PANIC][REASON] text=SCHED: invalid next context')==1,
              'LOCAL_RETURNED_FAULT_CAUSE')
    last=raw.index(marker)+len(marker)-1
    observations=[json.loads(line) for line in (directory/'serial-observations.jsonl').read_text().splitlines()]
    hits=[r for r in observations if r['offset']<=last<r['offset']+r['length']]
    E.require(len(hits)==1,'LOCAL_RETURNED_FAULT_OBSERVATION')
    observed=hits[0]['monotonic_ns']/1e9
    E.require(last>=row['end_byte_count'] and row['terminal_trigger_monotonic']<=observed<=
              row['trigger_monotonic']+row['deadline_seconds'], 'LOCAL_RETURNED_FAULT_DEADLINE')
    return [dict(row,returned_before_terminal_dump=True,terminal_dump_observed_monotonic=observed)]


def destructive_records(directory,lines,topology,commands,result,kind):
    name=kind.removeprefix('cpu-local-');E.require(name in FAULTS,'LOCAL_FAULT_KIND')
    E.require(len(commands)==1 and commands[0]['payload']==FAULT_COMMANDS[name],'LOCAL_FAULT_COMMAND')
    row=commands[0];text='\n'.join(lines[row['begin_line']:])
    E.require(row['elapsed_seconds']<=180 and FAULTS[name] in text and
              text.count('[PANIC][DUMP_END] status=complete channel=serial')==1,
              'LOCAL_EXPECTED_TERMINAL_CAUSE')
    E.require('terminal NMI unexpectedly returned' not in text and
              'corrupt base accepted' not in text,'LOCAL_CORRUPT_GS_ACCEPTED')
    if name=='bad-gs':
        E.require('[CPU_LOCAL][FAULT] kind=bad-gs emergency=nmi' in text and
                  'TRIPLE FAULT' not in text.upper(),'LOCAL_EMERGENCY_DUMP_MISSING')
    if name=='handoff':
        E.require(re.search(r'\[SCHED\]\[FINISH_FAULT\].* failed=0000000000000200 ',text),
                  'LOCAL_HANDOFF_NEGATIVE_WRONG_INVARIANT')
    if name=='stack-owner':
        E.require('[TASK][STACK] CORRUPTION id=' in text,'LOCAL_STACK_OWNER_NEGATIVE_WRONG_CAUSE')
    roots=re.findall(r'^\[LOW_ROOT\] ACTIVE root=([0-9a-f]+) ','\n'.join(lines),re.M)
    E.require(len(roots)==1,'LOCAL_FAULT_ROOT')
    bindings,_=V.boot_binding('\n'.join(lines),topology,int(roots[0],16))
    proof={'status':'EXPECTED_TERMINAL_FAILURE','kind':name,'bindings':bindings,
        'reason':FAULTS[name],'serial_sha256':E.sha(directory/'qemu-serial.log'),
        'instruction_authority':'Guard/readback source and codegen paired with actual terminal guest execution.'}
    if row.get('returned_before_terminal_dump'):
        proof['command_return']={'handler_status':row['handler_status'],'end_line':row['end_line'],
            'terminal_dump_observed_monotonic':row['terminal_dump_observed_monotonic'],
            'authority':'Original returned error and subsequent complete remote panic; no nonreturning classification claimed.'}
    return proof


def returned_fault_controls(evidence):
    """Exercise the exact captured asynchronous guard failure and mutations."""
    source=evidence/'local-destructive/stack-owner'
    foundation=V.module('verify-memory-observation').FOUNDATION
    original=[json.loads(line) for line in (source/'framed.jsonl').read_text().splitlines()]
    if original[0]['classification']!='HANDLER_STATUS_REJECTED':
        return {'status':'NOT_APPLICABLE','reason':'This captured command did not return before the terminal dump.'}
    result=read(source/'result.json');lines,ends=foundation.complete_serial(source/'qemu-serial.log')
    positive=returned_stack_fault(source,original,lines,ends,result,foundation);cases=[]
    for name,expected in [('handler','LOCAL_RETURNED_FAULT_HANDLER'),
        ('end','LOCAL_RETURNED_FAULT_FRAME'),('reason','LOCAL_RETURNED_FAULT_CAUSE'),
        ('missing-dump','LOCAL_RETURNED_FAULT_CAUSE'),('deadline','LOCAL_RETURNED_FAULT_DEADLINE')]:
        with tempfile.TemporaryDirectory(prefix='cpu-local-returned-fault-') as temporary:
            target=Path(temporary);commands=json.loads(json.dumps(original))
            for path in source.iterdir():
                if path.is_file():(target/path.name).symlink_to(path.resolve())
            def replace_file(filename,data):
                path=target/filename;path.unlink();path.write_bytes(data)
            if name=='handler':commands[0]['handler_status']=2
            if name=='end':commands[0]['end_line']+=1
            if name in ('reason','missing-dump'):
                raw=(source/'qemu-serial.log').read_bytes()
                raw=raw.replace(b'[PANIC][REASON] text=SCHED: invalid next context',
                    b'[PANIC][REASON] text=SCHED: invalid test context') if name=='reason' else \
                    raw.replace(b'[PANIC][DUMP_END] status=complete channel=serial',b'[PANIC][DUMP_END] status=incomplete channel=serial')
                replace_file('qemu-serial.log',raw)
            if name=='deadline':
                events=[json.loads(line) for line in (source/'serial-observations.jsonl').read_text().splitlines()]
                for row in events:row['monotonic_ns']+=int(181e9)
                replace_file('serial-observations.jsonl',(''.join(json.dumps(r)+'\n' for r in events)).encode())
            observed_lines,observed_ends=foundation.complete_serial(target/'qemu-serial.log')
            try:returned_stack_fault(target,commands,observed_lines,observed_ends,result,foundation)
            except ValueError as error:reason=str(error)
            else:raise ValueError('LOCAL_RETURNED_FAULT_MUTATION_ACCEPTED: '+name)
            E.require(reason.split(':',1)[0]==expected,'LOCAL_RETURNED_FAULT_NEGATIVE_REASON: '+name+': '+reason)
            cases.append({'name':name,'status':'EXPECTED_REJECTION','reason':reason})
    return {'status':'PASS','serial_sha256':E.sha(source/'qemu-serial.log'),
        'original_handler_status':positive[0]['handler_status'],'cases':cases,
        'new_vm_boots':0,'original_receipts_modified':False}


def collect_destructive(evidence):
    gate=V.module('memory-observation-gate');verifier=V.module('verify-memory-observation');runs=[]
    plan={'schema':1,'build_input_sha256':E.identity(E.manifest()),'commands':FAULT_COMMANDS,
        'candidate_id':E.identity(read(evidence/'candidates/selftest/candidate.json')),
        'profile':'q35-kvm-smp4','timeout_seconds':180,'ordinary_boot_credit':0,
        'note':'Four new CPU-local terminal controls and two inherited scheduler/stack terminal commands; separate VMs.'}
    plan_path=evidence/'local-destructive-plan.json'
    if plan_path.exists():E.require(read(plan_path)==plan,'LOCAL_TERMINAL_PLAN_CHANGED')
    else:E.write(plan_path,plan)
    for kind in FAULTS:
        path=evidence/'local-destructive'/kind
        args=['python3','-B','scripts/memory-qemu.py','--candidate',str(evidence/'candidates/selftest'),
            '--evidence',str(path),'--machine','q35','--accel','kvm','--smp','4',
            '--serial-backend','file','--fault-trace','--command',FAULT_COMMANDS[kind]]
        if not path.exists():
            try:gate.run(evidence,'local-negative-'+kind,args)
            except RuntimeError:E.require((path/'result.json').exists(),'LOCAL_NEGATIVE_TRANSPORT_WITHOUT_RECEIPT')
        else:
            E.require(read(path/'result.json')['cleanup'] and
                read(path/'result.json')['candidate_id']==plan['candidate_id'],
                'LOCAL_NEGATIVE_REPLAY_IDENTITY_OR_CLEANUP')
        proof=verifier.verify_run(path/'qemu-serial.log',failure_experiment='cpu-local-'+kind)
        if (path/'local-proof.json').exists():E.require(read(path/'local-proof.json')==proof,'LOCAL_NEGATIVE_PROOF_CHANGED')
        else:E.write(path/'local-proof.json',proof)
        runs.append({'kind':kind,'path':path.relative_to(evidence).as_posix()})
    target=evidence/'local-destructive.json';value={'runs':runs}
    if target.exists():E.require(read(target)==value,'LOCAL_TERMINAL_INDEX_CHANGED')
    else:E.write(target,value)


def run(evidence):
    # Offline controls may already have been completed before VM ownership
    # became available. Recompute and compare without replacing their receipts.
    with tempfile.TemporaryDirectory(prefix='cpu-local-fixture-collection-') as temporary:
        work=Path(temporary)
        for name,producer in (
            ('source',source_controls),
            ('record',lambda output:record_controls(evidence,output)),
            ('codegen',lambda output:codegen_controls(evidence,output)),
            ('async',async_controls)):
            value=producer(work/(name+'.json'));target=evidence/('local-'+name+'-fixtures.json')
            if target.exists():E.require(read(target)==value,'LOCAL_OFFLINE_FIXTURE_CHANGED: '+name)
            else:E.write(target,value)
    collect_destructive(evidence)
    returned=returned_fault_controls(evidence);target=evidence/'local-returned-fault-fixtures.json'
    if target.exists():E.require(read(target)==returned,'LOCAL_RETURNED_FAULT_REPLAY_CHANGED')
    else:E.write(target,returned)
    return verify(evidence)


def verify(evidence):
    # Re-execute the decoder/static negative suite from source and original
    # positive records. Previously generated PASS totals are not the oracle.
    with tempfile.TemporaryDirectory(prefix='cpu-local-fixture-replay-') as temporary:
        work=Path(temporary)
        sources=source_controls(work/'source.json');records=record_controls(evidence,work/'records.json')
        generated=codegen_controls(evidence,work/'codegen.json')
        asynchronous=async_controls(work/'async.json')
        E.require(sources==read(evidence/'local-source-fixtures.json') and
                  records==read(evidence/'local-record-fixtures.json') and
                  generated==read(evidence/'local-codegen-fixtures.json') and
                  asynchronous==read(evidence/'local-async-fixtures.json'),'LOCAL_FIXTURE_REPLAY_CHANGED')
    returned=returned_fault_controls(evidence)
    E.require(returned==read(evidence/'local-returned-fault-fixtures.json'),'LOCAL_RETURNED_FAULT_REPLAY_CHANGED')
    index=read(evidence/'local-destructive.json')['runs'];seen=set();proofs=[]
    for row in index:
        E.require(row['kind'] not in seen,'LOCAL_DUPLICATED_NEGATIVE');seen.add(row['kind'])
        path=evidence/row['path'];proof=V.module('verify-memory-observation').verify_run(
            path/'qemu-serial.log',failure_experiment='cpu-local-'+row['kind'])
        E.require(proof==read(path/'local-proof.json'),'LOCAL_DESTRUCTIVE_REPLAY_CHANGED');proofs.append(proof)
    E.require(seen==set(FAULTS),'LOCAL_DESTRUCTIVE_COVERAGE')
    return {'status':'PASS','destructive_boots':len(FAULTS),'static_negatives':len(sources['cases']),
            'record_negatives':len(records['cases'])+len(records['binding_cases'])+len(records['migration']['cases']),
            'codegen_negatives':len(generated['cases']),'async_negatives':len(asynchronous['cases']),
            'terminal_proofs':proofs,'returned_fault_controls':returned}
