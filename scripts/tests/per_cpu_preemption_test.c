/* Execute the actual GS counter and queued lock code in an isolated process.
 * Only privileged IF delivery and the scheduler boundary are host substitutes.
 * Linux FS/TLS is never modified; every participating thread restores GS. */
#define _GNU_SOURCE
#include <assert.h>
#include <asm/prctl.h>
#include <pthread.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../../kernel/src/smp/cpu_local.h"
#include "../../kernel/src/core/preempt.h"
#include "../../kernel/src/core/spinlock.h"
#include "../../kernel/src/core/interrupt_context.h"
#include "../../kernel/src/core/irq_latency_boundary.h"

static _Thread_local cpu_local_t area;
static _Thread_local unsigned long saved_gs;
static _Thread_local bool mock_if = true;
static _Thread_local unsigned irq_depth, epilogue, checks, misses;
static _Thread_local bool ready = true;
static _Thread_local uintptr_t releasing;
static _Thread_local spinlock_t *must_be_unlocked;
#ifdef HOBBYOS_TEST_CAS_DELIVERY
static bool inject_cas;
#if HOBBYOS_LOCK_VALIDATOR
static bool inject_irq;
#endif
void per_cpu_host_before_try_cas(spinlock_t *lock)
{
#if HOBBYOS_LOCK_VALIDATOR
    if (inject_irq) {
        inject_irq=false;
        irq_flags_t saved=irq_save();++irq_depth;
        lock_validator_irq_enter(34);
        assert(spin_trylock(lock) && preempt_count()==2);
        spin_unlock(lock);assert(preempt_count()==1);
        lock_validator_irq_exit();--irq_depth;irq_restore(saved);
    }
#endif
    if (inject_cas) {
        inject_cas=false;
        uint32_t old=0;
        assert(__atomic_compare_exchange_n(&lock->word,&old,SPINLOCK_HELD,
                                           false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED));
    }
}
#endif
static _Thread_local jmp_buf panic_return;
static _Thread_local const char *expected_panic;
static _Thread_local uint32_t expected_count;
volatile int g_panic_in_progress;

static void bind(unsigned slot)
{
    assert(syscall(SYS_arch_prctl, ARCH_GET_GS, &saved_gs) == 0);
    area = (cpu_local_t){.self=&area, .slot=slot, .apic_id=19+slot*3,
        .bound=1, .preempt_active=1};
    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, &area) == 0);
    assert(cpu_local_self_raw() == &area && cpu_local_slot_raw() == slot);
    assert(cpu_local_apic_raw() == area.apic_id);
}
static void unbind(void)
{
    assert(area.preempt_count == 0);
    assert(syscall(SYS_arch_prctl, ARCH_SET_GS, saved_gs) == 0);
}
bool cpu_local_access_ready(void) { return ready && !g_panic_in_progress; }
bool cpu_local_current_slot(cpu_slot_t *out)
{
    *out=cpu_local_access_ready() ? cpu_local_slot_raw() : CPU_SLOT_INVALID;
    return *out<HOBBYOS_MAX_CPUS;
}
bool cpu_local_runtime_ready(void) { return ready; }
bool irq_is_enabled(void) { return mock_if; }
irq_flags_t irq_save(void) { irq_flags_t f=mock_if ? 512 : 0; mock_if=false; return f; }
void irq_latency_restore(uint64_t f) { mock_if=(f & 512)!=0; }
void irq_restore(irq_flags_t f)
{
    bool bridge=preempt_irq_restore_prepare(f);
    irq_latency_restore(f);
    if (bridge) preempt_enable(); else preempt_irq_restore_boundary(f);
}
bool interrupts_reschedule_pending(void) { return area.need_resched != 0; }
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot) { return slot==area.slot; }
bool interrupt_context_snapshot(cpu_slot_t slot, interrupt_cpu_snapshot_t *out)
{
    assert(slot==area.slot);
    *out=(interrupt_cpu_snapshot_t){.depth=irq_depth, .preempt_epilogue=epilogue};
    return true;
}
void scheduler_preempt_deferred(void)
{
    assert(!mock_if && !area.preempt_count && !irq_depth && !epilogue);
    assert(!area.exception_depth && !releasing);
    assert(!must_be_unlocked || spinlock_quiescent(must_be_unlocked));
    ++checks;
    if (misses) --misses;
    else area.need_resched=0;
}
void kpanic(const char *text)
{
    assert(expected_panic && strcmp(text, expected_panic)==0);
    assert(area.preempt_count==expected_count);
    longjmp(panic_return, 1);
}
irq_latency_lock_token_t irq_latency_lock_wait(uintptr_t lock)
{
    assert(!mock_if && lock);
    return (irq_latency_lock_token_t){.active=true};
}
void irq_latency_lock_acquired(uintptr_t lock, irq_latency_lock_token_t token)
{ assert(lock && token.active && !mock_if && area.preempt_count); }
void irq_latency_lock_ticket(uintptr_t lock, uint16_t distance)
{ (void)distance; assert(lock && area.preempt_count); }
void irq_latency_lock_released(uintptr_t lock)
{
    assert(!mock_if);
    if (releasing) {
        assert(releasing==lock && !spinlock_owned((spinlock_t *)lock));
        assert(area.preempt_count);
        releasing=0;
    }
}

