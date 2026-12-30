#include "lock_validator.h"
#if HOBBYOS_LOCK_VALIDATOR
#include "spinlock.h"
#include "preempt.h"
#include "irq_latency_boundary.h"
#include "clocksource.h"
#include "panic.h"
#include "../smp/cpu_local.h"
#include "../drivers/serial.h"
#include "../timer/hpet.h"
#include "../libc/string.h"

static lock_graph_t g_lock_graph;
static struct {
    uint64_t irq_sequence, active_irq[16];
    uint32_t irq_depth, exception_depth, exception_vector;
    uint8_t active_vector[16];
} g_lock_context[LOCK_GRAPH_CONTEXTS];
static uint32_t g_exception_users;
static uint32_t g_classes_ready;
/* Generation one starts disabled. Only timestamps are opt-in: dependency,
 * ownership and exact acquisition/dispute counts remain continuously active. */
static uint64_t g_timing_state = 2;
extern volatile int g_panic_in_progress;

_Static_assert(LOCK_CLASS_COUNT < LOCK_GRAPH_CLASSES, "Declared classes fit the bounded graph");
#define CLASS_NAME(symbol, text) [LOCK_CLASS_##symbol] = text,
static const char *const g_class_names[LOCK_CLASS_COUNT] = { LOCK_CLASS_TABLE(CLASS_NAME) };
#undef CLASS_NAME

const char *lock_validator_class_name(uint32_t cls)
{
    return cls < LOCK_CLASS_COUNT ? g_class_names[cls] : "invalid-class";
}

static void check(lock_error_t e)
{
    if (e != LOCK_OK) kpanic("LOCK: dependency validation failed");
}

/* No reschedule: the caller's local identity stays protected until all metadata
 * and existing observers finish. The observer profile retains its boundaries. */
static void restore(uint64_t flags)
{
#if defined(HOBBYOS_IRQ_LATENCY) && HOBBYOS_IRQ_LATENCY
    irq_latency_restore(flags);
#else
    __asm__ volatile("pushq %0; popfq" :: "r"(flags) : "memory", "cc");
#endif
}

static uint32_t slot(void)
{
    if (cpu_local_access_ready()) return cpu_local_slot_raw();
    if (cpu_local_runtime_ready()) kpanic("LOCK: unavailable runtime CPU identity");
    cpu_slot_t cpu;
    if (cpu_local_emergency_slot(&cpu)) return cpu;
    if (!g_cpu_count) return HOBBYOS_MAX_CPUS; /* BSP only, before topology. */
    kpanic("LOCK: unknown bootstrap CPU identity");
}

void lock_validator_context_guard(void)
{
    if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) panic_halt_secondary();
    if (__atomic_load_n(&g_exception_users, __ATOMIC_ACQUIRE)) {
        /* This guard precedes preempt_disable(). Stabilize the independent
         * lookup through the local read; GS may itself be untrustworthy. */
        uint64_t flags = irq_save();
        cpu_slot_t cpu;
        if (!cpu_local_emergency_slot(&cpu)) cpu = HOBBYOS_MAX_CPUS;
        if (g_lock_context[cpu].exception_depth)
            kpanic("LOCK: unsupported exception or NMI lock operation");
        restore(flags);
    }
}

static lock_context_t context(uint64_t flags)
{
    lock_validator_context_guard();
    uint32_t cpu = slot();
    if (cpu >= LOCK_GRAPH_CONTEXTS) kpanic("LOCK: invalid CPU slot");
    lock_context_t c = {.cpu=cpu, .enabled=(flags & 512u)!=0};
    if (cpu < HOBBYOS_MAX_CPUS) {
        const cpu_local_t *area = cpu_local_remote(cpu);
        if (area) c.apic = area->apic_id;
        else if (!cpu_local_runtime_ready() && cpu < g_cpu_count &&
                 g_cpus[cpu].slot == cpu)
            c.apic = g_cpus[cpu].apic_id;
        else kpanic("LOCK: missing bound CPU storage");
        scheduler_lock_validator_identity(cpu,&c.task,&c.lifecycle);
    }
    c.depth = g_lock_context[cpu].irq_depth;
    c.irq = c.depth != 0;
    if (c.depth) {
        c.interrupt = g_lock_context[cpu].active_irq[c.depth-1];
        c.vector = g_lock_context[cpu].active_vector[c.depth-1];
    }
    return c;
}

