#include "lock_validator.h"
#include "../smp/cpu_local.h"
#include "irq_latency_interior.h"
#include "irq_latency_tsc.h"
#ifdef HOBBYOS_SELFTEST
#include "../memory/mapping_probe.h"
#include "reschedule_ipi_test.h"
#endif
#include <stdint.h>

#include "idt.h"
#ifdef HOBBYOS_INPUT_TIMING
#include "input_intervals.h"
#endif
#include "irq_stats.h"
#include "interrupt_context.h"
#include "interrupts.h"
#include "../memory/low_fault.h"
#ifdef HOBBYOS_SELFTEST
#include "../memory/null_probe.h"
#include "../memory/protection_probe.h"
#include "../memory/guard_probe.h"
#endif
#include "panic.h"
#include "../graphics/console.h"
#include "../drivers/keyboard.h"
#include "../apic/lapic.h"
#include "../apic/ioapic.h"
#include "../drivers/serial.h"
#include "../smp/smp_topology.h"
#include "../smp/cpu_request.h"
#include "../drivers/timer.h"
#include "../core/timers.h"
#include "../core/scheduler.h"
#include "../core/clock.h"
#include "../timer/hpet.h"
#include "../power/power_smp.h"
#include "../cpu/cpu.h"
#ifdef HOBBYOS_SELFTEST
#include "../cpu/cpu_control_snapshot.h"
#endif
#include "build_profile.h"
#ifdef HOBBYOS_ARCH_TEST
#include "../cpu/arch_selftest.h"
#endif

void interrupts_request_reschedule(void)
{
    if (!scheduler_is_started())
        return;
    __asm__ volatile("movl $1,%%gs:%c0" ::
        "i"(offsetof(cpu_local_t, need_resched)) : "memory");
}

bool interrupts_reschedule_pending(void)
{
    if (!scheduler_is_started()) return false;
    uint32_t pending;
    __asm__ volatile("movl %%gs:%c1,%0" : "=r"(pending)
        : "i"(offsetof(cpu_local_t, need_resched)) : "memory");
    return pending != 0;
}

int interrupts_consume_reschedule(void)
{
    if (!scheduler_is_started()) return 0;
    uint32_t pending = 0;
    __asm__ volatile("xchgl %0,%%gs:%c1" : "+r"(pending)
        : "i"(offsetof(cpu_local_t, need_resched)) : "memory");
    return pending != 0;
}

static const char *g_exc_names[32] = {
    "0  #DE Divide Error",
    "1  #DB Debug",
    "2  NMI Non-Maskable Interrupt",
    "3  #BP Breakpoint",
    "4  #OF Overflow",
    "5  #BR BOUND Range Exceeded",
    "6  #UD Invalid Opcode",
    "7  #NM Device Not Available",
    "8  #DF Double Fault",
    "9  Coprocessor Segment Overrun (reserved)",
    "10 #TS Invalid TSS",
    "11 #NP Segment Not Present",
    "12 #SS Stack-Segment Fault",
    "13 #GP General Protection",
    "14 #PF Page Fault",
    "15 Reserved",
    "16 #MF x87 Floating-Point Exception",
    "17 #AC Alignment Check",
    "18 #MC Machine Check",
    "19 #XM SIMD Floating-Point Exception",
    "20 #VE Virtualization Exception",
    "21 #CP Control Protection Exception",
    "22 Reserved",
    "23 Reserved",
    "24 Reserved",
    "25 Reserved",
    "26 Reserved",
    "27 Reserved",
    "28 #HV Hypervisor Injection Exception",
    "29 #VC VMM Communication Exception",
    "30 #SX Security Exception",
    "31 Reserved"};

#define EXC_PANIC_NOERR(vec)                                                                \
    do                                                                                      \
    {                                                                                       \
        kpanic_exception_ex(g_exc_names[(vec)], (uint8_t)(vec), (void *)frame, 0, 0, 0, 0); \
    } while (0)

#define EXC_PANIC_ERR(vec)                                                                           \
    do                                                                                               \
    {                                                                                                \
        kpanic_exception_ex(g_exc_names[(vec)], (uint8_t)(vec), (void *)frame, error_code, 1, 0, 0); \
    } while (0)

extern void xhci_handle_interrupt_on(unsigned hc);

