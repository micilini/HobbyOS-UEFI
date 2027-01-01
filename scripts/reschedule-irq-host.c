/* Drive the production external dispatcher and interrupt journal. The GS
 * binding is real. Device callbacks and the scheduler entry are observed
 * boundaries; the scheduler itself is exercised by reschedule-ipi-host.c. */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../kernel/src/core/interrupts.h"
#include "../kernel/src/core/interrupt_context.h"
#include "../kernel/src/core/interrupt_vectors.h"
#include "../kernel/src/core/reschedule_ipi.h"
#include "../kernel/src/smp/cpu_local.h"
#include "../kernel/src/power/power_smp.h"

#define CHECK(condition, message) do { if (!(condition)) { fputs(message "\n", stderr); abort(); } } while (0)

static cpu_local_t local;
volatile int g_panic_in_progress;
static reschedule_ipi_t notice;
static uint8_t vectors[4], nesting;
static unsigned eois[256], stats[256], entries, decisions, token_calls, ticks, unexpected, masked, maintenance;
static unsigned local_events;
static unsigned power_probes;
static unsigned delivered[XHCI_CONTROLLER_LIMIT];
uint64_t g_power_smp_request;
static bool inject;
static uint64_t expected_flags;
static uint8_t expected_boundary;

void *kmalloc(size_t bytes) { return calloc(1, bytes); }
bool scheduler_is_started(void) { return true; }
bool cpu_local_current_slot(cpu_slot_t *out) { *out=local.slot; return true; }
cpu_slot_t smp_bsp_cpu_slot(void) { return 0; }
uint64_t clock_monotonic_ns(void) { return 700; }
void kpanic(const char *reason) { fputs(reason,stderr); abort(); }
void build_profile_record_irq_entry(uint8_t vector, uint64_t df)
{
    (void)vector;
    CHECK(df==0, "dispatcher_clears_df");
    ++entries;
}
void lock_validator_irq_enter(uint8_t vector)
{
    CHECK(nesting < sizeof(vectors), "validator_nesting_bound");
    vectors[nesting++]=vector;
}
void lock_validator_irq_exit(void) { CHECK(nesting, "validator_underflow"); --nesting; }
void irq_stats_record(uint8_t v) { ++stats[v]; }
void irq_stats_record_unhandled(void) { ++unexpected; }
void lapic_eoi(void) { CHECK(nesting, "eoi_before_validator_exit"); ++eois[vectors[nesting-1]]; }
bool ioapic_disable_vector(uint8_t v)
{
    CHECK(v==0xd2 || v==INT_VECTOR_XHCI_LAST+1, "only_unknown_route_is_masked");
    ++masked;
    return true;
}
void cpu_control_snapshot_irq(void) { abort(); }
void xhci_handle_interrupt_on(unsigned hc)
{
    CHECK(hc < XHCI_CONTROLLER_LIMIT && nesting == 1 &&
          vectors[0] == INT_VECTOR_XHCI + hc, "wrong_xhci_controller");
    CHECK(!delivered[hc] && !eois[vectors[0]] && stats[vectors[0]]==1,
          "xhci_service_precedes_single_eoi");
    ++delivered[hc];
}
void keyboard_handle_interrupt(void) {}
bool hpet_timer0_quarantine_stray(void) { abort(); }
void lapic_timer_record_irq_at(uint64_t now) { CHECK(now==700, "real_timer_timestamp"); ++ticks; }
void timer_clockevent_on_lapic_tick(cpu_slot_t slot,uint64_t now)
{
    CHECK(nesting==1 && vectors[0]==INT_VECTOR_LAPIC_TIMER && ticks==1 &&
          stats[INT_VECTOR_LAPIC_TIMER]==1 && !eois[INT_VECTOR_LAPIC_TIMER],
          "local_event_between_tick_and_eoi");
    CHECK(slot==local.slot && slot!=smp_bsp_cpu_slot(),"local_event_requires_interrupted_ap");
    CHECK(now==700,"local_event_requires_original_sample");
    CHECK(!local_events,"local_event_must_not_repeat");
    ++local_events;
}
void scheduler_ipi_test_rescue_irq(void) {}