static void classes(void)
{
    /* Called with IRQs masked. Bootstrap prepares once before AP launch. A
     * concurrent first user cannot observe a partially published class set. */
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(&g_classes_ready,&expected,1,false,
                                    __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
        for (uint32_t i=1;i<LOCK_CLASS_COUNT;++i) check(lock_graph_class(&g_lock_graph,i));
        __atomic_store_n(&g_classes_ready,2,__ATOMIC_RELEASE);
    } else while (__atomic_load_n(&g_classes_ready,__ATOMIC_ACQUIRE)!=2)
        __asm__ volatile("pause" ::: "memory");
}

void lock_validator_initialize(spinlock_t *lock, lock_class_t cls)
{
    lock_validator_context_guard(); uint64_t flags=irq_save();
    if (!lock || cls<=LOCK_CLASS_UNCLASSIFIED || cls>=LOCK_CLASS_COUNT)
        kpanic("LOCK: explicit logical class required");
    classes(); uint64_t generation;lock_context_t c=context(flags);
    check(lock_graph_register_context(&g_lock_graph,(uintptr_t)lock,cls,&generation,
                                      &c,(uintptr_t)__builtin_return_address(0)));
    /* Graph admission catches live owners and attempts, including users
     * that have not touched the word. Also reject residual queue state. */
    if (!spinlock_quiescent(lock)) kpanic("LOCK: live queue on initialization");
    lock->validator_class=cls; lock->validator_generation=generation;
    __atomic_store_n(&lock->word, 0, __ATOMIC_RELAXED);
    restore(flags);
}

void lock_validator_retire(spinlock_t *lock)
{
    lock_validator_context_guard();uint64_t flags=irq_save();
    if (lock->validator_generation)
        check(lock_graph_retire(&g_lock_graph,(uintptr_t)lock,lock->validator_generation));
    if (!spinlock_quiescent(lock)) kpanic("LOCK: live queue on retirement");
    lock->validator_generation=0;lock->validator_class=LOCK_CLASS_UNCLASSIFIED;
    restore(flags);
}

void lock_validator_task_identity(spinlock_t *lock, uint64_t task, uint64_t lifecycle)
{
    lock_validator_context_guard(); uint64_t flags = irq_save();
    check(lock_graph_task_identity(&g_lock_graph, (uintptr_t)lock,
                                  lock->validator_generation, task, lifecycle));
    restore(flags);
}

void lock_validator_runqueue_identity(spinlock_t *lock, uint32_t slot)
{
    lock_validator_context_guard(); uint64_t flags = irq_save();
    check(lock_graph_runqueue_identity(&g_lock_graph, (uintptr_t)lock,
                                      lock->validator_generation, slot));
    restore(flags);
}

void lock_validator_retire_range(uintptr_t address,size_t bytes)
{
    lock_validator_context_guard();uint64_t flags=irq_save();
    check(lock_graph_retire_range(&g_lock_graph,address,bytes));restore(flags);
}

lock_validation_token_t lock_validator_begin(spinlock_t *lock,bool try_only,uintptr_t origin)
{
    uint64_t flags=irq_save();lock_context_t c=context(flags);
    if (!__atomic_load_n(&lock->validator_generation,__ATOMIC_ACQUIRE)) {
        if (!lock->validator_class) kpanic("LOCK: unclassified zero-initialized lock");
        classes();uint64_t generation;
        check(lock_graph_ensure(&g_lock_graph,(uintptr_t)lock,lock->validator_class,&generation));
        __atomic_store_n(&lock->validator_generation,generation,__ATOMIC_RELEASE);
    }
    lock_validation_token_t token={0};
    check(lock_graph_begin(&g_lock_graph,(uintptr_t)lock,lock->validator_generation,lock->validator_class,
                           &c,origin,try_only,&token.attempt));
    restore(flags);return token;
}

lock_timing_state_t lock_validator_timing_state(void)
{
    uint64_t state=__atomic_load_n(&g_timing_state,__ATOMIC_ACQUIRE);
    return (lock_timing_state_t){.generation=state>>1,.enabled=(state&1u)!=0};
}