__attribute__((interrupt)) void exc_divide_by_zero(InterruptFrame *frame)
{ lock_validator_exception_enter(0); cpu_local_exception_enter();
    extern void kpanic_exception(const char *title, void *frame, uint64_t error_code, int has_error_code, uint64_t cr2, int has_cr2);

    uint64_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    kpanic_exception("Divide by Zero (Division Error)", (void *)frame, 0, 0, cr2, 0);
}

/* Preserve the exact #GP recovery boundary used by the external F5 observer. */
static __attribute__((noinline)) bool general_protection_msr_fixup(
    InterruptFrame *frame, uint64_t error_code)
{
    uint64_t fixup = 0;
    if (!frame || !cpu_msr_fixup_lookup(frame->rip, error_code,
                                        frame->cs, &fixup))
        return false;
    frame->rip = fixup;
    return true;
}

__attribute__((interrupt)) void exc_general_protection(InterruptFrame *frame, uint64_t error_code)
{ lock_validator_exception_enter(13); cpu_local_exception_enter();
    if (general_protection_msr_fixup(frame, error_code)) {
        cpu_local_exception_exit();
        return;
    }
#ifdef HOBBYOS_ARCH_TEST
    arch_selftest_record_unhandled_gp(frame->rip, error_code, frame->cs);
#endif
    extern void kpanic_exception(const char *title, void *frame, uint64_t error_code, int has_error_code, uint64_t cr2, int has_cr2);

    uint64_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    kpanic_exception("General Protection Fault (#GP)", (void *)frame, error_code, 1, cr2, 0);
}

__attribute__((interrupt)) void exc_page_fault(InterruptFrame *frame, uint64_t error_code)
{ lock_validator_exception_enter(14); cpu_local_exception_enter();
    extern void kpanic_exception(const char *title, void *frame, uint64_t error_code, int has_error_code, uint64_t cr2, int has_cr2);

    uint64_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    kpanic_exception("Page Fault (#PF)", (void *)frame, error_code, 1, cr2, 1);
}

__attribute__((interrupt)) void exc_generic_handler(InterruptFrame *frame)
{ lock_validator_exception_enter(255); cpu_local_exception_enter();
    extern void kpanic_exception(const char *title, void *frame, uint64_t error_code, int has_error_code, uint64_t cr2, int has_cr2);

    uint64_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));

    kpanic_exception("Unknown Exception", (void *)frame, 0, 0, cr2, 0);
}

__attribute__((interrupt)) void exc_generic_handler_err(InterruptFrame *frame, uint64_t error_code)
{ lock_validator_exception_enter(255); cpu_local_exception_enter();
    (void)frame;
    (void)error_code;
    kpanic("EXCEPTION: Unhandled CPU Exception (with error code)");
}

static void irq_keyboard_handler_inner(void)
{
    irq_stats_record(INT_VECTOR_KEYBOARD);
    keyboard_handle_interrupt();
    lapic_eoi();
}

void irq_hpet_timer_handler_inner(void)
{
    irq_stats_record(INT_VECTOR_HPET_TIMER);
    interrupt_context_mark_unexpected(INT_VECTOR_HPET_TIMER);
    (void)hpet_timer0_quarantine_stray();
    lapic_eoi();
}

uint64_t irq_lapic_timer_handler_inner(void)
{
#ifdef HOBBYOS_PANIC_TEST
    cpu_slot_t panic_test_slot = CPU_SLOT_INVALID;
    if (cpu_local_current_slot(&panic_test_slot) &&
        panic_test_slot < HOBBYOS_MAX_CPUS)
        panic_test_timer_hook(panic_test_slot);
#endif
    extern volatile int g_panic_in_progress;
    if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))
    {
        lapic_eoi();
        __asm__ volatile("cli; hlt");
        return 0;
    }
#ifdef HOBBYOS_ARCH_TEST
    cpu_slot_t arch_test_slot = CPU_SLOT_INVALID;
    if (cpu_local_current_slot(&arch_test_slot) &&
        arch_test_slot < HOBBYOS_MAX_CPUS)
        arch_test_timer_hook(arch_test_slot);
#endif
#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
    irq_latency_tick_token_t tick=irq_latency_tick_prepare();
    if (tick.active) tick.begin.tsc=irq_latency_read_tsc();