static void nesting(void)
{
    preempt_disable(); assert(mock_if && preempt_count()==1);
    preempt_disable(); assert(preempt_count()==2);
    preempt_disable(); assert(preempt_count()==3);
    area.need_resched=1;
    preempt_enable(); assert(preempt_count()==2 && !checks && area.need_resched);
    preempt_enable(); assert(preempt_count()==1 && !checks && area.need_resched);
    preempt_enable(); assert(!preempt_count() && checks==1 && !area.need_resched && mock_if);
    preempt_disable(); preempt_enable(); assert(checks==1);
    irq_flags_t f=irq_save(); preempt_disable(); area.need_resched=1;
    preempt_enable(); assert(!mock_if && checks==1 && area.need_resched);
    irq_restore(f); assert(mock_if && checks==2 && !area.need_resched);
    misses=1; preempt_disable(); area.need_resched=1; preempt_enable();
    assert(checks==3 && area.need_resched && mock_if);
    preempt_check_resched(); assert(checks==4 && !area.need_resched);
    irq_depth=1; preempt_disable(); area.need_resched=1; preempt_enable();
    assert(checks==4 && area.need_resched);
    irq_depth=0; epilogue=1; preempt_check_resched(); assert(checks==4);
    epilogue=0; area.exception_depth=1; preempt_check_resched(); assert(checks==4);
    area.exception_depth=0; g_panic_in_progress=1; preempt_check_resched(); assert(checks==4);
    g_panic_in_progress=0; area.preempt_active=0; preempt_check_resched(); assert(checks==4);
    area.preempt_active=1; preempt_check_resched(); assert(checks==5);
    expected_panic="Preemption counter underflow"; expected_count=0;
    if (!setjmp(panic_return)) { preempt_enable(); assert(!"underflow accepted"); }
    expected_panic="Preemption counter overflow"; expected_count=UINT32_MAX;
    area.preempt_count=UINT32_MAX;
    if (!setjmp(panic_return)) { preempt_disable(); assert(!"overflow accepted"); }
    area.preempt_count=0; expected_panic=NULL; mock_if=true;
    ready=false; preempt_disable(); preempt_enable(); assert(!area.preempt_count);
    ready=true;
    puts("PASS counter: nesting, IF, no-request, deferred retry, IRQ/exception/panic, underflow, overflow, early boot");
}

static void wrappers(void)
{
    spinlock_t a=SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_FIRST), b=SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_SECOND); unsigned before=checks;
    spin_lock(&a); assert(mock_if && preempt_count()==1);
    spin_lock(&b); assert(preempt_count()==2);
    assert(!spin_trylock(&a) && preempt_count()==2);
    irq_flags_t unchanged=0x12345678;
    assert(!spin_trylock_irqsave(&a,&unchanged));
    assert(unchanged==0x12345678 && mock_if && preempt_count()==2);
    spin_unlock(&b); assert(preempt_count()==1);
    area.need_resched=1; must_be_unlocked=&a;
    spin_unlock(&a); assert(!preempt_count()); must_be_unlocked=NULL;
    assert(spin_trylock(&a)); assert(preempt_count()==1); spin_unlock(&a);
    irq_flags_t f=spin_lock_irqsave(&a); assert(f==512 && preempt_count()==1 && !mock_if);
    area.need_resched=1; releasing=(uintptr_t)&a;
    spin_unlock_irqrestore(&a,f);
    assert(!releasing && mock_if && !preempt_count() && checks==before+2);
    f=irq_save(); irq_flags_t held=spin_lock_irqsave(&a);
    assert(held==0 && preempt_count()==1);
    spin_unlock_irqrestore(&a,held); assert(!mock_if && !preempt_count());
    irq_restore(f);
    assert(spin_trylock_irqsave(&a,&f) && f==512 && preempt_count()==1);
    spin_unlock_irqrestore(&a,f); assert(mock_if && !preempt_count());
