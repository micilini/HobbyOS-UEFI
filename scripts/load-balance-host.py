#!/usr/bin/env python3
"""Actual affinity, placement and periodic balancing through the inherited hosted runner."""
import argparse
import json
from pathlib import Path
import signal

import per_cpu_evidence as V

SCENARIOS = ('empty','tail','beyond','offline','boot','singleton','subset','topology','nearest',
             'restricted','cache','package','last','fallback','refused','redirect','prohibited','rates',
             'periodic','busy-task','busy-queue','busy-coord','busy-registry','stale','membership','delivery',
             'donor-only','transient-local','permanent-local','watch-reuse')

def producer():
    native = V.module('per-cpu-runqueue-host').producer('integration')
    old_inputs = native.inputs
    native.HARNESS['scheduler'] = 'scripts/load-balance-host.c'
    native.MARKERS['scheduler'] = 'LOAD_BALANCE_HOST PASS'
    scheduler = native.SCHEDULER
    balance = 'kernel/src/core/scheduler_balance.h'
    placement = 'kernel/src/core/scheduler_placement.h'
    affinity = 'kernel/src/core/task_affinity.h'
    queue = 'kernel/src/core/scheduler_runqueue.c'
    mutations = [
        ('reuse-wake-counters',scheduler,
         'trace->wake[index-1]=(balance_wake_t){.owner=owner};',
         'trace->wake[index-1].owner=owner;', 'watch-reuse',
         'new_wake_observation_has_no_prior_counters'),
        ('misattribute-receiver',scheduler,'g_balance_trace.busy_slot=source;',
         'g_balance_trace.busy_slot=g_balance_trace.donor;', 'transient-local','receiver_refusal_budget'),
        ('stop-before-donor',scheduler,'++trace->local_busy;',
         '++trace->local_busy; break;', 'transient-local','first_busy_donor_required'),
        ('exceed-sample-budget',scheduler,'i<REFUSAL_SAMPLE_LIMIT;',
         'i<=REFUSAL_SAMPLE_LIMIT;', 'permanent-local','receiver_refusal_budget'),
        ('erase-local-debt',scheduler,'trace->after_due=state->due;',
         'state->due=0; trace->after_due=state->due;', 'transient-local','preserve_refusal_state'),
        ('accept-local-only',scheduler,'trace->before_due=state->due;\n        ok=false;',
         'trace->before_due=state->due;\n        ok=true;', 'permanent-local','receiver_busy_is_not_donor'),
        ('publish-after-redirect',scheduler,
         ' || task->wake_intent.destination_slot!=destination) return false;',
         ') return false;', 'redirect','reject_changed_destination_before_insertion'),
        ('skip-periodic-observation',scheduler,
         'if (!scheduler_try_observe_selection(current,head) || !scheduler_coordination_trylock())',
         'if (!scheduler_coordination_trylock())',
         'busy-registry','periodic_registry_refuses_before_mutation'),
        ('repeat-current-observation',scheduler,
         'if (!scheduler_try_observe_selection(current,head) || !scheduler_coordination_trylock())',
         'if (!scheduler_try_observe_selection(current,current) || !scheduler_coordination_trylock())',
         'busy-registry','periodic_saves_both_rows'),
        ('skip-copy', scheduler, '    t->affinity = policy;', '    (void)policy;',
         'subset', 'copied_mask_and_first_membership'),
        ('ignore-ready', scheduler, 'scheduler_cpu_irq_preemption_enabled(slot) && irq_bootstrap_cpu_irq_ready(slot);',
         'scheduler_cpu_irq_preemption_enabled(slot);', 'boot','handoff_precedes_release'),
        ('freeze-admission', scheduler, '    t->affinity = policy;',
         '    t->affinity = policy; t->affinity.restricted=true;task_mask_add(&t->affinity.allowed,0);',
         'boot','default_is_not_a_readiness_snapshot'),
        ('relabel-empty', scheduler, 'if (!task_affinity_copy(&policy,options->affinity,g_cpu_count)) return false;',
         'if (!task_affinity_copy(&policy,options->affinity,g_cpu_count)) policy=(task_affinity_t){0};',
         'empty','invalid_before_allocation'),
        ('unrestricted-preview', scheduler,'if (!task_affinity_allows(&task->affinity,target)) continue;',
         'if (false && !task_affinity_allows(&task->affinity,target)) continue;',
         'singleton','ineligible_is_distinct_from_empty'),
        ('first-peer',scheduler,'map->order[distance] : (slot+distance)%g_cpu_count;',
         '(slot+distance)%g_cpu_count : (slot+distance)%g_cpu_count;',
         'nearest','closer_actual_queue_precedes_distant_fifo'),
        ('wake-bypass',scheduler,'if (i && map->level[slot]==PLACEMENT_DISTANT) break;',
         'if (i) break;', 'cache','permitted_preference_before_publication'),
        ('drop-package',scheduler,'if (i && map->level[slot]==PLACEMENT_DISTANT) break;',
         'if (i && map->level[slot]>=CPU_TOPOLOGY_PACKAGE) break;',
         'package','permitted_preference_before_publication'),
        ('no-service-mask',scheduler,' || g_class_excluded[slot]>=g_interactive_available','',
         'restricted','only_permitted_service'),
        ('local-class-only',scheduler,'if (!idle && next->task_class==TASK_CLASS_NORMAL &&',
         'if (!idle && next->task_class==TASK_CLASS_NORMAL && g_class_excluded[slot]<g_interactive_available &&',
         'restricted','global_demand_survives_ineligible_preview'),
        ('no-periodic',scheduler,'if (donor==CPU_SLOT_INVALID) {',
         'if (donor==CPU_SLOT_INVALID || state->due) {',
         'periodic','periodic_busy_pull_without_dispatch'),
        ('wrong-generation',scheduler,'from->generation!=expected->generation ||','',
         'stale','changed_generation_no_move'),
        ('reserved-outside',queue,'if (!task_affinity_allows(&task->affinity,target) ||',
         'if (false ||','membership','forbidden_reservation'),
        ('move-outside',queue,'if (!task_affinity_allows(&task->affinity,destination->slot) ||\n        (task->flags',
         'if (false ||\n        (task->flags','membership','forbidden_move'),
        ('implicit-empty',affinity,'if (!value.restricted) return false;','if (!value.restricted) value.restricted=false;',
         'empty','invalid_before_allocation'),
        ('wrong-width',affinity,'if (width < 64u && (bits >> width)) return false;',
         'if (width < 64u && (bits >> width)) bits &= (UINT64_C(1)<<width)-1;', 'tail','reject_high_word_padding'),
        ('reuse-domains',placement,'*map = (scheduler_placement_t){0};','map->count=0;',
         'topology','refusal_discards_old_bits'),
        ('fake-package',placement,'if (map->status[level] != CPU_TOPOLOGY_OK) continue;',
         'if (map->status[level] > CPU_TOPOLOGY_FALLBACK) continue;',
         'topology','synthetic_never_cache_authority'),
        ('raw-total',balance,'return left>right || (left==right && a->load>b->load);',
         'return ag->total>bg->total || (left==right && a->load>b->load);',
         'rates','larger_total_is_not_higher_density'),
        ('oscillate',balance,'donor-recipient>=2u','donor-recipient>=1u',
         'periodic','one_unit_gap_stays_stable'),
        ('fixed-interval',balance,'UINT64_C(4000000)<<level','UINT64_C(4000000)',
         'rates','not_due_before_interval'),
        ('forget-due',balance,'if (result==BALANCE_BUSY || result==BALANCE_STALE) return;',
         'if (result==BALANCE_STALE) return;', 'rates','busy_retains_due'),
    ]
    native.MUTANTS = [(name, source, before, after, 'scheduler', (scenario,),
                       -signal.SIGABRT, 'TASK_SCHED_ASSERT ' + oracle)
                      for name,source,before,after,scenario,oracle in mutations]
    base_compile=native.compile_arguments

    def compile_arguments(target, mode, binary, mutation=None, source_root=native.ROOT):
        args=base_compile(target,mode,binary,mutation,source_root)
        if mutation and mutation[0] in (affinity,placement,balance):
            args[1:1]=['-include',str(mutation[1])]
        return args
    native.compile_arguments=compile_arguments

    def inputs():
        files = old_inputs()
        for path in (native.HARNESS['scheduler'], 'scripts/load-balance-host.py',
                     'scripts/idle-pull-host.c', 'scripts/per-cpu-runqueue-scheduler-host.c', 'kernel/src/core/reschedule_ipi.c'):
            files[path] = native.sha(native.ROOT / path)
        return dict(sorted(files.items()))

    def population():
        rows = []
        for mode in native.MODES:
            rows.extend((case+'-'+mode, 'scheduler', mode, (case,), 0, None, None)
                        for case in SCENARIOS)
            rows.extend((name+'-'+mode, target, mode, args, status, predicate, (path, name+'.c'))
                        for name, path, _, _, target, args, status, predicate in native.MUTANTS)
        return rows

    native.inputs = inputs
    native.population = population
    return native


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', required=True, type=Path)
    args = parser.parse_args()
    test = producer()
    if args.mode == 'run':
        test.run(args.evidence)
    print(json.dumps(test.verify(args.evidence), sort_keys=True))