#endif
    uint64_t now_ns = clock_monotonic_ns();
#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
    if (tick.active) tick.after_clock=irq_latency_read_tsc();
#endif
    cpu_slot_t slot = CPU_SLOT_INVALID;
    irq_stats_record(INT_VECTOR_LAPIC_TIMER);
    lapic_timer_record_irq_at(now_ns);
    (void)cpu_local_current_slot(&slot);
    timer_clockevent_on_lapic_tick(slot, now_ns);
#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
    if (tick.active) tick.after_work=irq_latency_read_tsc();
#endif
    interrupts_request_reschedule();
    lapic_eoi();
#if defined(HOBBYOS_IRQ_ENTRY_DIAGNOSTIC) && HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
    if (tick.active) irq_latency_tick_complete(&tick,irq_latency_read_tsc());
#endif
    return now_ns;
}

static void irq_xhci_handler_inner(uint8_t vector)
{
    irq_stats_record(vector);
    xhci_handle_interrupt_on(vector - INT_VECTOR_XHCI);
    lapic_eoi();
}

static void irq_runtime_rendezvous_wake_handler_inner(void)
{
    irq_stats_record(INT_VECTOR_RUNTIME_RENDEZVOUS_WAKE);
#ifdef HOBBYOS_SELFTEST
    cpu_control_snapshot_irq();
#endif
    lapic_eoi();
}

void irq_external_dispatch(uint64_t vector_value, uint64_t entry_df, uint64_t interrupted_flags)
{
    uint8_t vector = (uint8_t)vector_value;
#ifdef HOBBYOS_INPUT_TIMING
    input_intervals_mask(interrupted_flags, vector);
#endif
#if HOBBYOS_DEBUG_ASSERT
    build_profile_record_irq_entry(vector, entry_df);
#else
    (void)entry_df;
#endif
    lock_validator_irq_enter(vector);
    interrupt_context_enter(vector);

    if (vector == INT_VECTOR_HPET_TIMER)
    {
        irq_hpet_timer_handler_inner();
    }
    else if (vector == INT_VECTOR_KEYBOARD)
    {
        irq_keyboard_handler_inner();
    }
    else if (vector == INT_VECTOR_LAPIC_TIMER)
    {
        uint64_t now_ns = irq_lapic_timer_handler_inner();
        lock_validator_irq_exit();
        bool preempt_epilogue = interrupt_context_exit_to_preempt(vector);
        if (preempt_epilogue) {
            power_smp_tick(interrupted_flags);
            scheduler_preempt_from_irq(now_ns);
        }
#ifdef HOBBYOS_INPUT_TIMING
        input_intervals_restore(interrupted_flags);
#endif
        return;
    }
    else if (vector == INT_VECTOR_RUNTIME_RENDEZVOUS_WAKE)
    {
        irq_runtime_rendezvous_wake_handler_inner();
    }
    else if (vector >= INT_VECTOR_XHCI && vector <= INT_VECTOR_XHCI_LAST)
    {
        irq_xhci_handler_inner(vector);
    }
    else if (vector == INT_VECTOR_RESCHEDULE)
    {
        irq_stats_record(vector);
#ifdef HOBBYOS_SELFTEST
        scheduler_ipi_test_rescue_irq();
#endif
        scheduler_reschedule_irq_receive();
        lapic_eoi();
    }
    else if (vector == INT_VECTOR_CPU_REQUEST)
    {
        irq_stats_record(vector);
        cpu_request_irq();
        lapic_eoi();
    }
    else if (vector == INT_VECTOR_SPURIOUS)
    {
        irq_stats_record(INT_VECTOR_SPURIOUS);
    }
    else if (vector == INT_VECTOR_LEGACY_HALT)
    {
        irq_stats_record(vector);
        lapic_eoi();
        lock_validator_irq_exit();
        interrupt_context_exit(vector);
        __asm__ volatile("cli");
        while (1)
            __asm__ volatile("hlt");
    }
    else
    {
        irq_stats_record(vector);
        irq_stats_record_unhandled();
        interrupt_context_mark_unexpected(vector);
        (void)ioapic_disable_vector(vector);
        lapic_eoi();
    }

    lock_validator_irq_exit();
    if (scheduler_reschedule_irq_pending()) {
        if (interrupt_context_exit_to_preempt(vector))
            scheduler_preempt_reschedule_irq(vector, interrupted_flags);
    } else {
        interrupt_context_exit(vector);
    }
#ifdef HOBBYOS_INPUT_TIMING
    input_intervals_restore(interrupted_flags);
#endif
}

