"""Validate the IRQ service split and the ordered claim boundary, including bad edits."""
import json
from pathlib import Path
import re

import memory_evidence as E

IRQ = 'kernel/src/core/interrupts.c'
DRIVER = 'kernel/src/drivers/timer.c'
CORE = 'kernel/src/core/timers.c'
HEADER = 'kernel/src/core/timers.h'


def require(ok, name):
    E.require(ok, 'TIMER_SOURCE_'+name)


def function(source, name):
    matches = re.findall(r'\b'+name+r'\([^;{}]*\)\s*\{(.*?)\n\}', source, re.S)
    require(len(matches) == 1, name)
    return matches[0]


def sequence(text, reason, *tokens):
    positions = [text.find(t) for t in tokens]
    require(all(text.count(t) == 1 for t in tokens) and positions == sorted(positions), reason)


def validate(files):
    irq = function(files[IRQ], 'irq_lapic_timer_handler_inner')
    sequence(irq, 'QUALIFIED_SAMPLE', 'uint64_t now_ns = clock_monotonic_ns();',
             'lapic_timer_record_irq_at(now_ns);',
             '(void)cpu_local_current_slot(&slot);\n    timer_clockevent_on_lapic_tick(slot, now_ns);',
             'interrupts_request_reschedule();')
    require(irq.rfind('lapic_eoi();') > irq.index('interrupts_request_reschedule();') and
            'smp_bsp_cpu_slot(' not in irq and files[IRQ].count('timer_clockevent_on_lapic_tick(') == 1,
            'INTERRUPT')
    driver = files[DRIVER]
    tick = function(driver, 'timer_clockevent_on_lapic_tick')
    sequence(tick, 'LOCAL_GATE', 'if (!timer_clockevent_is_active())',
             'if (irq_is_enabled() || slot >= HOBBYOS_MAX_CPUS ||',
             '!cpu_local_current_slot(&current) || current != slot)',
             'if (!irq_bootstrap_cpu_irq_ready(slot)) return;',
             'if (!now_ns || now_ns < previous)',
             'timer_poll_result_t result = timers_poll_at(slot, now_ns / 1000000u);',
             'if (result == TIMER_POLL_INVALID)', 'if (result == TIMER_POLL_COMPLETE)',
             'if (slot == g_clockevent.bsp_slot)\n        timer_global_tick(slot, now_ns, result == TIMER_POLL_COMPLETE);')
    global_tick = function(driver, 'timer_global_tick')
    sequence(global_tick, 'GLOBAL_GATE', 'if (slot != g_clockevent.bsp_slot) {',
             'return;', '&local->maintenance,', 'if (irq_bootstrap_services_are_ready()) {',
             'timer_run_deferred_at(now_ns / 1000000u);')
    require(driver.count('timer_global_tick(') == driver.count('timer_run_deferred_at(') == 2 and
            driver.count('timers_poll_at(') == 1, 'SINGLE_SERVICE')
    sequence(function(driver, 'timer_clockevent_activate'), 'ACTIVATION',
             '!scheduler_is_started()', 'IRQ_BOOTSTRAP_HPET_CLOCKSOURCE_VERIFIED',
             '!boot.bsp_lapic_probe_passed', '!boot.hpet_clocksource_verified',
             '!boot.hpet_timer0_quiescent', '!hpet_timer0_is_quiescent()',
             'g_clockevent.period_us != 1000u', '__atomic_exchange_n(&g_clockevent.active')
    core = files[CORE]
    poll = function(core, 'timers_poll_at')
    require(files[HEADER].count('#define TIMER_CLAIM_BUDGET 8u\n') == 1, 'BUDGET')
    normal = re.sub(r'#ifdef HOBBYOS_TIMER_NEGATIVE_NEW_DUE_BYPASS\n.*?#endif', '', poll, flags=re.S)
    sequence(normal, 'CLAIM_BOUNDARY', 'timer_base_t *base = timer_current_base();',
             'if (!base || slot != base->slot) return TIMER_POLL_INVALID;',
             'if (!spin_trylock(&base->lock)) return TIMER_POLL_BUSY;',
             'for (unsigned count = 0; count < TIMER_CLAIM_BUDGET; ++count)',
             'list_first_entry(&base->pending, timer_node_t, node);',
             'if (node->deadline_ms > now) break;', 'list_del(&node->node);',
             'node->state = TIMER_NODE_CLAIMED;', 'list_add_tail(&node->node, &base->claimed);',
             'struct list_head *eligible = &base->claimed;',
             'dispatch = list_first_entry(eligible, timer_node_t, node);',
             'list_del(&dispatch->node);', 'base->dispatch.generation = dispatch->handle.generation;',
             '__atomic_store_n(&base->dispatch.id, dispatch->handle.id, __ATOMIC_RELEASE);',
             'spin_unlock(&base->lock);', 'dispatch->callback(dispatch->ctx);',
             'scheduler_wake_task_by_identity(', 'timer_release_task_ref_or_panic(base, dispatch);',
             'kfree(dispatch);', '__atomic_store_n(&base->dispatch.id, 0, __ATOMIC_RELEASE);')
    require('dispatch =' not in normal.split('struct list_head *eligible')[0] and
            'list_for_each' not in normal and 'spin_lock' not in normal and
            normal.count('spin_unlock') == 1, 'CLAIM_SELECTION')


