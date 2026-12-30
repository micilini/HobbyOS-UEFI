#!/usr/bin/env python3
"""Causal source-oracle controls for distributed scheduler lock admission."""
import argparse
import ast
import copy
import hashlib
import json
from pathlib import Path
import subprocess

import memory_evidence as E
import per_cpu_evidence as V
import runqueue_codegen as oracle
import tlb_current as T


def run(evidence):
    V.module('reschedule-ipi').inherited()
    import concurrency_current
    import runqueue_current
    scheduler = concurrency_current.ordinary_scheduler_source()
    queues = (E.ROOT / 'kernel/src/core/scheduler_runqueue.c').read_text()
    positive = oracle.dispatch_lock_contract(scheduler, queues)
    cases = (
        ('dispatch-forces-blocking', 'scheduler', 'schedule_impl_at',
         'scheduler_select_dispatch(slot,wait_for_lock,', 'scheduler_select_dispatch(slot,true,', 'DISPATCH_LOCK_MODE'),
        ('dispatch-coordination-inverted', 'scheduler', 'schedule_impl_at',
         'if (wait_for_lock) scheduler_coordination_lock();', 'if (!wait_for_lock) scheduler_coordination_lock();', 'DISPATCH_LOCK_MODE'),
        ('selected-queue-forces-blocking', 'scheduler', 'scheduler_select_dispatch',
         '(scheduler_selection_rank_t)rank,blocking,out)', '(scheduler_selection_rank_t)rank,true,out)', 'SELECTION_LOCK_MODE'),
        ('idle-queue-forces-blocking', 'scheduler', 'scheduler_select_dispatch',
         'SCHED_SELECT_IDLE,blocking,out)', 'SCHED_SELECT_IDLE,true,out)', 'SELECTION_LOCK_MODE'),
        ('preview-coordination-restored', 'scheduler', 'scheduler_select_dispatch',
         'for (uint32_t rank=0;rank<(interactive_only?1u:2u);++rank) {',
         'scheduler_coordination_lock(); scheduler_coordination_unlock();\n    for (uint32_t rank=0;rank<(interactive_only?1u:2u);++rank) {', 'SELECTION_LOCK_MODE'),
        ('interactive-preview-skipped', 'scheduler', 'scheduler_select_dispatch',
         'for (uint32_t rank=0;rank<(interactive_only?1u:2u);++rank) {',
         'for (uint32_t rank=1;rank<(interactive_only?1u:2u);++rank) {', 'SELECTION_LOCK_MODE'),
        ('empty-hint-aborts-next-class', 'scheduler', 'scheduler_select_dispatch',
         'if (!available) continue;', 'if (!available) return false;', 'SELECTION_LOCK_MODE'),
        ('queue-probe-forces-blocking', 'scheduler', 'scheduler_probe_queue',
         '!blocking,&selected.queues)', 'false,&selected.queues)', 'PROBE_LOCK_MODE'),
        ('task-probe-forces-blocking', 'scheduler', 'scheduler_probe_queue',
         'state_result==TASK_STATE_BUSY && !blocking', 'false', 'PROBE_LOCK_MODE'),
        ('voluntary-try-skipped', 'scheduler', 'scheduler_probe_queue',
         'task_state_result_t state_result=scheduler_runqueue_try_tasks(',
         'task_state_result_t state_result=blocking?TASK_STATE_BUSY:scheduler_runqueue_try_tasks(', 'PROBE_LOCK_MODE'),
        ('state-error-validation-skipped', 'scheduler', 'scheduler_probe_queue',
         'if (state_result!=TASK_STATE_BUSY) scheduler_state_require(state_result);',
         'if (state_result!=TASK_STATE_BUSY) (void)state_result;', 'PROBE_LOCK_MODE'),
        ('failed-irq-try-loses-request', 'scheduler', 'scheduler_probe_queue',
         'scheduler_dispatch_abort(&selected);out->outcome=PROBE_BUSY;out->busy=1;return false;',
         'scheduler_dispatch_abort(&selected);out->outcome=PROBE_BUSY;out->busy=0;return false;', 'PROBE_LOCK_MODE'),
        ('failed-task-try-loses-outcome', 'scheduler', 'scheduler_probe_queue',
         'scheduler_dispatch_abort(&selected);out->outcome=PROBE_BUSY;',
         'scheduler_dispatch_abort(&selected);', 'PROBE_LOCK_MODE'),
        ('selection-ignores-affinity', 'scheduler', 'scheduler_probe_queue',
         '!task_affinity_allows(&next->affinity,slot) || ', '', 'PROBE_LOCK_MODE'),
        ('selection-ignores-local-admission', 'scheduler', 'scheduler_probe_queue',
         ' || !scheduler_local_admission(slot)', '', 'PROBE_LOCK_MODE'),
        ('selection-waits-on-registry', 'scheduler', 'scheduler_try_observe_selection',
         'task_registry_try_enter(&registry)', 'task_registry_enter(&registry)', 'SELECTION_PREIMAGE'),
        ('selection-loses-registry-refusal', 'scheduler', 'scheduler_try_observe_selection',
         'if (acquired==TASK_REGISTRY_BUSY) return false;', 'if (acquired==TASK_REGISTRY_BUSY) return true;',
         'SELECTION_PREIMAGE'),
        ('selection-skips-incoming-row', 'scheduler', 'scheduler_try_observe_selection',
         'if (status==TASK_OBSERVE_OK && next!=prev)', 'if (false)', 'SELECTION_PREIMAGE'),
        ('first-queue-forces-blocking', 'queues', 'scheduler_runqueue_pair_enter',
         'scheduler_runqueue_enter(a, try_only,', 'scheduler_runqueue_enter(a, false,', 'PAIR_LOCK_MODE'),
        ('second-queue-forces-blocking', 'queues', 'scheduler_runqueue_pair_enter',
         'scheduler_runqueue_enter(b, try_only,', 'scheduler_runqueue_enter(b, false,', 'PAIR_LOCK_MODE'),
        ('queue-primitive-inverted', 'queues', 'scheduler_runqueue_enter',
         'if (try_only) {', 'if (!try_only) {', 'PRIMITIVE_LOCK_MODE'),
        ('task-pair-forces-blocking', 'queues', 'scheduler_runqueue_try_tasks',
         'task_state_pair_enter(outgoing, incoming, true, out)', 'task_state_pair_enter(outgoing, incoming, false, out)', 'TASK_TRY_MODE'),
        ('coordination-try-blocks', 'scheduler', 'scheduler_coordination_trylock',
         'if (!spin_trylock(&g_scheduler_lock)) return false;', 'spin_lock(&g_scheduler_lock);', 'COORDINATION_TRY_MODE'),
    )
    rejected = []
    for name, source, function, before, after, reason in cases:
        text = scheduler if source == 'scheduler' else queues
        body = T.functions(text)[function]
        E.require(body.count(before) == 1, 'DISPATCH_CONTROL_ANCHOR: ' + name)
        changed = text.replace(body, body.replace(before, after, 1), 1)
        try:
            oracle.dispatch_lock_contract(changed if source == 'scheduler' else scheduler,
                                          changed if source == 'queues' else queues)
        except ValueError as error:
            E.require(str(error) == 'RUNQUEUE_' + reason, 'DISPATCH_CONTROL_UNRELATED_REJECTION: ' + name)
            rejected.append(dict(name=name, reason=str(error), source_sha256=hashlib.sha256(changed.encode()).hexdigest()))
        else:
            raise ValueError('DISPATCH_CONTROL_ACCEPTED: ' + name)

    state=(E.ROOT/'kernel/src/core/task_state.c').read_text()
    physical=oracle.transfer_identity_contract(scheduler,state)
    physical_cases=(
        ('departure-read-cached','state','uint32_t apic = lapic_get_id();',
         'uint32_t apic = cpu_local_apic_raw();','DEPARTURE_OBSERVATION'),
        ('departure-if-unchecked','state','previous_sequence == UINT64_MAX || irq_is_enabled() || preempt_count() ||',
         'previous_sequence == UINT64_MAX || preempt_count() ||','DEPARTURE_OBSERVATION'),
        ('departure-caller-sequence-ignored','scheduler',
         'departure->previous_sequence!=handoff->sequence','false','DEPARTURE_REVALIDATION'),
        ('departure-token-sequence-ignored','state','sequence != witness->previous_sequence + 1u',
         'false','DEPARTURE_CONSUMPTION'),
        ('departure-token-not-consumed','state','witness->active = 0;',
         'witness->active = 1;','DEPARTURE_CONSUMPTION'),
        ('departure-slot-ignored','state','witness->slot != pair->slot',
         'false','DEPARTURE_CONSUMPTION'),
        ('arrival-read-cached','state','pair->apic != lapic_get_id()',
         'pair->apic != cpu_local_apic_raw()','PHYSICAL_WITNESS_BOUNDARY'),
        ('transfer-references-unchecked','state','preempt_count() == pair->count + 1u',
         'true','EXACT_TASK_TRANSFER'),
    )
    for name,subject,before,after,reason in physical_cases:
        text=scheduler if subject=='scheduler' else state
        E.require(text.count(before)==1,'PHYSICAL_CONTROL_ANCHOR: '+name)
        changed=text.replace(before,after,1)
        try:
            oracle.transfer_identity_contract(changed if subject=='scheduler' else scheduler,
                                              changed if subject=='state' else state)
        except ValueError as error:
            E.require(str(error)=='RUNQUEUE_'+reason,'PHYSICAL_CONTROL_UNRELATED_REJECTION: '+name)
            rejected.append(dict(name=name,reason=str(error),source_sha256=hashlib.sha256(changed.encode()).hexdigest()))
        else:
            raise ValueError('PHYSICAL_CONTROL_ACCEPTED: '+name)

    name = 'scripts/test-timer-clockevent.sh'
    original = subprocess.check_output(['git', 'show', runqueue_current.BASE + ':' + name], cwd=E.ROOT, text=True)
    current = (E.ROOT / name).read_text()
    anchor = 'python3 - <<\'PY\'\nimport pathlib\nimport re\n\ntext = pathlib.Path("kernel/src/core/scheduler.c")'
    def python_body(shell):
        E.require(shell.count(anchor) == 1, 'DISPATCH_LEGACY_SOURCE_BOUNDARY')
        return shell[shell.index(anchor) + len("python3 - <<'PY'\n"):].split('\nPY\n', 1)[0]
    old = ast.parse(python_body(original))
    new = ast.parse(python_body(current))
    projected = copy.deepcopy(new)
    index = next(i for i, node in enumerate(projected.body)
                 if isinstance(node, ast.Import) and [a.name for a in node.names] == ['runqueue_current'])
    branch = projected.body[index + 1]
    E.require(isinstance(branch, ast.If) and ast.unparse(branch.test) == 'runqueue_current.enabled()',
              'DISPATCH_LEGACY_BRANCH')
    projected.body[index:index + 2] = branch.orelse
    E.require(ast.dump(projected) == ast.dump(old), 'DISPATCH_LEGACY_PREDICATES_CHANGED')
    result = dict(schema=1, status='PASS', positive=positive, physical_identity=physical, negative_controls=rejected,
                  legacy_predicates='UNCHANGED', compiler_view_sha256=hashlib.sha256(scheduler.encode()).hexdigest(),
                  current_gate_sha256=E.sha(E.ROOT / name),
                  build_input_sha256=E.identity(E.manifest()), harness_sha256=E.identity(E.manifest(harness=True)),
                  new_guest_boots=0, authority='Source-oracle controls; not compiled mutant execution or guest credit.')
    evidence.mkdir(parents=True, exist_ok=False)
    E.write(evidence / 'result.json', result)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', type=Path, required=True)
    print(json.dumps(run(parser.parse_args().evidence)))
