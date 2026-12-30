#!/usr/bin/env python3
"""Actual wake, notification and scheduler interleavings with privileged seams."""
import argparse
import json
from pathlib import Path
import signal

import per_cpu_evidence as V


SCENARIOS = ('coalesce', 'rearm', 'defer', 'during-decision', 'admission', 'failure', 'timer-guard', 'preparation', 'background')
MAILBOX = 'kernel/src/core/reschedule_ipi.c'
TIMER_FIXTURE = 'kernel/src/core/reschedule_ipi_test.c'


def producer():
    native = V.module('per-cpu-runqueue-host').producer('integration')
    old_inputs = native.inputs
    old_compile = native.compile_arguments
    native.HARNESS['scheduler'] = 'scripts/reschedule-ipi-host.c'
    native.MARKERS['scheduler'] = 'RESCHEDULE_IPI_HOST PASS'
    scheduler = native.SCHEDULER
    mutations = [
        ('reuse-poll', TIMER_FIXTURE, 'progress->poll_completions>background.before',
         'progress->poll_completions>=background.before', 'background', 'previous_poll_is_not_a_fresh_boundary'),
        ('early-park', TIMER_FIXTURE, 'row->state==TASK_BLOCKED && !row->on_cpu && row->wait_active',
         'row->state==TASK_BLOCKED && row->wait_active', 'background', 'worker_still_on_cpu_cannot_open_measurement'),
        ('park-after-wake', TIMER_FIXTURE, 'row->wake_reason==TASK_WAKE_NONE && row->wake_intent.stage',
         'row->wake_intent.stage', 'background', 'won_wait_is_not_quiescent'),
        ('send-per-producer', MAILBOX, 'action = RESCHEDULE_COALESCED;', 'action = RESCHEDULE_SEND;',
         'coalesce', 'two_publications_share_one_inflight_ipi'),
        ('receive-without-rearm', MAILBOX,
         '__atomic_exchange_n(&state->outstanding, 0, __ATOMIC_ACQ_REL)',
         '__atomic_load_n(&state->outstanding, __ATOMIC_ACQUIRE)',
         'rearm', 'receiver_consumes_before_sender_completes'),
        ('sender-clears-new-request', MAILBOX, '    return result;',
         '    if (notice.sequence == 1) __atomic_store_n(&state->outstanding, 0, __ATOMIC_RELEASE);\n    return result;',
         'rearm', 'late_sender_cannot_clear_new_generation'),
        ('ignore-interrupted-if', scheduler, '!(interrupted_flags & 512u) || irq_is_enabled()',
         '(void)interrupted_flags, irq_is_enabled()', 'defer', 'masked_interrupted_context_defers'),
        ('consume-refused-decision', scheduler, '        ++cpu->deferred_misses;',
         '        reschedule_ipi_decide(&cpu->notification);\n        ++cpu->deferred_misses;',
         'defer', 'trylock_refusal_retains_generation_and_request'),
        ('lose-deferred-request', scheduler,
         '        ++cpu->deferred_misses;\n        interrupts_request_reschedule();',
         '        ++cpu->deferred_misses;\n        (void)interrupts_consume_reschedule();',
         'defer', 'trylock_refusal_retains_generation_and_request'),
        ('charge-ipi-tick', scheduler, '    if (reschedule_ipi_receive(notification)) g_scheduler_cpus[slot].inbox.due=1;',
         '    ++g_scheduler_cpus[slot].received_ticks;\n    if (reschedule_ipi_receive(notification)) g_scheduler_cpus[slot].inbox.due=1;',
         'coalesce', 'ipi_cannot_charge_tick'),
        ('forget-partial-boot', scheduler, '!irq_bootstrap_cpu_irq_ready(destination))',
         'false)', 'admission', 'partial_boot_preserves_ready_without_ipi'),
        ('retry-ambiguous-send', MAILBOX, 'if (result == LAPIC_DELIVERY_PRE_TIMEOUT) {',
         'if (result == LAPIC_DELIVERY_PRE_TIMEOUT || result == LAPIC_DELIVERY_INDETERMINATE) {',
         'failure', 'ambiguous_delivery_retains_work_and_is_not_reissued'),
        ('ignore-running-normal', scheduler,
         '    remote_wake_publish(&cpu->inbox,g_wake_cells,intent);',
         '    remote_wake_publish(&cpu->inbox,g_wake_cells,intent);\n'
         '    if (__atomic_load_n(&cpu->notification.published,__ATOMIC_ACQUIRE) &&\n'
         '        !__atomic_load_n(&cpu->resident_interactive,__ATOMIC_ACQUIRE)) return (reschedule_notice_t){0};',
         'during-decision', 'decision_cannot_erase_racing_publication'),
        ('mask-global-clockevent', TIMER_FIXTURE, 'probe.target == smp_bsp_cpu_slot() || probe.timer_armed',
         'probe.timer_armed', 'timer-guard', 'bsp_clockevent_is_excluded'),
        ('skip-pending-timer-drain', TIMER_FIXTURE, 'if (lapic_read(TIMER_IRR) &',
         'if (false && lapic_read(TIMER_IRR) &', 'timer-guard', 'already_pending_timer_drains_before_admission'),
        ('lose-restoration-receipt', TIMER_FIXTURE, '    ++probe.restores;', '    (void)probe.restores;',
         'timer-guard', 'timer_restoration_balances_and_disarms'),
        ('ignore-rescue', TIMER_FIXTURE, 'if (__atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE) &&',
         'if (false && __atomic_load_n(&probe.cancel, __ATOMIC_ACQUIRE) &&',
         'timer-guard', 'cancelled_remote_delivery_restores_timer_once'),
        ('arm-before-producer-allocation', TIMER_FIXTURE, '    options.name = "ipi-producer";',
         '    __atomic_store_n(&probe.active, 1, __ATOMIC_RELEASE);\n    options.name = "ipi-producer";',
         'preparation','both_stack_allocations_precede_hold_admission'),
        ('idle-without-resident-producer', TIMER_FIXTURE,
         '           __atomic_load_n(&probe.producer_ready, __ATOMIC_ACQUIRE) &&',
         '           true &&', 'preparation','target_waits_for_resident_sender_after_allocation'),
        ('bound-interactive-fixture', TIMER_FIXTURE,
         '.name="ipi-subject", .task_class=TASK_CLASS_NORMAL',
         '.name="ipi-subject", .task_class=TASK_CLASS_INTERACTIVE',
         'preparation','fixture_options_pass_actual_creation_admission'),
    ]
    native.MUTANTS = [(name, subject, before, after, 'scheduler', (scenario,),
                       -signal.SIGABRT, 'TASK_SCHED_ASSERT ' + oracle)
                      for name, subject, before, after, scenario, oracle in mutations]

    def inputs():
        files = old_inputs()
        for path in (native.HARNESS['scheduler'], 'scripts/reschedule-ipi-host.py',
                     'scripts/per-cpu-runqueue-scheduler-host.c', MAILBOX, TIMER_FIXTURE):
            files[path] = native.sha(native.ROOT / path)
        return dict(sorted(files.items()))

    def compile_arguments(target, mode, binary, mutation=None, source_root=native.ROOT):
        args = old_compile(target, mode, binary, mutation, source_root)
        if mutation and mutation[0] == MAILBOX:
            args.insert(1, '-DRESCHEDULE_IPI_IMPLEMENTATION="' + str(mutation[1]) + '"')
        if mutation and mutation[0] == TIMER_FIXTURE:
            args.insert(1, '-DRESCHEDULE_TEST_IMPLEMENTATION="' + str(mutation[1]) + '"')
        return args

    def population():
        rows = []
        for mode in native.MODES:
            rows.extend((case+'-'+mode, 'scheduler', mode, (case,), 0, None, None)
                        for case in SCENARIOS)
            rows.extend((name+'-'+mode, target, mode, args, status, predicate, (path, name+'.c'))
                        for name, path, _, _, target, args, status, predicate in native.MUTANTS)
        return rows

    native.inputs = inputs
    native.compile_arguments = compile_arguments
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
