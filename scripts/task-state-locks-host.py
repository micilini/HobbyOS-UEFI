#!/usr/bin/env python3
"""Actual task-state/scheduler C, bounded scenarios and causal mutations.

Privileged seams are in the C harnesses. These records never confer guest boot
credit. Verification consumes frozen source, binaries, argv and raw outputs.
"""
import argparse
import hashlib
import json
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parent.parent
STATE = 'kernel/src/core/task_state.c'
SCHEDULER = 'kernel/src/core/scheduler.c'
REGISTRY = 'kernel/src/core/task_registry.c'
GRAPH = 'kernel/src/core/lock_graph.c'
SELECTION = 'kernel/src/core/scheduler_selection.c'
ACCOUNTING = 'kernel/src/core/scheduler_accounting.c'
FIXTURE = 'kernel/src/core/scheduler_registry_test.c'
REAPTEST = 'kernel/src/shell/commands/cmd_reaptest.c'
HARNESS = {'state': 'scripts/task-state-lock-host.c',
           'graph': 'scripts/task-state-graph-host.c',
           'selection': 'scripts/scheduler-selection-host.c',
           'scheduler': 'scripts/task-state-scheduler-host.c',
           'preparation': 'scripts/task-state-preparation-host.c',
           'reap-observer': 'scripts/reaper-snapshot-observer-host.c'}
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
SCENARIOS = ('promotion', 'competing-selection', 'first-busy', 'second-busy',
             'wait-handoff', 'wait-observation', 'wait-abort', 'wake-race', 'reap-reference',
             'reap-batch-progress','boot-fixtures','fault-drain-budget')
FAULTS = ('missing-state-lock', 'wrong-state-lifecycle', 'extra-reference',
          'wrong-task-lock', 'double-finish', 'unlocked-transition','fault-return-race')
MARKERS = {'state': 'TASK_STATE_HOST PASS cases=21 transitions=8000 references=8002',
           'graph': 'TASK_STATE_GRAPH PASS cases=34',
           'selection': 'SCHEDULER_SELECTION PASS',
           'scheduler': 'TASK_STATE_SCHEDULER PASS',
           'preparation': 'TASK_STATE_PREPARATION PASS cases=17',
           'reap-observer': 'REAP_OBSERVER_HOST PASS cases=8 guest_boots=0'}