#ifdef HOBBYOS_TEST_CAS_DELIVERY
#if HOBBYOS_LOCK_VALIDATOR
    spinlock_init(&a);inject_irq=true;
    /* A completed interrupt owner drains to zero before the outer CAS.
     * The outer try now legitimately succeeds exactly once. */
    assert(spin_trylock(&a) && !inject_irq && mock_if && preempt_count()==1);
    assert(spinlock_owned(&a));
    spin_unlock(&a);
    assert(spinlock_quiescent(&a) && !preempt_count());
    assert(spin_trylock(&a));spin_unlock(&a);
    puts("PASS interrupted try: IRQ owner released once, outer CAS acquired without reference leak");
#endif
    spinlock_init(&a); inject_cas=true;
    assert(!spin_trylock(&a) && !inject_cas && !preempt_count());
    assert(spinlock_state(&a)==SPINLOCK_HELD);
    __atomic_store_n(&a.word,0,__ATOMIC_RELEASE); /* Release the injected word owner. */
    lock_validator_retire(&a);
    a=(spinlock_t)SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_FIRST);
#endif
    lock_validator_retire(&a);lock_validator_retire(&b);
    puts("PASS locks: nesting, busy trylock, IRQ-save, unchanged output on failure, hook before enable");
}

static spinlock_t shared=SPINLOCK_INITIALIZER(LOCK_CLASS_LOCAL_CONTENTION);
static unsigned workers_ready, release_workers;
static uint64_t shared_value;
static void *contender(void *argument)
{
    bind((unsigned)(uintptr_t)argument);
    __atomic_add_fetch(&workers_ready,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&release_workers,__ATOMIC_ACQUIRE)) { __asm__ volatile("pause"); }
    for (unsigned i=0;i<20000;++i) {
        if (i&1) spin_lock(&shared);
        else if (!spin_trylock(&shared)) { assert(!preempt_count()); continue; }
        assert(mock_if && preempt_count()==1);
        ++shared_value;
        spin_unlock(&shared); assert(!preempt_count());
    }
    unbind(); return NULL;
}
#if HOBBYOS_LOCK_VALIDATOR
static void *timing_transition(void *unused)
{
    (void)unused;bind(5);
    assert(lock_validator_timing_set(false)==LOCK_OK);
    assert(lock_validator_timing_set(true)==LOCK_OK);
    unbind();return NULL;
}
void lock_validator_host_clock_event(void)
{
    /* A different CPU changes the control while this CPU has an endpoint or
     * held lock in flight. This is event delivery, not a second algorithm. */
    pthread_t thread;
    assert(!pthread_create(&thread,NULL,timing_transition,NULL));
    assert(!pthread_join(thread,NULL));
}
static void timing_windows(void)
{
    extern uint64_t lock_validator_host_clock_reads(void);
    extern void lock_validator_host_change_on_read(void);
    lock_timing_state_t state=lock_validator_timing_state();
    assert(!state.enabled && state.generation==1 && "timing_disabled_initially");
    uint64_t reads=lock_validator_host_clock_reads();
    assert(!lock_validator_stamp().valid && lock_validator_host_clock_reads()==reads && "timing_disabled_has_no_clock_reads");
    assert(lock_validator_timing_set(true)==LOCK_OK);
    state=lock_validator_timing_state();
    assert(state.enabled && state.generation==2 && "timing_generation_advances");
    assert(lock_validator_timing_set(true)==LOCK_OK && lock_validator_timing_state().generation==2);
    irq_flags_t flags=irq_save();
    assert(lock_validator_timing_set(false)==LOCK_BAD_CONTEXT && !mock_if);irq_restore(flags);
    spinlock_t crossing=SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_THIRD);
    spin_lock(&crossing);
    assert(lock_validator_timing_set(false)==LOCK_BAD_CONTEXT && mock_if && preempt_count()==1);
    lock_validator_host_clock_event();spin_unlock(&crossing);lock_validator_retire(&crossing);
    static lock_statistics_t stats[LOCK_GRAPH_CLASSES];uint64_t sequence,pending,owned;
    assert(lock_validator_snapshot(stats,&sequence,&pending,&owned)==LOCK_OK);
    assert(!pending && !owned && stats[LOCK_CLASS_FIXTURE_THIRD].wait_valid==1 &&
           stats[LOCK_CLASS_FIXTURE_THIRD].hold_invalid==1 && !stats[LOCK_CLASS_FIXTURE_THIRD].hold_valid);
    lock_validator_host_change_on_read();
    assert(!lock_validator_stamp().valid && "timing_changed_during_endpoint");
    assert(lock_validator_timing_state().generation==6);
    assert(lock_validator_timing_set(false)==LOCK_OK);
    reads=lock_validator_host_clock_reads();
    spinlock_init_named(&crossing,LOCK_CLASS_FIXTURE_THIRD);
    spin_lock(&crossing);spin_unlock(&crossing);lock_validator_retire(&crossing);
    assert(lock_validator_host_clock_reads()==reads && "timing_disabled_has_no_clock_reads");
    assert(lock_validator_snapshot(stats,&sequence,&pending,&owned)==LOCK_OK);
    assert(stats[LOCK_CLASS_FIXTURE_THIRD].acquired==2 && stats[LOCK_CLASS_FIXTURE_THIRD].released==2 &&
           stats[LOCK_CLASS_FIXTURE_THIRD].wait_valid==1 && stats[LOCK_CLASS_FIXTURE_THIRD].wait_unavailable==1 &&
           stats[LOCK_CLASS_FIXTURE_THIRD].hold_invalid==1 && stats[LOCK_CLASS_FIXTURE_THIRD].hold_unavailable==1);
    assert(lock_validator_timing_set(true)==LOCK_OK && lock_validator_timing_state().generation==8);
    puts("PASS timing windows: no disabled clock reads, generation, in-flight exclusion, context, continuous counts");
}
#endif
int main(void)
{
    bind(0);
#ifdef HOBBYOS_TEST_TIMING_EXHAUSTION
    assert(!lock_validator_timing_state().enabled && lock_validator_timing_state().generation==(UINT64_MAX>>1));
    assert(lock_validator_timing_set(true)==LOCK_COUNTER_OVERFLOW && !lock_validator_timing_state().enabled && mock_if);
    unbind();puts("PASS timing collection generation exhaustion rejected before publication");return 0;
#endif
    nesting(); wrappers();
#if HOBBYOS_LOCK_VALIDATOR
    timing_windows();
    extern void lock_validator_host_geometry(bool);
    lock_validator_host_geometry(false);
    assert(!lock_validator_stamp().valid);
    spinlock_t unavailable=SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_THIRD);
    spin_lock(&unavailable);spin_unlock(&unavailable);lock_validator_retire(&unavailable);
    lock_validator_host_geometry(true);