lock_error_t lock_validator_timing_set(bool enabled)
{
    lock_validator_context_guard();uint64_t flags=irq_save();
    lock_context_t c=context(flags);
    if (!cpu_local_runtime_ready() || c.irq || !c.enabled || preempt_count()) {
        restore(flags);return LOCK_BAD_CONTEXT;
    }
    uint64_t state=__atomic_load_n(&g_timing_state,__ATOMIC_ACQUIRE);
    for (;;) {
        if (((state&1u)!=0)==enabled) { restore(flags);return LOCK_OK; }
        if ((state>>1)==(UINT64_MAX>>1)) { restore(flags);return LOCK_COUNTER_OVERFLOW; }
        uint64_t next=((state>>1)+1u)*2u+(enabled?1u:0u);
        if (__atomic_compare_exchange_n(&g_timing_state,&state,next,false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            restore(flags);return LOCK_OK;
        }
    }
}

lock_stamp_t lock_validator_stamp(void)
{
    uint64_t state=__atomic_load_n(&g_timing_state,__ATOMIC_ACQUIRE);
    if (!(state&1u)) return (lock_stamp_t){0};
    lock_stamp_t s={0};uint64_t flags=irq_save();
    s.collection=state>>1;
    if (!cpu_local_runtime_ready()) { restore(flags);return s; }
    /* The existing 32-bit HPET extension takes a public lock. KVM/TSC reference
     * validation can also reach HPET. Neither path is admissible from a lock
     * hook on that geometry; keep counts and mark its time unavailable. */
    hpet_counter_stats_t geometry;
    hpet_counter_stats_snapshot(&geometry);
    if (geometry.counter_width_bits != 64 ||
        geometry.read_mode != HPET_COUNTER_READ_SPLIT64_STABLE) { restore(flags);return s; }
    uint32_t cpu=slot();s.cpu=cpu;s.source=clocksource_current();s.epoch=clocksource_epoch();
    if (s.source==CLOCKSOURCE_KVM || s.source==CLOCKSOURCE_TSC) {
        clocksource_sample_t sample;
        if (clocksource_read_local(cpu,&sample) && sample.cpu==cpu &&
            sample.source==s.source && sample.epoch==s.epoch) {s.ns=sample.ns;s.valid=true;}
    } else if (s.source==CLOCKSOURCE_HPET) {
        hpet_clock_sample_t sample;
        if (hpet_read_clock_sample(&sample) && sample.valid) {s.ns=sample.ns;s.valid=true;}
    }
    /* A concurrent stop/start never lends a new window to an old endpoint.
     * Provider epoch and collection generation remain separate identities. */
    if (__atomic_load_n(&g_timing_state,__ATOMIC_ACQUIRE)!=state) s.valid=false;
    restore(flags);return s;
}

#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
unsigned lock_validator_sample_divisor(void)
{
    return clocksource_current() == CLOCKSOURCE_HPET ? 64u : 1u;
}

lock_stamp_t lock_validator_attempt_stamp(uint64_t sequence)
{
    /* One selection for all three endpoints, including the release of a
     * transferred lock. HPET uses three MMIO reads per stamp, including
     * one stamp under the validator gate. Never extrapolate these samples.
     * The graph still counts and validates every operation. */
    if (!lock_validator_timing_state().enabled) return (lock_stamp_t){0};
    uint64_t mixed = sequence * UINT64_C(0x9e3779b97f4a7c15);
    if (lock_validator_sample_divisor() == 64 && (mixed >> 58))
        return (lock_stamp_t){0};
    return lock_validator_stamp();
}
#endif

void lock_validator_acquired(lock_validation_token_t token,bool success,bool contended,lock_stamp_t after)
{
    uint64_t flags=irq_save();lock_context_t c=context(flags);
    check(lock_graph_acquired(&g_lock_graph,token.attempt,&c,success,contended,token.before,after));restore(flags);
}

lock_release_token_t lock_validator_release_prepare(spinlock_t *lock)
{
    uint64_t flags=irq_save();lock_context_t c=context(flags);
    lock_release_token_t token={.flags=flags,.cpu=c.cpu};
    check(lock_graph_release_prepare(&g_lock_graph,(uintptr_t)lock,lock->validator_generation,&c,&token.entry));
    /* release_prepare retains the graph gate and excludes local IRQs. */
    lock_stamp_t now=lock_validator_attempt_stamp(
        lock_graph_held(&g_lock_graph,c.cpu,token.entry)->sequence);
    check(lock_graph_release_sample(&g_lock_graph,c.cpu,token.entry,now));
    return token;
}

void lock_validator_release_finish(lock_release_token_t token)
{
    lock_graph_release_finish(&g_lock_graph,token.cpu,token.entry);restore(token.flags);
}

void lock_validator_irqs_enabling(uint64_t flags)
{
    if (!(flags&512u) || __atomic_load_n(&g_panic_in_progress,__ATOMIC_ACQUIRE)) return;
    uint64_t saved=irq_save();
    lock_validator_context_guard();
    uint32_t cpu=slot();
    /* IRQ-masked local count cannot change underneath this read. An empty
     * collection has no live ownership whose enabled usage needs publication. */
    if (g_lock_graph.count[cpu]) {
        lock_context_t c=context(saved);
        check(lock_graph_enable_irqs(&g_lock_graph,&c));
    }
    restore(saved);
}

void lock_validator_irq_enter(uint8_t vector)
{
    uint32_t cpu=slot();
    if (g_lock_context[cpu].irq_depth==16 || g_lock_context[cpu].irq_sequence==UINT64_MAX)
        kpanic("LOCK: IRQ context capacity exhausted");
    g_lock_context[cpu].active_vector[g_lock_context[cpu].irq_depth]=vector;
    g_lock_context[cpu].active_irq[g_lock_context[cpu].irq_depth++]=++g_lock_context[cpu].irq_sequence;
#ifdef HOBBYOS_SELFTEST
    extern void lockdiag_irq_probe(uint8_t);
    lockdiag_irq_probe(vector);
#endif
}

void lock_validator_irq_exit(void)
{
    uint32_t cpu=slot();uint32_t depth=g_lock_context[cpu].irq_depth;
    if (!depth) kpanic("LOCK: IRQ context underflow");
    /* All mutations are IRQ-masked and local; the graph still validates each
     * release. Returning with this IRQ's held/pending entry is forbidden. */
    for(uint32_t i=0;i<g_lock_graph.count[cpu];++i)
        if(lock_graph_held(&g_lock_graph,cpu,i)->context.depth==depth)
            kpanic("LOCK: IRQ returned with live lock ownership");
    --g_lock_context[cpu].irq_depth;
}

void lock_validator_exception_enter(uint8_t vector)
{
    cpu_slot_t cpu;if(!cpu_local_emergency_slot(&cpu))cpu=HOBBYOS_MAX_CPUS;
    __atomic_add_fetch(&g_exception_users,1,__ATOMIC_ACQ_REL);
    ++g_lock_context[cpu].exception_depth;g_lock_context[cpu].exception_vector=vector;
}
void lock_validator_exception_exit(void)
{
    cpu_slot_t cpu;if(!cpu_local_emergency_slot(&cpu))cpu=HOBBYOS_MAX_CPUS;
    if(!g_lock_context[cpu].exception_depth)kpanic("LOCK: exception context underflow");
    --g_lock_context[cpu].exception_depth;__atomic_sub_fetch(&g_exception_users,1,__ATOMIC_RELEASE);
}

void lock_validator_handoff_begin(spinlock_t *lock,uint64_t sequence)
{
    uint64_t flags=irq_save();lock_context_t c=context(flags);
    check(lock_graph_transfer_begin(&g_lock_graph,(uintptr_t)lock,&c,sequence));restore(flags);
}
void lock_validator_task_try_begin(spinlock_t *queue, spinlock_t *first, spinlock_t *second)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_task_try_begin(&g_lock_graph, (uintptr_t)queue,
                                   (uintptr_t)first, (uintptr_t)second, &c));
    restore(flags);
}
void lock_validator_task_try_end(spinlock_t *queue)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_task_try_end(&g_lock_graph, (uintptr_t)queue, &c));
    restore(flags);
}
void lock_validator_task_handoff_begin(const lock_task_handoff_t *set, uint64_t sequence)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_task_transfer_begin(&g_lock_graph,set,&c,sequence));restore(flags);
}
void lock_validator_runqueue_try_begin(const lock_runqueue_identity_t *queues,
    uint32_t count, spinlock_t *first, spinlock_t *second)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_runqueue_try_begin(&g_lock_graph, queues, count,
        (uintptr_t)first, (uintptr_t)second, &c));
    restore(flags);
}
void lock_validator_runqueue_try_end(spinlock_t *local)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_runqueue_try_end(&g_lock_graph, (uintptr_t)local, &c));
    restore(flags);
}
void lock_validator_runqueue_handoff_begin(const lock_runqueue_handoff_t *set,
    uint64_t sequence)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_runqueue_transfer_begin(&g_lock_graph, set, &c, sequence));
    restore(flags);
}
void lock_validator_runqueue_handoff_finish(const lock_runqueue_handoff_t *set,
    uint64_t sequence, bool abort)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_runqueue_transfer_finish(&g_lock_graph, set, &c, sequence, abort));
    restore(flags);
}
void lock_validator_task_handoff_finish(const lock_task_handoff_t *set, uint64_t sequence, bool abort)
{
    uint64_t flags=irq_save(); lock_context_t c=context(flags);
    check(lock_graph_task_transfer_finish(&g_lock_graph,set,&c,sequence,abort));restore(flags);
}
void lock_validator_handoff_finish(spinlock_t *lock,uint64_t sequence,uint64_t next,uint64_t lifecycle)
{
    uint64_t flags=irq_save();lock_context_t c=context(flags);
    check(lock_graph_transfer_finish(&g_lock_graph,(uintptr_t)lock,&c,sequence,next,lifecycle));restore(flags);
}
void lock_validator_handoff_abort(spinlock_t *lock,uint64_t sequence)
{
    uint64_t flags=irq_save();lock_context_t c=context(flags);
    /* Existing terminal scheduler diagnostics release only a verified physical
     * owner. No context switch or ownership reassignment follows this abort. */
    check(lock_graph_transfer_finish(&g_lock_graph,(uintptr_t)lock,&c,sequence,c.task,c.lifecycle));restore(flags);
}