def controls():
    files = {p:(E.ROOT/p).read_text() for p in (IRQ, DRIVER, CORE, HEADER)}
    validate(files)
    edits = [
        (IRQ, 'timer_clockevent_on_lapic_tick(slot, now_ns);',
         'if (slot == smp_bsp_cpu_slot()) timer_clockevent_on_lapic_tick(slot, now_ns);', 'QUALIFIED_SAMPLE'),
        (DRIVER, 'current != slot)', 'current == slot)', 'LOCAL_GATE'),
        (DRIVER, 'if (!irq_bootstrap_cpu_irq_ready(slot)) return;', '', 'LOCAL_GATE'),
        (DRIVER, 'if (slot == g_clockevent.bsp_slot)\n        timer_global_tick(', 'timer_global_tick(', 'LOCAL_GATE'),
        (DRIVER, 'if (slot != g_clockevent.bsp_slot) {', 'if (false) {', 'GLOBAL_GATE'),
        (DRIVER, 'timer_run_deferred_at(now_ns / 1000000u);',
         'timer_run_deferred_at(now_ns / 1000000u);\n        timer_run_deferred_at(now_ns / 1000000u);', 'GLOBAL_GATE'),
        (DRIVER, '!hpet_timer0_is_quiescent() ||', '', 'ACTIVATION'),
        (HEADER, '#define TIMER_CLAIM_BUDGET 8u', '#define TIMER_CLAIM_BUDGET 9u', 'BUDGET'),
        (CORE, 'if (!base || slot != base->slot)', 'if (!base)', 'CLAIM_BOUNDARY'),
        (CORE, 'if (!spin_trylock(&base->lock)) return TIMER_POLL_BUSY;',
         'spin_lock(&base->lock);', 'CLAIM_BOUNDARY'),
        (CORE, 'if (node->deadline_ms > now) break;', 'if (node->deadline_ms > now) continue;', 'CLAIM_BOUNDARY'),
        (CORE, 'list_add_tail(&node->node, &base->claimed);',
         'list_add_tail(&node->node, &base->claimed); dispatch = node;', 'CLAIM_SELECTION'),
        (CORE, 'list_del(&dispatch->node);', 'spin_unlock(&base->lock);\n        list_del(&dispatch->node);', 'CLAIM_BOUNDARY')]
    rejected = []
    for path, old, new, reason in edits:
        require(files[path].count(old) == 1, 'EDIT_ANCHOR_'+old)
        try:
            validate({**files, path:files[path].replace(old, new)})
        except ValueError as error:
            require(str(error) == 'TIMER_SOURCE_'+reason, 'WRONG_REASON_'+str(error))
            rejected.append(dict(path=path, original=old, replacement=new, rejection=str(error)))
        else:
            raise ValueError('TIMER_SOURCE_ACCEPTED_EDIT_'+old)
    return dict(status='PASS', inputs={p:E.sha(E.ROOT/p) for p in files},
                rejected=rejected, compiled_mutant_credit=0, guest_boots=0)


if __name__ == '__main__':
    print(json.dumps(controls(), sort_keys=True))