void scheduler_reschedule_irq_receive(void)
{
    CHECK(nesting && vectors[nesting-1]==INT_VECTOR_RESCHEDULE, "receive_inside_dedicated_handler");
    if (reschedule_ipi_receive(&notice)) interrupts_request_reschedule();
}
bool scheduler_reschedule_irq_pending(void) { return notice.due!=0; }
void scheduler_preempt_reschedule_irq(uint8_t vector,uint64_t flags)
{
    CHECK(!nesting && interrupt_context_consume_preempt_epilogue() &&
          !interrupt_context_consume_preempt_epilogue(), "outermost_single_use_epilogue");
    CHECK(vector==expected_boundary && flags==expected_flags, "original_interrupted_flags_at_safe_boundary");
    CHECK(eois[vector]==stats[vector], "exactly_one_eoi_before_decision");
    ++token_calls;
    if (flags & 512) {
        CHECK(interrupts_consume_reschedule() && notice.due, "real_notification_obligation");
        reschedule_ipi_decide(&notice);
        ++decisions;
    }
}
void power_smp_respond(uint64_t request, uint64_t flags)
{
    interrupt_cpu_snapshot_t s;
    CHECK(request==g_power_smp_request && flags==514 && !nesting &&
          eois[INT_VECTOR_LAPIC_TIMER]==1 && !power_probes &&
          interrupt_context_snapshot(local.slot,&s) && !s.depth && s.preempt_epilogue,
          "power_probe_requires_outermost_tick_after_eoi");
    ++power_probes;
}
void scheduler_preempt_from_irq(uint64_t now)
{
    CHECK(local_events==1 && eois[INT_VECTOR_LAPIC_TIMER]==1,"ap_event_and_eoi_before_preemption");
    CHECK(power_probes==1,"power_probe_before_preemption");
    CHECK(now==700 && !nesting && interrupt_context_consume_preempt_epilogue() &&
          interrupts_consume_reschedule(), "only_timer_can_charge_an_actual_tick");
}
void cpu_request_irq(void)
{
    ++maintenance;
    if (inject) {
        irq_external_dispatch(INT_VECTOR_RESCHEDULE,0,2);
        CHECK(nesting==1 && token_calls==0 && notice.due==1 &&
              interrupts_reschedule_pending(), "inner_ipi_preserves_request_through_maintenance");
    }
}

static void publish(void)
{
    reschedule_notice_t n=reschedule_ipi_publish(&notice,0,local.slot,257);
    CHECK(n.action==RESCHEDULE_SEND, "new_remote_notification");
}

int main(void)
{
    unsigned long old_gs;
    local.slot=1;local.self=&local;
    CHECK(syscall(SYS_arch_prctl,ARCH_GET_GS,&old_gs)==0 &&
          syscall(SYS_arch_prctl,ARCH_SET_GS,&local)==0, "bind_gs");
    CHECK(interrupt_context_init(2), "initialize_real_journal");
    publish();
    inject=true;expected_boundary=INT_VECTOR_CPU_REQUEST;expected_flags=514;
    irq_external_dispatch(INT_VECTOR_CPU_REQUEST,0,expected_flags);
    CHECK(decisions==1 && maintenance==1 && eois[INT_VECTOR_RESCHEDULE]==1 &&
          notice.decided==1 && ticks==0, "nested_ipi_exits_through_real_outer_device");
    inject=false;
    publish();
    expected_boundary=INT_VECTOR_RESCHEDULE;expected_flags=2;
    irq_external_dispatch(INT_VECTOR_RESCHEDULE,0,expected_flags);
    CHECK(token_calls==2 && decisions==1 && notice.due==2, "masked_return_defers_live_obligation");
    expected_boundary=INT_VECTOR_KEYBOARD;expected_flags=514;
    irq_external_dispatch(INT_VECTOR_KEYBOARD,0,expected_flags);
    CHECK(decisions==2 && !notice.due && !ticks, "device_return_does_not_charge_timer");
    irq_external_dispatch(INT_VECTOR_RESCHEDULE,0,514);
    CHECK(notice.redundant==1 && decisions==2, "duplicate_delivery_is_idempotent");
    irq_external_dispatch(0xd2,0,514);
    irq_external_dispatch(INT_VECTOR_SPURIOUS,0,514);
    CHECK(masked==1 && unexpected==1 && eois[0xd2]==1 && !eois[INT_VECTOR_SPURIOUS],
          "unrecognized_and_spurious_vectors_remain_distinct");
    for (unsigned hc=0; hc<XHCI_CONTROLLER_LIMIT; ++hc) {
        irq_external_dispatch(INT_VECTOR_XHCI+hc,0,514);
        CHECK(delivered[hc]==1 && eois[INT_VECTOR_XHCI+hc]==1 && !nesting,
              "xhci_dispatch_must_match_each_vector");
    }
    irq_external_dispatch(INT_VECTOR_XHCI_LAST+1,0,514);
    CHECK(masked==2 && unexpected==2 && eois[INT_VECTOR_XHCI_LAST+1]==1,
          "xhci_boundary_is_exclusive");
    g_power_smp_request=(UINT64_C(1)<<32)|1u;
    irq_external_dispatch(INT_VECTOR_LAPIC_TIMER,0,514);
    interrupt_cpu_snapshot_t snapshot;
    CHECK(interrupt_context_snapshot(local.slot,&snapshot) && !snapshot.depth &&
          !snapshot.underflow && !snapshot.mismatch && snapshot.max_depth==2 &&
          snapshot.unexpected==2 && snapshot.entered_total==snapshot.returned_total &&
          snapshot.entered_total==entries && ticks==1 && local_events==1 && power_probes==1 &&
          eois[INT_VECTOR_LAPIC_TIMER]==1,
          "journal_balances_every_nested_entry_and_return");
    CHECK(syscall(SYS_arch_prctl,ARCH_SET_GS,old_gs)==0,"restore_gs");
    puts("RESCHEDULE_IRQ_HOST PASS");
    return 0;
}
