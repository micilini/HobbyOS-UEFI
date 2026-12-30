#!/usr/bin/env python3
"""Compile the lifecycle composition against the production scheduler and hosted queue runner."""
from pathlib import Path
import argparse
import json
import re
import signal
import sys

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'scripts'))
import per_cpu_evidence as V

CASES=('pull-kill','normal-pending','pre-cancel','uninterruptible','generic-cancel','abort','departure',
       'before-notice','callbacks','on-cpu','rcu-retirement','two-reapers','snapshot-exit','snapshot-busy','snapshot-churn',
       'oom-arm','oom-cancel')
TIMERS='kernel/src/core/timers.c'
SYNC='kernel/src/shell/commands/cmd_synctest.c'
OOM='scripts/task-lifecycle-oom-host.c'
TERMINAL={'exit-twice':'TASK: duplicate exit','notify-failure':'TASK: lifecycle publish failed',
          'bad-intent':'REAPER: structural zombie fault','bad-wait':'REAPER: structural zombie fault'}
def producer():
    n=V.module('per-cpu-runqueue-host').producer('integration')
    old_inputs,compile_base=n.inputs,n.compile_arguments
    harness=n.HARNESS['scheduler']
    n.HARNESS['scheduler']='scripts/task-lifecycle-host.c'
    n.MARKERS['scheduler']='LIFECYCLE_HOST PASS'
    n.MUTANTS=mutants(n)
    def inputs():
        files=old_inputs()
        for path in (harness,'scripts/task-lifecycle-host.py',n.HARNESS['scheduler'],TIMERS,SYNC,OOM,
                     'kernel/src/core/task_lifecycle.c','kernel/src/core/reschedule_ipi.c'):
            files[path]=n.sha(ROOT/path)
        return dict(sorted(files.items()))
    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        args=compile_base(target,mode,binary,mutation,source_root)
        index=args.index('-Wl,--gc-sections')
        timer=str(mutation[1]) if mutation and mutation[0]==TIMERS else TIMERS
        # Both the retained command verifier and the ELF rebuilder locate
        # the output through the final -o pair, including for shell mutants.
        if mutation and mutation[0]==SYNC:
            args[index:index]=['-DSYNC_TEST_SOURCE="'+str(mutation[1])+'"']
        args[index:index]=['kernel/src/core/task_lifecycle.c',timer,OOM,
                           '-Wl,--wrap=scheduler_wait_admit',
                           '-iquote',str(Path(source_root)/'kernel/src/shell/commands')]
        if args[-2:]!=['-o',str(binary)] or args.count('-o')!=1:
            raise ValueError('LIFECYCLE_HOST_OUTPUT_ARGUMENT')
        return args
    def population():
        rows=[]
        for mode in n.MODES:
            rows.extend((name+'-'+mode,'scheduler',mode,(name,),0,None,None) for name in CASES)
            rows.extend((name+'-'+mode,'scheduler',mode,(name,),-signal.SIGABRT,
                         'TASK_SCHED_PANIC case='+name+' text='+predicate,None)
                        for name,predicate in TERMINAL.items())
            rows.extend((name+'-'+mode,target,mode,argv,status,predicate,(path,name+'.c'))
                        for name,path,_,_,target,argv,status,predicate in n.MUTANTS)
        return rows
    inherited_verify=n.verify
    def verify(directory):
        directory=Path(directory)
        result=inherited_verify(directory)
        report=json.loads((directory/'result.json').read_text())
        if report['status']!='PASS_ACTUAL_C' or report['guest_boots']!=0:
            raise ValueError('LIFECYCLE_HOST_STATUS')
        for name,_,_,args,status,reason,_ in population():
            stdout=(directory/(name+'-execute.stdout')).read_text()
            stderr=(directory/(name+'-execute.stderr')).read_text()
            if status:
                suffix=r'[1-9][0-9]*' if reason.endswith(' line=') else ' graph=0 from=0 to=0'
                valid=not stdout and re.fullmatch(re.escape(reason)+suffix+r'\n',stderr)
            else:
                pulls=3 if args==('callbacks',) else 1
                expected=(f'LIFECYCLE_HOST PASS case={args[0]} guest_boots=0 task=8 life=8 pulls={pulls} '
                          'cleanup=1 notified=1 claims=1 retired=1 freed=1 runtime=31000\n')
                valid=not stderr and stdout==expected
            if not valid:
                raise ValueError('LIFECYCLE_HOST_EXACT_RESULT: '+name)
        return result

    n.verify=verify
    n.inputs=inputs
    n.compile_arguments=compile_arguments
    n.population=population
    return n