__attribute__((interrupt)) void exc_isr0(InterruptFrame *frame) { lock_validator_exception_enter(0); cpu_local_exception_enter(); EXC_PANIC_NOERR(0); }
__attribute__((interrupt)) void exc_isr1(InterruptFrame *frame) { lock_validator_exception_enter(1); cpu_local_exception_enter(); EXC_PANIC_NOERR(1); }

__attribute__((interrupt)) void exc_isr2(InterruptFrame *frame)
{ lock_validator_exception_enter(2); cpu_local_exception_enter();
    extern volatile int g_panic_in_progress;

    if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))
    {
        if (!panic_current_cpu_is_owner())
            panic_halt_secondary();
        kpanic_exception_ex(g_exc_names[2], 2, (void *)frame,
                            0, 0, 0, 0);
    }

    EXC_PANIC_NOERR(2);
}

__attribute__((interrupt)) void exc_isr3(InterruptFrame *frame) { lock_validator_exception_enter(3); cpu_local_exception_enter(); EXC_PANIC_NOERR(3); }
__attribute__((interrupt)) void exc_isr4(InterruptFrame *frame) { lock_validator_exception_enter(4); cpu_local_exception_enter(); EXC_PANIC_NOERR(4); }
__attribute__((interrupt)) void exc_isr5(InterruptFrame *frame) { lock_validator_exception_enter(5); cpu_local_exception_enter(); EXC_PANIC_NOERR(5); }
__attribute__((interrupt)) void exc_isr6(InterruptFrame *frame) { lock_validator_exception_enter(6); cpu_local_exception_enter(); EXC_PANIC_NOERR(6); }
__attribute__((interrupt)) void exc_isr7(InterruptFrame *frame) { lock_validator_exception_enter(7); cpu_local_exception_enter(); EXC_PANIC_NOERR(7); }

__attribute__((interrupt)) void exc_isr8(InterruptFrame *frame, uint64_t error_code)
{ lock_validator_exception_enter(8); cpu_local_exception_enter();
    uint64_t cr2;
    __asm__ volatile("mov %%cr2,%0" : "=r"(cr2));
    kpanic_exception_ex(g_exc_names[8],8,(void *)frame,error_code,1,cr2,1);
}

__attribute__((interrupt)) void exc_isr9(InterruptFrame *frame) { lock_validator_exception_enter(9); cpu_local_exception_enter(); EXC_PANIC_NOERR(9); }

__attribute__((interrupt)) void exc_isr10(InterruptFrame *frame, uint64_t error_code) { lock_validator_exception_enter(10); cpu_local_exception_enter(); EXC_PANIC_ERR(10); }
__attribute__((interrupt)) void exc_isr11(InterruptFrame *frame, uint64_t error_code) { lock_validator_exception_enter(11); cpu_local_exception_enter(); EXC_PANIC_ERR(11); }
__attribute__((interrupt)) void exc_isr12(InterruptFrame *frame, uint64_t error_code) { lock_validator_exception_enter(12); cpu_local_exception_enter(); EXC_PANIC_ERR(12); }
__attribute__((interrupt)) void exc_isr13(InterruptFrame *frame, uint64_t error_code)
{ lock_validator_exception_enter(13); cpu_local_exception_enter();
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    if (__atomic_fetch_add(&g_irq_interior_fault_sequence, 1, __ATOMIC_RELAXED) == UINT64_MAX)
        __atomic_store_n(&g_irq_interior_fault_overflow, 1, __ATOMIC_RELEASE);
#endif
    if (general_protection_msr_fixup(frame, error_code)) {
        cpu_local_exception_exit();
        return;
    }
#ifdef HOBBYOS_ARCH_TEST
    arch_selftest_record_unhandled_gp(frame->rip, error_code, frame->cs);
#endif
    EXC_PANIC_ERR(13);
}

