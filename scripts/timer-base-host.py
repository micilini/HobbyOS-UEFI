#!/usr/bin/env python3
"""Actual owner, clockevent, callback and retirement transactions."""
import argparse
import json
from pathlib import Path
import signal
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'scripts'))
import per_cpu_evidence as V

CORE = 'kernel/src/core/timers.c'
DRIVER = 'kernel/src/drivers/timer.c'
USB = 'kernel/src/drivers/usb/xhci/'
CASES = ('membership', 'limits', 'stale_address', 'deadlines', 'budget', 'reentry',
         'reference', 'removers', 'independent', 'simultaneous', 'usb_race', 'clockevent', 'up')
UNITS = ['scripts/timer-base-host.c', 'kernel/src/core/spinlock.c', 'kernel/src/core/preempt.c',
         USB+'usb_ownership.c', 'kernel/src/core/rcu.c']


def producer():
    native = V.module('task-state-locks-host')
    lifetime = V.module('task-lifecycle-host').producer()
    native.MARKERS.update({'timer-base': 'TIMER_BASE_HOST PASS guest_boots=0',
                           'timer-lifetime': 'TIMER_LIFETIME PASS pins=3 released=3 retirement=1 guest_boots=0'})

    def edit(name, case, assertion, before, after, path=CORE):
        return (name, path, before, after, 'timer-base', (case,), -signal.SIGABRT,
                'TIMER_ASSERT '+assertion)

    native.MUTANTS = [
        ('ignore-linked-claims', CORE, 'return !out->claimed_now && !out->dispatching_now;',
         'return !out->dispatching_now;', 'timer-lifetime', ('retirement',), -signal.SIGABRT,
         'TIMER_ASSERT linked_claim_not_drained'),
        ('ignore-active-dispatch', CORE, 'return !out->claimed_now && !out->dispatching_now;',
         'return !out->claimed_now;', 'timer-lifetime', ('retirement',), -signal.SIGABRT,
         'TIMER_ASSERT active_dispatch_not_drained'),
        edit('borrow-bsp', 'membership', 'immutable_owner',
             'timer_base_t *base = timer_current_base();\n    if (!base) {\n        irq_restore(flags);\n        return false;\n    }\n    spin_lock(&base->lock);\n    bool ok = timer_assign_locked',
             'timer_base_t *base = timer_current_base();\n    if (!base) {\n        irq_restore(flags);\n        return false;\n    }\n    base = timer_base_for(smp_bsp_cpu_slot());\n    spin_lock(&base->lock);\n    bool ok = timer_assign_locked'),
        edit('ignore-ready', 'membership', 'no_partial_callback',
             'slot >= HOBBYOS_MAX_CPUS || !irq_bootstrap_cpu_irq_ready(slot)',
             'slot >= HOBBYOS_MAX_CPUS'),
        edit('wrong-physical', 'membership', 'no_partial_callback',
             'timer_base_t *base = timer_base_for(slot);\n    if (!base || cpu_local_remote(slot)->apic_id != lapic_get_id()) return NULL;',
             'timer_base_t *base = timer_base_for(slot);\n    if (!base) return NULL;'),
        edit('foreign-parameter', 'membership', 'foreign_poll',
             'if (!base || slot != base->slot)', 'if (!base || slot == CPU_SLOT_INVALID)'),
        edit('time-wrap', 'limits', 'no_partial_callback',
             'delay_ms > UINT64_MAX - now ||', ''),
        edit('identifier-wrap', 'limits', 'no_partial_callback',
             '!base->next_id || base->next_id > TIMER_SERIAL_MAX ||', '!base->next_id ||'),
        edit('generation-wrap', 'limits', 'no_partial_callback',
             '!base->next_generation || base->next_generation > TIMER_SERIAL_MAX', '!base->next_generation'),
        edit('reuse-id', 'stale_address', 'stale_generation',
             'a.id == b.id && a.generation == b.generation', 'a.id == b.id'),
        edit('reverse-ties', 'deadlines', 'stable_tie',
             'if (next->deadline_ms > node->deadline_ms)', 'if (next->deadline_ms >= node->deadline_ms)'),
        edit('unbounded-claim', 'budget', 'bounded_claims',
             'count < TIMER_CLAIM_BUDGET;', 'count <= TIMER_CLAIM_BUDGET;'),
        edit('newest-first', 'budget', 'old_claim_precedes_arrivals',
             'list_add_tail(&node->node, &base->claimed);', '''if (__atomic_load_n(&base->stats.dispatched, __ATOMIC_RELAXED))
            list_add(&node->node, &base->claimed);
        else list_add_tail(&node->node, &base->claimed);'''),
        edit('hide-dispatch', 'simultaneous', 'remote_inflight',
             'timer_claimed_locked(base, handle) || timer_dispatch_locked(base, handle);',
             'timer_claimed_locked(base, handle) != NULL;'),
        edit('wrong-dispatch-generation', 'simultaneous', 'inflight_generation',
             'base->dispatch.generation == handle.generation;', 'base->dispatch.generation != 0;'),
        edit('two-winners', 'removers', 'unique_winner',
             'return owned ? TIMER_CANCEL_ALREADY_CLAIMED : TIMER_CANCEL_NOT_FOUND;',
             'return owned ? TIMER_CANCEL_ALREADY_CLAIMED : TIMER_CANCELLED;'),
        edit('omit-cancel-pin', 'removers', 'one_cancel_release',
             'if (found->kind == TIMER_KIND_TASK_WAKE)\n            timer_release_task_ref_or_panic(base, found);',
             '(void)found;'),
        edit('false-busy-progress', 'independent', 'busy_retains_due',
             'if (!spin_trylock(&base->lock)) return TIMER_POLL_BUSY;',
             'if (!spin_trylock(&base->lock)) return TIMER_POLL_COMPLETE;'),
        edit('wake-under-lock', 'reference', 'unlocked_pinned_wake',
             'scheduler_wake_status_t wake = scheduler_wake_task_by_identity(',
             'spin_lock(&base->lock);\n        scheduler_wake_status_t wake = scheduler_wake_task_by_identity('),
        edit('callback-under-lock', 'reentry', 'reentry_unlocked',
             'dispatch->callback(dispatch->ctx);', 'spin_lock(&base->lock);\n        dispatch->callback(dispatch->ctx);'),
        edit('drop-stale-release', 'reference', 'stale_releases',
             'timer_release_task_ref_or_panic(base, dispatch);',
             'if (wake == SCHED_WAKE_WON) timer_release_task_ref_or_panic(base, dispatch);'),
        edit('missing-tick-ack', 'clockevent', 'rcu_tick_owner',
             '    rcu_quiescent();', '    /* missing local ACK */', DRIVER),
        edit('skip-ap', 'clockevent', 'local_without_global',
             'if (!irq_bootstrap_cpu_irq_ready(slot)) return;',
             'if (!irq_bootstrap_cpu_irq_ready(slot) || slot != g_clockevent.bsp_slot) return;', DRIVER),
        edit('foreign-global', 'clockevent', 'local_without_global',
             'if (slot == g_clockevent.bsp_slot)\n        timer_global_tick(',
             'if (slot != CPU_SLOT_INVALID)\n        timer_global_tick(', DRIVER),
        edit('active-hpet', 'clockevent', 'hpet_guard',
             '!hpet_timer0_is_quiescent() ||', '', DRIVER),
        edit('ignore-regression', 'clockevent', 'clock_regression',
             'if (!now_ns || now_ns < previous)', 'if (!now_ns && now_ns < previous)', DRIVER),
    ]

    def inputs():
        files = lifetime.inputs()
        for path in [*UNITS, CORE, DRIVER, USB+'usb_hotplug.c', 'scripts/timer-base-host.py',
                     'scripts/per-cpu-host-boundary.c', 'scripts/timer-lifetime-host.c']:
            files[path] = native.sha(ROOT/path)
        return dict(sorted(files.items()))

    def compile_arguments(target, mode, binary, mutation=None, source_root=ROOT):
        if target == 'timer-lifetime':
            args = lifetime.compile_arguments('scheduler', mode, binary, mutation, source_root)
            args[args.index('scripts/task-lifecycle-host.c')] = 'scripts/timer-lifetime-host.c'
            args.insert(args.index('-Wl,--gc-sections'), '-Wl,--wrap=scheduler_task_timer_ref_release_by_identity')
            return args
        assert target == 'timer-base'
        flags = []
        if mutation:
            unit = {CORE: 'TIMER_CORE', DRIVER: 'TIMER_DRIVER'}[mutation[0]]
            flags = [f'-D{unit}="{mutation[1]}"']
        return ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-pthread', '-no-pie',
                '-ffunction-sections', '-fdata-sections', '-DHOBBYOS_PREEMPT_HOST_TEST=1',
                '-iquote', str(Path(source_root)/'kernel/src/core'),
                '-iquote', str(Path(source_root)/'kernel/src/drivers'), *native.MODES[mode], *flags,
                *UNITS, '-Wl,--gc-sections', '-o', str(binary)]

    def population():
        rows = []
        for mode in native.MODES:
            rows += [(name+'-'+mode, 'timer-base', mode, (name,), 0, None, None) for name in CASES]
            rows.append(('retirement-'+mode, 'timer-lifetime', mode, ('retirement',), 0, None, None))
            rows += [(name+'-'+mode, target, mode, args, status, assertion, (path, name+'.c'))
                     for name, path, _, _, target, args, status, assertion in native.MUTANTS]
        return rows

    native.inputs = inputs
    native.compile_arguments = compile_arguments
    native.population = population
    verify_native = native.verify

    def verify(directory):
        result = verify_native(directory)
        record = json.loads((directory/'result.json').read_bytes())
        if record['status'] != 'PASS_ACTUAL_C' or record['guest_boots'] != 0:
            raise ValueError('TIMER_HOST_STATUS')
        for name, target, _, args, status, reason, _ in population():
            stdout = (directory/(name+'-execute.stdout')).read_text()
            stderr = (directory/(name+'-execute.stderr')).read_text()
            if status:
                if stderr != reason+'\n' or stdout:
                    raise ValueError('TIMER_HOST_EXACT_REJECTION_'+name)
            elif stderr or (target == 'timer-base' and ' case='+args[0]+' ' not in stdout):
                raise ValueError('TIMER_HOST_EXACT_CASE_'+name)
        return result

    native.verify = verify
    return native


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run', 'verify'))
    parser.add_argument('--evidence', required=True, type=Path)
    args = parser.parse_args()
    runner = producer()
    if args.mode == 'run':
        runner.run(args.evidence)
    print(json.dumps(runner.verify(args.evidence), sort_keys=True))