def mutants(n):
    """Every change has a specific detecting operation and diagnostic."""
    rows=[]
    def change(name,case,before,after,oracle,path=n.SCHEDULER):
        reason=('TASK_SCHED_PANIC case='+case+' text='+oracle if oracle.startswith(('SCHED:','REAPER:'))
                else 'TASK_SCHED_ASSERT '+oracle+' line=')
        rows.append((name,path,before,after,'scheduler',(case,),-signal.SIGABRT,reason))

    change('oom-missing-receipt','oom-arm','*injected = true;', '*injected = false;',
           'oom_requires_own_allocation_receipt',TIMERS)
    change('oom-foreign-cancel','oom-cancel','bool balanced = oom_pending_conserved(&before, &after);',
           'bool balanced = oom_pending_conserved(&before, &after) && before.pending == after.pending;',
           'oom_observes_owner_despite_remote_timer_activity',SYNC)
    change('oom-extra-pending','oom-arm','available - cancelled - claimed == after->pending;',
           'available - cancelled - claimed <= after->pending;','extra_pending_node_is_rejected',SYNC)
    change('oom-ignored-claim','oom-arm','uint64_t claimed = after->claimed - before->claimed;',
           'uint64_t claimed = 0;','unmatched_claim_is_rejected',SYNC)
    change('stale-lookup','normal-pending','if (exact && task->lifecycle_generation != handle.lifecycle_generation)',
           'if (false && exact && task->lifecycle_generation != handle.lifecycle_generation)',
           'stale_handle_never_borrows_a_different_lifecycle',n.REGISTRY)
    change('repeat-request','normal-pending','if (t->kill_pending) { g_kill_stats.already_pending++;',
           'if (false) { g_kill_stats.already_pending++;','pending_request_is_idempotent')
    change('normal-over-kill','normal-pending','if (reason == TASK_EXIT_NORMAL && current->kill_pending &&',
           'if (false && reason == TASK_EXIT_NORMAL && current->kill_pending &&','cleanup_observes_fixed_reason')
    change('lost-preblock-kill','pre-cancel','if (cancel) {\n        g_waits_preblock_cancelled++;',
           'if (false && cancel) {\n        g_waits_preblock_cancelled++;','pending_cancellation_cannot_escape_into_wait')
    change('cancel-over-signal','before-notice','if (wake_fatal) *wake_fatal=task_mark_kill_pending_locked(t,notice);',
           'if (wake_fatal) *wake_fatal=task_mark_kill_pending_locked(t,notice);\n'
           '    if (t->wait_active) t->wake_reason=TASK_WAKE_CANCELLED;', 'cancel_preserves_pending_cell')
    change('wake-wrong-owner','before-notice','if (!t || t->lifecycle_generation != lifecycle || !t->wait_active ||',
           'if (!t || !lifecycle || !t->wait_active ||','wrong_lifecycle_cannot_win_live_wait')
    change('lost-delivery-pin','before-notice','    scheduler_wake_retire_locked(task);\n    if (task->task_class',
           '    scheduler_wake_retire_locked(task); ++g_wake_stats.delivery_pins;\n    if (task->task_class',
           'consumer_releases_cell_and_pin_exactly_once')
    change('missed-completion','departure','++g_wake_stats.completed;','(void)0;',
           'completion_only_publishes_after_off_cpu')
    change('reject-live-exit','callbacks','if (!t || t->lifecycle_generation != lifecycle || !t->wait_active ||',
           'if (!t || t->exit_started || t->lifecycle_generation != lifecycle || !t->wait_active ||',
           'exit_started_allows_the_live_wait')
    change('duplicate-cleanup','callbacks','if (cleanup) cleanup(cleanup_ctx);',
           'if (cleanup) { cleanup(cleanup_ctx); cleanup(cleanup_ctx); }','one_cleanup_invocation')
    change('failed-notice-commits','notify-failure','if(!notified){current->lifecycle_notify_failed=1;',
           'if(false && !notified){current->lifecycle_notify_failed=1;','terminal_identity_reason_and_single_cleanup')
    change('pin-follows-new-wait','callbacks','if (t && t->lifecycle_generation==lifecycle) {\n        if (!t->task_wake_timer_refs)',
           'if (t && t->lifecycle_generation==lifecycle && t->wait_generation==wait_generation) {\n        if (!t->task_wake_timer_refs)',
           'old_wait_generation_returns_its_own_pin')
    change('ignore-timer','callbacks','if(t->task_wake_timer_refs) m|=TASK_REAP_DEFER_TIMER_REFS;',
           '(void)0;','claim_must_exclude_outstanding_timer')
    change('claim-running-owner','on-cpu','if(t->on_cpu) m|=TASK_REAP_DEFER_ON_CPU;\n'
           '    if(task_is_current_locked((task_t*)t,&cpu)) m|=TASK_REAP_DEFER_CURRENT;\n'
           '    if(t->current_cpu_slot!=TASK_CPU_SLOT_NONE) m|=TASK_REAP_DEFER_CPU_SLOT;',
           '(void)cpu;','claim_must_exclude_current_owner')
    change('double-claim','two-reapers','!reference->handle.lifecycle_generation) return TASK_REGISTRY_INVALID;\n    task_t *task = find_locked(reference->handle.id);\n    if (task != reference->task || !task ||',
           '!reference->handle.lifecycle_generation) return TASK_REGISTRY_INVALID;\n    task_t *task = find_locked(reference->handle.id);\n    if (!task) return TASK_REGISTRY_OK;\n    if (task != reference->task || !task ||',
           'claimed_owner_cannot_be_claimed_twice',n.REGISTRY)
    change('shared-claim','two-reapers','else if (task->registry_references != (uint32_t)owned) result=TASK_REGISTRY_REFERENCED;',
           'else if (false) result=TASK_REGISTRY_REFERENCED;','claim_cannot_convert_a_shared_reference',n.REGISTRY)
    change('ignore-live-wait','bad-wait','if(t->wait_active) m|=TASK_REAP_DEFER_WAIT_ACTIVE;',
           '(void)0;','claim_must_exclude_active_wait')
    change('ticket-before-assignment','snapshot-exit','task_registry_result_t acquired=task_registry_try_enter(&registry);',
           'task_registry_result_t acquired=task_registry_enter(&registry);','idle_does_not_take_a_ticket_before_assignment')
    change('busy-means-empty','snapshot-busy','if (acquired==TASK_REGISTRY_BUSY) return false;',
           'if (acquired==TASK_REGISTRY_BUSY) return true;','registry_refusal_cannot_assign')
    change('skip-incoming-row','snapshot-exit','if (status==TASK_OBSERVE_OK && next!=prev)',
           'if (false && status==TASK_OBSERVE_OK && next!=prev)','snapshot_uses_preimage_not_post_exit_state')
    change('lost-final-attempt','snapshot-churn','attempt < TASK_OBSERVATION_ATTEMPTS;',
           'attempt+1 < TASK_OBSERVATION_ATTEMPTS;','four_distinct_cuts_preserve_first_cause_and_output',
           'kernel/src/core/task_observation.c')
    change('cross-page-duplicate','snapshot-churn','out[i] = rows[i].value;',
           'out[i] = rows[0].value;','no_duplicate_identity_across_pages','kernel/src/core/task_observation.c')
    return rows


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify','plan'))
    parser.add_argument('--evidence',type=Path)
    args=parser.parse_args()
    suite=producer()
    if args.mode=='plan':
        print(json.dumps(suite.population()))
    else:
        if not args.evidence:
            parser.error('run and verify require --evidence')
        if args.mode=='run':
            suite.run(args.evidence)
        print(json.dumps(suite.verify(args.evidence),sort_keys=True))