__attribute__((interrupt)) void exc_isr14(InterruptFrame *frame, uint64_t error_code)
{ lock_validator_exception_enter(14); cpu_local_exception_enter();
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    if (__atomic_fetch_add(&g_irq_interior_fault_sequence, 1, __ATOMIC_RELAXED) == UINT64_MAX)
        __atomic_store_n(&g_irq_interior_fault_overflow, 1, __ATOMIC_RELEASE);
#endif
    uint64_t cr2 = 0;
    __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
#ifdef HOBBYOS_SELFTEST
    if (mapping_probe_fixup(frame, cr2, error_code)) { cpu_local_exception_exit(); return; }
    if (null_probe_fixup(frame, cr2, error_code)) { cpu_local_exception_exit(); return; }
    if (protection_probe_fixup(frame, cr2, error_code)) { cpu_local_exception_exit(); return; }
    if (guard_probe_fixup(frame, cr2, error_code)) { cpu_local_exception_exit(); return; }
#endif
    kpanic_exception_ex(low_fault_description(cr2), 14, (void *)frame, error_code, 1, cr2, 1);
}

__attribute__((interrupt)) void exc_isr15(InterruptFrame *frame) { lock_validator_exception_enter(15); cpu_local_exception_enter(); EXC_PANIC_NOERR(15); }
__attribute__((interrupt)) void exc_isr16(InterruptFrame *frame) { lock_validator_exception_enter(16); cpu_local_exception_enter(); EXC_PANIC_NOERR(16); }

__attribute__((interrupt)) void exc_isr17(InterruptFrame *frame, uint64_t error_code) { lock_validator_exception_enter(17); cpu_local_exception_enter(); EXC_PANIC_ERR(17); }

__attribute__((interrupt)) void exc_isr18(InterruptFrame *frame) { lock_validator_exception_enter(18); cpu_local_exception_enter(); EXC_PANIC_NOERR(18); }
__attribute__((interrupt)) void exc_isr19(InterruptFrame *frame) { lock_validator_exception_enter(19); cpu_local_exception_enter(); EXC_PANIC_NOERR(19); }
__attribute__((interrupt)) void exc_isr20(InterruptFrame *frame) { lock_validator_exception_enter(20); cpu_local_exception_enter(); EXC_PANIC_NOERR(20); }

__attribute__((interrupt)) void exc_isr21(InterruptFrame *frame, uint64_t error_code) { lock_validator_exception_enter(21); cpu_local_exception_enter(); EXC_PANIC_ERR(21); }

__attribute__((interrupt)) void exc_isr22(InterruptFrame *frame) { lock_validator_exception_enter(22); cpu_local_exception_enter(); EXC_PANIC_NOERR(22); }
__attribute__((interrupt)) void exc_isr23(InterruptFrame *frame) { lock_validator_exception_enter(23); cpu_local_exception_enter(); EXC_PANIC_NOERR(23); }
__attribute__((interrupt)) void exc_isr24(InterruptFrame *frame) { lock_validator_exception_enter(24); cpu_local_exception_enter(); EXC_PANIC_NOERR(24); }
__attribute__((interrupt)) void exc_isr25(InterruptFrame *frame) { lock_validator_exception_enter(25); cpu_local_exception_enter(); EXC_PANIC_NOERR(25); }
__attribute__((interrupt)) void exc_isr26(InterruptFrame *frame) { lock_validator_exception_enter(26); cpu_local_exception_enter(); EXC_PANIC_NOERR(26); }
__attribute__((interrupt)) void exc_isr27(InterruptFrame *frame) { lock_validator_exception_enter(27); cpu_local_exception_enter(); EXC_PANIC_NOERR(27); }
__attribute__((interrupt)) void exc_isr28(InterruptFrame *frame) { lock_validator_exception_enter(28); cpu_local_exception_enter(); EXC_PANIC_NOERR(28); }

__attribute__((interrupt)) void exc_isr29(InterruptFrame *frame, uint64_t error_code) { lock_validator_exception_enter(29); cpu_local_exception_enter(); EXC_PANIC_ERR(29); }
__attribute__((interrupt)) void exc_isr30(InterruptFrame *frame, uint64_t error_code) { lock_validator_exception_enter(30); cpu_local_exception_enter(); EXC_PANIC_ERR(30); }

__attribute__((interrupt)) void exc_isr31(InterruptFrame *frame) { lock_validator_exception_enter(31); cpu_local_exception_enter(); EXC_PANIC_NOERR(31); }