#endif
    pthread_t threads[4];
    for (unsigned i=0;i<4;++i) assert(!pthread_create(&threads[i],NULL,contender,(void *)(uintptr_t)(i+1)));
    while (__atomic_load_n(&workers_ready,__ATOMIC_ACQUIRE)!=4) { __asm__ volatile("pause"); }
    __atomic_store_n(&release_workers,1,__ATOMIC_RELEASE);
    for (unsigned i=0;i<4;++i) assert(!pthread_join(threads[i],NULL));
    assert(shared_value>=40000 && shared_value<=80000 && !spinlock_owned(&shared));
    assert(spinlock_quiescent(&shared));
#if HOBBYOS_LOCK_VALIDATOR
    static lock_statistics_t stats[LOCK_GRAPH_CLASSES];uint64_t sequence,pending,owned;
    assert(lock_validator_snapshot(stats,&sequence,&pending,&owned)==LOCK_OK);
    assert(!pending && !owned && stats[LOCK_CLASS_LOCAL_CONTENTION].acquired==shared_value);
    assert(stats[LOCK_CLASS_LOCAL_CONTENTION].released==shared_value);
    assert(stats[LOCK_CLASS_LOCAL_CONTENTION].contended>0);
#endif
    unbind(); puts("PASS concurrent actual queued lock: four independent GS areas, balanced references, complete release");
    return 0;
}