# name, producer, exact before/after, target, arguments, status, causal oracle.
MUTANTS = [
    ('reap-full-batch-delayed', SCHEDULER,
     'while (remaining-- && n<TASK_REAPER_BATCH_MAX) {', 'while (remaining--) {',
     'scheduler', ('reap-batch-progress',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT full_reap_batch_is_freed_before_next_task_ticket'),
    ('reap-unexamined-backlog-lost', SCHEDULER,
     'g_reaper_stats.current_zombies=backlog;', 'g_reaper_stats.current_zombies=zombies>=n?zombies-n:0;',
     'scheduler', ('reap-batch-progress',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT unexamined_backlog_remains_visible'),
    ('reap-observer-capacity-old', REAPTEST,
     '#define REAP_SNAPSHOT_CAPACITY STACK_OWNER_COUNT', '#define REAP_SNAPSHOT_CAPACITY (1000u+128u)',
     'reap-observer', (), -signal.SIGABRT, 'REAP_OBSERVER_ASSERT unique_full_owner_population'),
    ('reap-observer-limit-off-by-one', REAPTEST,
     'if(seen>=REAP_SNAPSHOT_CAPACITY){__atomic_add_fetch',
     'if(seen>=REAP_SNAPSHOT_CAPACITY-1){__atomic_add_fetch',
     'reap-observer', (), -signal.SIGABRT, 'REAP_OBSERVER_ASSERT unique_full_owner_population'),
    ('reap-observer-total-unchecked', REAPTEST,
     'if(x.offset!=off||x.written>4||x.total>REAP_SNAPSHOT_CAPACITY)',
     'if(x.offset!=off||x.written>4)',
     'reap-observer', (), -signal.SIGABRT, 'REAP_OBSERVER_ASSERT oversized_total_rejected_before_page_scan'),
    ('reap-observer-duplicate-ignored', REAPTEST,
     'if(g_page[i].id==g_snapshot_seen[j])__atomic_add_fetch(&c->duplicates,1,__ATOMIC_RELAXED);',
     'if(g_page[i].id==g_snapshot_seen[j])__atomic_add_fetch(&c->duplicates,0,__ATOMIC_RELAXED);',
     'reap-observer', (), -signal.SIGABRT, 'REAP_OBSERVER_ASSERT duplicate_remains_rejected'),
    ('contender-not-awake', FIXTURE,
     'if (!local_holder_ready()) {','if (false) {',
     'preparation', (), -signal.SIGABRT,
     'holder_waits_for_awake_contender_before_masking_bsp'),
    ('contender-not-pinned', FIXTURE,
     'preempt_disable();\n    local_fixture.contender_slot=cpu_local_slot_raw();',
     '(void)0;\n    local_fixture.contender_slot=cpu_local_slot_raw();',
     'preparation', (), -signal.SIGABRT,
     'awake_contender_retains_its_cpu_with_irqs_enabled'),
    ('finish-drain-omitted', SCHEDULER,
     'if (kind==TASK_STATE_TEST_DOUBLE_FINISH) scheduler_test_finish_drain();',
     'if (false) scheduler_test_finish_drain();',
     'scheduler', ('fault-return-race',), -signal.SIGABRT,
     'TASK_SCHED_PANIC case=fault-return-race text=SCHED: task state fault was not rejected'),
    ('resources-not-prepared', FIXTURE,
     'wait_flag(&local_fixture.resources_ready,local_fixture.deadline_ns)','true',
     'preparation', (), -signal.SIGABRT, 'resource_barrier_waits_before_locking'),
    ('boot-fixture-state-omitted', SCHEDULER,
     'queue_transaction=scheduler_task_enter(&guard_task);','(void)0;',
     'scheduler', ('boot-fixtures',), -signal.SIGABRT,
     'TASK_SCHED_PANIC case=boot-fixtures text=SCHED: task transition without state lock'),
    ('missing-functional-lock', STATE, '} else spin_lock(&task->state_lock);',
     '} else (void)0;', 'state', (), 1, 'TASK_STATE_ASSERT published_task_has_functional_lock'),
    ('identity-order-omitted', STATE, 'if (before(second, first)) {',
     'if (false) {', 'state', (), -signal.SIGABRT,
     'TASK_STATE_UNEXPECTED_PANIC LOCK: dependency validation failed error=8 from=40 to=40'),
    ('transfer-stage-omitted', STATE, 'pair->stage != TASK_STATE_PAIR_TRANSFERRING',
     'false', 'state', (), 1, 'TASK_STATE_ASSERT transfer_cannot_finish_twice'),
    ('foreign-reference-accepted', REGISTRY,
     'else if (task->registry_references != (uint32_t)owned) result=TASK_REGISTRY_REFERENCED;',
     'else if (false) result=TASK_REGISTRY_REFERENCED;',
     'state', (), 1, 'TASK_STATE_ASSERT foreign_reference_prevents_terminal_conversion'),
    ('terminal-claim-omitted', REGISTRY, 'task->reap_claimed=1;',
     'task->reap_claimed=0;', 'state', (), 1,
     'TASK_STATE_ASSERT sole_reference_converts_to_exclusive_claim'),
    ('reservation-not-exclusive', SCHEDULER,
     'g_scheduler_cpus[slot].selection.candidate==task) return true;',
     'g_scheduler_cpus[slot].selection.candidate==task) return false;',
     'scheduler', ('competing-selection',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT reserved_task_is_not_candidate_on_other_cpu'),
    ('priority-not-revalidated', SCHEDULER, 'if (observed_rank>=cpu->selection.rank) {',
     'if (true) {', 'scheduler', ('promotion',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT interactive_priority_revalidated_before_commit'),
    ('incoming-lifecycle-omitted', STATE, '!handle_matches(pair->incoming, incoming)',
     'false', 'scheduler', ('wrong-state-lifecycle',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT invalid_transfer_must_be_terminal'),
    ('uncertified-transition-accepted', SCHEDULER,
     '!scheduler_current_state_valid_locked(&g_scheduler_cpus[task->current_cpu_slot],task)) {\n        out->transition=TASK_TRANSITION_INVALID;',
     '!scheduler_current_state_valid_locked(&g_scheduler_cpus[task->current_cpu_slot],task)) {\n        out->transition=TASK_TRANSITION_NONE;',
     'scheduler', ('wait-observation',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT foreign_transition_token_is_not_accepted'),
    ('wait-generation-omitted', SCHEDULER,
     't->wait_generation != wait_gen || t->wake_reason != TASK_WAKE_NONE ||',
     '((void)wait_gen, false) || t->wake_reason != TASK_WAKE_NONE ||', 'scheduler', ('wait-observation',),
     -signal.SIGABRT, 'TASK_SCHED_ASSERT stale_wait_generation_cannot_win'),
    ('second-wake-accepted', SCHEDULER,
     't->wait_generation != wait_gen || t->wake_reason != TASK_WAKE_NONE ||',
     't->wait_generation != wait_gen || false ||', 'scheduler', ('wait-observation',),
     -signal.SIGABRT, 'TASK_SCHED_ASSERT already_won_on_cpu_wait_cannot_win_again'),
    ('task-lock-in-accounting', SCHEDULER,
     'if (irq_is_enabled()) kpanic("SCHED: accounting requires local IRQ exclusion");',
     'if (irq_is_enabled()) kpanic("SCHED: accounting requires local IRQ exclusion");\n'
     '    spin_lock(&g_scheduler_cpus[cpu_local_slot_raw()].current->state_lock);',
     'scheduler', ('first-busy',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT accounting_path_has_no_instrumented_lock'),
    ('unprotected-state-transition', SCHEDULER,
     'if (!task_state_owned(task)) kpanic("SCHED: task transition without state lock");',
     '(void)task;', 'scheduler', ('unlocked-transition',), -signal.SIGABRT,
     'TASK_SCHED_ASSERT unprotected_state_transition_was_accepted'),
    ('partial-try-not-released', STATE,
     'task_state_result_t released = task_state_leave(&pair.guards[0]);',
     'task_state_result_t released = TASK_STATE_OK;', 'state', (), -signal.SIGABRT,
     'TASK_STATE_UNEXPECTED_PANIC LOCK: dependency validation failed error=13 from=0 to=0'),
    ('functional-ownership-unchecked', STATE,
     'spinlock_owned(&guard->task->state_lock) &&',
     'true &&', 'state', (), 1, 'TASK_STATE_ASSERT guard_requires_actual_functional_lock'),
    ('terminal-state-admission', STATE, 'if (task->reap_claimed ||',
     'if (false ||', 'state', (), 1,
     'TASK_STATE_ASSERT no_state_admission_after_terminal_claim'),
]


def sha(path): return hashlib.sha256(Path(path).read_bytes()).hexdigest()
def write(path, value): path.write_text(json.dumps(value, indent=2, sort_keys=True)+'\n')
def no_core(): resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def inputs():
    paths = ['kernel/src/core/rcu.c','scripts/rcu-host-runtime.h','scripts/rcu-host-runtime.c',STATE, SCHEDULER, REGISTRY, GRAPH, SELECTION, ACCOUNTING, FIXTURE, REAPTEST,
             'kernel/src/core/lock_validator.c', 'kernel/src/core/spinlock.c',
             'kernel/src/core/preempt.c', 'scripts/task-state-locks-host.py', *HARNESS.values()]
    paths += [p.relative_to(ROOT).as_posix() for base in ('kernel', 'shared')
              for p in (ROOT/base).rglob('*.h')]
    return {p: sha(ROOT/p) for p in sorted(set(paths))}


def compile_arguments(target, mode, binary, mutation=None, source_root=ROOT):
    argv = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
            '-pthread', '-no-pie', '-ffunction-sections', '-fdata-sections',
            '-iquote', str(Path(source_root)/'kernel/src/core'), *MODES[mode]]
    units = [HARNESS[target]]
    if target == 'graph': units += [GRAPH]
    elif target == 'selection': units += [SELECTION]
    elif target in ('preparation','reap-observer'):
        argv+=['-DHOBBYOS_SELFTEST=1']
        if target=='reap-observer':
            argv+=['-iquote',str(Path(source_root)/'kernel/src/shell/commands')]
    else:
        argv += ['-DHOBBYOS_LOCK_VALIDATOR=1', '-DHOBBYOS_IRQ_LATENCY=1']
        units += [STATE, REGISTRY, 'kernel/src/core/rcu.c', 'scripts/rcu-host-runtime.c', 'kernel/src/core/spinlock.c',
                  'kernel/src/core/preempt.c', GRAPH]
        if target == 'scheduler':
            # This harness has a nonrecursive IRQ restore seam. The state
            # harness exercises the real restore bridge via irq_latency_restore.
            argv += ['-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_PREEMPT_HOST_TEST=1']
            units += [SELECTION, ACCOUNTING]
    if mutation:
        subject, replacement = mutation
        if subject == SCHEDULER:
            argv += ['-DSCHEDULER_IMPLEMENTATION="'+str(replacement)+'"']
        elif subject == FIXTURE:
            argv += ['-DSTATE_FIXTURE_IMPLEMENTATION="'+str(replacement)+'"']
        elif subject == REAPTEST:
            argv += ['-DREAPTEST_IMPLEMENTATION="'+str(replacement)+'"']
        else: units = [str(replacement) if p == subject else p for p in units]
    return argv+units+['-Wl,--gc-sections', '-o', str(binary)]


def population():
    rows = []
    for mode in MODES:
        rows += [(target+'-'+mode, target, mode, (), 0, None, None)
                 for target in ('state', 'graph', 'selection','preparation','reap-observer')]
        rows += [('scheduler-'+scenario+'-'+mode, 'scheduler', mode, (scenario,), 0, None, None)
                 for scenario in SCENARIOS]
        for case, error, source in [('inverse', 9, 1), ('unscoped-try', 9, 1),
                                    ('registry-task', 9, 39), ('identity-order', 8, 40)]:
            rows.append(('state-'+case+'-'+mode, 'state', mode, (case,), -signal.SIGABRT,
                         f'TASK_STATE_LOCK_REJECT case={case} error={error} from={source} to=40', None))
        rows += [('scheduler-'+fault+'-'+mode, 'scheduler', mode, (fault,), -signal.SIGABRT,
                  'TASK_SCHED_PANIC case='+fault+' text='+
                  ('SCHED: task transition without state lock' if fault == 'unlocked-transition'
                   else 'SCHED: invalid switch finish state'), None) for fault in FAULTS]
    rows += [(name+'-'+mode, target, mode, args, status, reason, (path, name+'.c'))
             for name, path, before, after, target, args, status, reason in MUTANTS for mode in MODES]
    return rows


def run(directory):
    directory = Path(directory).resolve(); directory.mkdir(parents=True, exist_ok=False)
    original = inputs(); write(directory/'inputs.json', original)
    for path in original:
        copy = directory/'source'/path; copy.parent.mkdir(parents=True, exist_ok=True)
        copy.write_bytes((ROOT/path).read_bytes())
    commands = []; executions = []
    def command(name, argv, expected=0, reason=None):
        try:
            result = subprocess.run(argv, cwd=ROOT, capture_output=True, timeout=120, preexec_fn=no_core)
            status, stdout, stderr = result.returncode, result.stdout, result.stderr
        except subprocess.TimeoutExpired as error:
            status, stdout, stderr = 'HOST_TIMEOUT', error.stdout or b'', error.stderr or b''
        for kind, data in [('stdout', stdout), ('stderr', stderr)]:
            (directory/(name+'.'+kind)).write_bytes(data)
        row = {'name': name, 'argv': argv, 'exit': status,
               **{kind+'_sha256': sha(directory/(name+'.'+kind)) for kind in ('stdout', 'stderr')}}
        commands.append(row); write(directory/'commands.json', commands)
        if status != expected or (reason and reason.encode() not in stderr):
            raise ValueError('TASK_STATE_HOST_COMMAND: '+name+': '+str(status)+' '+stderr.decode(errors='replace')[-1800:])
        return stdout.decode()
    try:
        for name, path, before, after, target, args, status, reason in MUTANTS:
            source = (ROOT/path).read_text()
            if source.count(before) != 1: raise ValueError('TASK_STATE_MUTANT_ANCHOR: '+name)
            (directory/(name+'.c')).write_text(source.replace(before, after, 1))
        for name, target, mode, args, status, reason, mutation in population():
            binary = directory/name
            local_mutation = (mutation[0], directory/mutation[1]) if mutation else None
            command(name+'-compile', compile_arguments(target, mode, binary, local_mutation))
            output = command(name+'-execute', [str(binary), *args], status, reason)
            marker = MARKERS[target]+(' case='+args[0]+' guest_boots=0' if target == 'scheduler' else '')
            if not reason and marker not in output: raise ValueError('TASK_STATE_HOST_MARKER: '+name+': '+output)
            executions.append({'name': name, 'target': target, 'mode': mode, 'arguments': list(args),
                               'assertion': reason, 'binary_sha256': sha(binary)})
        if inputs() != original: raise ValueError('TASK_STATE_HOST_INPUT_CHANGED')
        result = {'schema': 1, 'status': 'PASS_ACTUAL_C', 'source_root': str(ROOT),
                  'inputs': original, 'executions': executions, 'guest_boots': 0}
    except BaseException as error:
        write(directory/'result.json', {'schema': 1, 'status': 'FAIL', 'source_root': str(ROOT),
                                       'inputs': original, 'executions': executions,
                                       'reason': str(error), 'guest_boots': 0})
        raise
    write(directory/'result.json', result)
    return result


def verify(directory):
    directory = Path(directory).resolve(); record = json.loads((directory/'result.json').read_text())
    if record['inputs'] != inputs(): raise ValueError('TASK_STATE_HOST_SOURCE')
    for path, digest in record['inputs'].items():
        if sha(directory/'source'/path) != digest: raise ValueError('TASK_STATE_HOST_SOURCE_BYTES: '+path)
    expected = population()
    for name, path, before, after, target, args, status, reason in MUTANTS:
        source = (ROOT/path).read_text()
        if source.count(before) != 1 or (directory/(name+'.c')).read_text() != source.replace(before, after, 1):
            raise ValueError('TASK_STATE_HOST_MUTANT: '+name)
    commands = json.loads((directory/'commands.json').read_text()); lookup = {c['name']: c for c in commands}
    if len(record['executions']) != len(expected) or len(lookup) != len(commands) or set(lookup) != {
            name+suffix for name, *_ in expected for suffix in ('-compile', '-execute')}:
        raise ValueError('TASK_STATE_HOST_POPULATION')
    for row, (name, target, mode, args, status, reason, mutation) in zip(record['executions'], expected):
        if (row['name'], row['target'], row['mode'], tuple(row['arguments']), row['assertion']) != (name, target, mode, args, reason):
            raise ValueError('TASK_STATE_HOST_ORACLE: '+name)
        compiled, executed = lookup[name+'-compile'], lookup[name+'-execute']
        binary = Path(compiled['argv'][-1]); origin = binary.parent
        local_mutation = (mutation[0], origin/mutation[1]) if mutation else None
        if compiled['argv'] != compile_arguments(target, mode, binary, local_mutation, record['source_root']) or compiled['exit'] != 0:
            raise ValueError('TASK_STATE_HOST_BUILD: '+name)
        if executed['argv'] != [str(binary), *args] or executed['exit'] != status:
            raise ValueError('TASK_STATE_HOST_TERMINAL: '+name)
        if sha(directory/name) != row['binary_sha256']: raise ValueError('TASK_STATE_HOST_BINARY: '+name)
        for command in (compiled, executed):
            for kind in ('stdout', 'stderr'):
                if sha(directory/(command['name']+'.'+kind)) != command[kind+'_sha256']:
                    raise ValueError('TASK_STATE_HOST_RAW: '+name)
        stdout = (directory/(name+'-execute.stdout')).read_text()
        stderr = (directory/(name+'-execute.stderr')).read_text()
        marker = MARKERS[target]+(' case='+args[0]+' guest_boots=0' if target == 'scheduler' else '')
        if (reason and reason not in stderr) or (not reason and marker not in stdout):
            raise ValueError('TASK_STATE_HOST_PREDICATE: '+name)
    return {'status': 'PASS', 'c_positive_executions': sum(row[4]==0 for row in expected),
            'terminal_negatives': sum(row[4]!=0 and row[6] is None for row in expected),
            'mutant_executions': sum(row[6] is not None for row in expected), 'guest_boots': 0}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', type=Path, required=True)
    arguments = parser.parse_args()
    if arguments.mode == 'run': run(arguments.evidence)
    print(json.dumps(verify(arguments.evidence), sort_keys=True))