lock_error_t lock_validator_snapshot(lock_statistics_t *out,uint64_t *seq,uint64_t *pending,uint64_t *owned)
{
    lock_validator_context_guard();uint64_t flags=irq_save();
    lock_error_t e=lock_graph_snapshot(&g_lock_graph,out,LOCK_GRAPH_CLASSES,seq,pending,owned);
    restore(flags);return e;
}

lock_error_t lock_validator_local_count(lock_context_t *out,uint32_t *held,uint32_t *pending,uint64_t *seq)
{
    lock_validator_context_guard();uint64_t flags=irq_save();
    lock_context_t c=context(flags);
    lock_error_t error=lock_graph_local_count(&g_lock_graph,&c,held,pending,seq);
    if(out)*out=c;
    restore(flags);return error;
}

void lock_validator_panic_report(void)
{
    if (!__atomic_load_n(&g_lock_graph.failure.error, __ATOMIC_ACQUIRE)) return;
    const lock_failure_t *f=&g_lock_graph.failure;char line[384];
    int n=ksnprintf(line,sizeof(line),"[LOCK_VALIDATOR][FAILURE] error=%u cpu=%u apic=%u task=%llu lifecycle=%llu irq=%u depth=%u vector=%u from=%u to=%u address=0x%llx generation=%llu sequence=%llu held=%u origin=0x%llx\n",
        f->error,f->cpu,f->context.apic,(unsigned long long)f->context.task,(unsigned long long)f->context.lifecycle,
        f->context.irq,f->context.depth,f->context.vector,f->from,f->to,(unsigned long long)f->address,
        (unsigned long long)f->generation,(unsigned long long)f->sequence,f->held_count,(unsigned long long)f->origin);
    if(n>0&&(size_t)n<sizeof(line))serial_write_all(line);
    for(uint32_t i=0;i<f->held_count;++i){const lock_held_t *h=&f->held[i];
        /* Every graph mutation checks the frozen error while holding the gate.
         * A prior successful release finishes before that error can publish.
         * These instance identities therefore remain stable during the dump. */
        const lock_instance_t *instance=&g_lock_graph.instances[h->instance];
        n=ksnprintf(line,sizeof(line),"[LOCK_VALIDATOR][HELD] index=%u instance=%u class=%u address=0x%llx generation=%llu state=%u cpu=%u apic=%u task=%llu lifecycle=%llu irq=%u depth=%u sequence=%llu origin=0x%llx\n",i,h->instance,
            instance->class_id,(unsigned long long)instance->address,
            (unsigned long long)h->generation,h->state,h->context.cpu,h->context.apic,
            (unsigned long long)h->context.task,(unsigned long long)h->context.lifecycle,
            h->context.irq,h->context.depth,(unsigned long long)h->sequence,(unsigned long long)h->origin);
        if(n>0&&(size_t)n<sizeof(line))serial_write_all(line);
    }
}
#endif
