/* Actual timer lists/check handler. Only event delivery and services are hosted. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/timers.h"
#include "smp/cpu_local.h"
#include "core/scheduler.h"
#include "core/idt.h"
#include "drivers/timer.h"
#include "memory/heap.h"

extern int host_sync_check(void);
extern int host_sync_check_live(void);
extern void host_sync_active(bool active);
extern void host_timer_bad_state(bool bad);
static bool mock_if = true, count_polls = true, invariants = true;
static uint64_t now_ms = 1000, polls, freed, callbacks;
static timer_handle_t handles[65];

irq_flags_t irq_save(void) { irq_flags_t f = mock_if ? 512u : 0; mock_if = false; return f; }
void irq_restore(irq_flags_t f) { mock_if = (f & 512u) != 0; }
bool irq_is_enabled(void) { return mock_if; }
void *kmalloc(size_t size) { return malloc(size); }
void kfree(void *pointer) { freed++; free(pointer); }
void console_write_debug(const char *text) { (void)text; }
void serial_write_all(const char *text) { fputs(text, stdout); }
void serial_putc_all(char ch) { fputc(ch, stdout); }
uint64_t timer_get_uptime_ms(void) { return now_ms; }
bool cpu_local_current_slot(cpu_slot_t *slot) { *slot = 0; return true; }
cpu_slot_t smp_bsp_cpu_slot(void) { return 0; }
bool scheduler_validate_runtime_invariants(scheduler_runtime_stats_t *stats)
{ memset(stats, 0, sizeof(*stats)); return invariants; }
bool scheduler_task_timer_ref_acquire_by_identity(task_id_t id, uint64_t life, uint64_t wait)
{ (void)id; (void)life; (void)wait; abort(); }
bool scheduler_task_timer_ref_release_by_identity(task_id_t id, uint64_t life, uint64_t wait)
{ (void)id; (void)life; (void)wait; abort(); }
scheduler_wake_status_t scheduler_wake_task_by_identity(task_id_t id, uint64_t life,
    uint64_t wait, task_wake_reason_t reason)
{ (void)id; (void)life; (void)wait; (void)reason; abort(); }
bool timer_clockevent_snapshot(timer_clockevent_snapshot_t *out)
{
    *out = (timer_clockevent_snapshot_t){ .source = TIMER_CLOCKEVENT_BSP_LAPIC,
        .configured = 1, .active = 1, .period_us = 1000, .software_timer_polls = polls };
    return true;
}
/* The hosted UP boundary has one bound, interrupt-ready GS area. */
static cpu_local_t timer_area = {.slot = 0, .bound = 1, .apic_id = 511};
const cpu_local_t *cpu_local_remote(cpu_slot_t slot) { return slot ? NULL : &timer_area; }
bool cpu_local_prepare_timers(cpu_slot_t slot, struct cpu_timer_state *base)
{
    if (slot || !base || timer_area.timers) return false;
    timer_area.timers = base;
    return true;
}
bool irq_bootstrap_cpu_irq_ready(cpu_slot_t slot) { return slot == 0; }
uint32_t lapic_get_id(void) { return 511; }

static void deliver(void)
{
    irq_flags_t flags = irq_save();
    timers_poll_at(0, ++now_ms);
    if (count_polls) polls++;
    irq_restore(flags);
}
void schedule(void) { assert(mock_if); deliver(); }
static void callback(void *context) { assert(context == &callbacks); callbacks++; }
static void arm(unsigned count)
{
    for (unsigned i = 0; i < count; i++)
        assert(timers_add_callback(0, callback, &callbacks, &handles[i]));
}
static void drain(unsigned count)
{
    timers_test_hold_claimed(false);
    count_polls = true;
    for (unsigned i = 0; i <= count; i++) deliver();
    timer_stats_t stats; timers_get_stats(&stats);
    assert(!stats.pending && !stats.claimed_now && timers_validate());
}

int main(void)
{
    timers_init(); arm(8); deliver();
    timer_handle_t snapshot[64]; uint32_t count = 99;
    assert(timers_test_claimed_handles(snapshot, 64, &count) && count == 7);
    for (unsigned i = 0; i < count; i++) {
        assert(snapshot[i].id == handles[i + 1].id);
        assert(snapshot[i].generation == handles[i + 1].generation);
        assert(timers_test_handle_present(snapshot[i], NULL));
        timer_handle_t wrong = snapshot[i]; wrong.generation++;
        assert(!timers_test_handle_present(wrong, NULL));
    }
    assert(host_sync_check() == 1); /* The original quiet boundary stays strict. */
    assert(host_sync_check_live() == 0 && callbacks == 8 && freed == 8);
    assert(polls >= 9 && host_sync_check() == 0);
    puts("LIVE_CHECK_CASE exact-identities-and-retirement PASS");

    arm(8); timers_test_hold_claimed(true); deliver();
    assert(!timers_test_claimed_handles(snapshot, 1, &count) && count == 0);
    assert(!timers_test_claimed_handles(NULL, 64, &count));
    assert(!timers_test_claimed_handles(snapshot, 64, NULL));
    assert(!timers_test_claimed_handles(snapshot, 0, &count));
    host_timer_bad_state(true);
    assert(!timers_test_claimed_handles(snapshot, 64, &count));
    host_timer_bad_state(false);
    assert(host_sync_check_live() == 1 && "stalled identities accepted");
    drain(8); puts("LIVE_CHECK_CASE stalled-handles-and-snapshot-guards PASS");

    arm(8); deliver(); count_polls = false;
    assert(host_sync_check_live() == 1 && "missing completion poll accepted");
    count_polls = true; assert(callbacks == 24 && freed == 24);
    puts("LIVE_CHECK_CASE missing-completion-poll PASS");

    arm(65); timers_test_hold_claimed(true);
    for (unsigned i = 0; i < 65; i += TIMER_CLAIM_BUDGET) deliver();
    assert(!timers_test_claimed_handles(snapshot, 64, &count) && count == 0);
    assert(host_sync_check_live() == 1); drain(65);
    puts("LIVE_CHECK_CASE capacity-is-failure PASS");
    host_sync_active(true); assert(host_sync_check_live() == 1 && "active laboratory state accepted");
    host_sync_active(false); invariants = false; assert(host_sync_check_live() == 1 && "scheduler invariant failure accepted");
    invariants = true; assert(host_sync_check_live() == 0 && host_sync_check() == 0);
    assert(callbacks == 89 && freed == 89);
    puts("LIVE_CHECK_CASE active-test-and-runtime-invariants PASS");
    puts("PASS_ACTUAL_C_LIVE_TIMER_CHECK cases=5");
    return 0;
}
