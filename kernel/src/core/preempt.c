#include "lock_validator.h"
#include "preempt.h"
#include "../smp/cpu_local.h"
#include "idt.h"
#ifdef HOBBYOS_INPUT_TIMING
#include "input_intervals.h"
#endif
#include "interrupt_context.h"
#include "interrupts.h"
#include "panic.h"
#include "scheduler.h"
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
#include "irq_latency_boundary.h"
#endif

uint32_t preempt_count(void)
{
    if (!cpu_local_access_ready()) return 0;
    uint32_t count;
    __asm__ volatile("movl %%gs:%c1,%0" : "=r"(count)
                     : "i"(offsetof(cpu_local_t, preempt_count)) : "memory");
    return count;
}

static bool replace_count(uint32_t *expected, uint32_t desired)
{
    bool changed;
    /* Only this CPU writes its count. Interrupts cannot split this instruction.
     * If migration precedes it, GS resolves the destination CPU at execution;
     * no pointer captured before protection is used here. */
    __asm__ volatile("cmpxchgl %3,%%gs:%c2; sete %0"
                     : "=qm"(changed), "+a"(*expected)
                     : "i"(offsetof(cpu_local_t, preempt_count)), "r"(desired)
                     : "memory", "cc");
    return changed;
}

void preempt_disable(void)
{
    if (!cpu_local_access_ready()) return; /* Unbound boot cannot switch. */
    uint32_t count = preempt_count();
    for (;;) {
        if (count == UINT32_MAX) kpanic("Preemption counter overflow");
        if (replace_count(&count, count + 1u)) return;
    }
}

void preempt_enable_no_resched(void)
{
    if (!cpu_local_access_ready()) return;
    uint32_t count = preempt_count();
    for (;;) {
        if (!count) kpanic("Preemption counter underflow");
        if (replace_count(&count, count - 1u)) break;
    }
    /* No old local pointer survives the decrement. This store is an instant
     * local hint; the eventual check revalidates count, context and request. */
    if (count == 1u)
        __asm__ volatile("movl $1,%%gs:%c0" ::
            "i"(offsetof(cpu_local_t, restore_check)) : "memory");
}

static void check_masked(void);
static void restore_without_check(irq_flags_t flags)
{
    lock_validator_irqs_enabling(flags);
#if defined(HOBBYOS_PREEMPT_HOST_TEST)
    /* Hosted fixtures replace privileged flags delivery only. Their irq_restore
     * does not enter the guest scheduler or this helper recursively. */
    irq_restore(flags);
#elif defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_restore(flags);
#else
#ifdef HOBBYOS_INPUT_TIMING
    input_intervals_restore(flags);
#endif
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
#endif
}

void preempt_enable(void)
{
    /* Keep the zero transition and its first eligibility check indivisible
     * with respect to maskable IRQs. The protected body itself keeps IF=1. */
    irq_flags_t flags=irq_save();
    preempt_enable_no_resched();
    if (flags & 512u) check_masked();
    restore_without_check(flags);
}

bool preempt_activate_local(void)
{
    if (irq_is_enabled() || !cpu_local_runtime_ready() || preempt_count()) return false;
    cpu_local_t *area = cpu_local_self_raw();
    if (!area->bound || area->preempt_active || !area->scheduler ||
        !scheduler_cpu_bootstrap_handoff_complete(area->slot)) return false;
    __atomic_store_n(&area->preempt_active, 1, __ATOMIC_RELEASE);
    return true;
}

static void check_masked(void)
{
    extern volatile int g_panic_in_progress;
    if (!cpu_local_runtime_ready() ||
        __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE) ||
        !interrupts_reschedule_pending()) return;
    cpu_local_t *area = cpu_local_self_raw();
    interrupt_cpu_snapshot_t context;
    bool eligible = !preempt_count() && area->preempt_active && !area->exception_depth &&
        interrupt_context_snapshot(area->slot, &context) && !context.depth &&
        !context.preempt_epilogue;
    if (eligible) {
        area->restore_check = 0;
        /* Do not touch area after this call: a completed switch may migrate. */
        scheduler_preempt_deferred();
    }
}

void preempt_check_resched(void)
{
    if (!irq_is_enabled()) return;
    irq_flags_t flags=irq_save();
    check_masked();
    /* A trylock miss must not recursively retry through irq_restore. */
    restore_without_check(flags);
}

/* Without an observer tail, no local state remains after the final eligibility
 * check. Do not expose an artificial reference to IRQ delivery: a busy BSP
 * could otherwise service repeated ticks before reaching its decrement. */
void preempt_irq_restore_before(uint64_t restored_flags)
{
    if (!(restored_flags & 512u)) return;
    if (irq_is_enabled()) preempt_check_resched();
    else check_masked();
}

bool preempt_irq_restore_prepare(uint64_t restored_flags)
{
    extern volatile int g_panic_in_progress;
    if (!(restored_flags & 512u) || irq_is_enabled() ||
        !cpu_local_runtime_ready() ||
        __atomic_load_n(&g_panic_in_progress,__ATOMIC_ACQUIRE)) return false;
    cpu_local_t *area=cpu_local_self_raw();
    interrupt_cpu_snapshot_t context;
    if (!area->restore_check || area->preempt_count || !area->preempt_active ||
        area->exception_depth || !interrupt_context_snapshot(area->slot,&context) ||
        context.depth || context.preempt_epilogue) return false;
    preempt_disable();
    return true;
}

void preempt_irq_restore_boundary(uint64_t restored_flags)
{
    extern volatile int g_panic_in_progress;
    if (!(restored_flags & 512u) || !cpu_local_runtime_ready() ||
        __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) return;
    uint32_t check;
    __asm__ volatile("movl %%gs:%c1,%0" : "=r"(check)
                     : "i"(offsetof(cpu_local_t, restore_check)) : "memory");
    if (check) preempt_check_resched();
}
