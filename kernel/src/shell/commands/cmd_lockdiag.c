#include "cmd_lockdiag.h"
#include "../../core/spinlock.h"
#include "../../core/preempt.h"
#include "../../core/panic.h"
#include "../../core/interrupt_vectors.h"
#include "../../core/clock.h"
#include "../../smp/cpu_local.h"
#include "../../drivers/serial.h"
#include "../../libc/string.h"
#if HOBBYOS_LOCK_VALIDATOR && defined(HOBBYOS_SELFTEST)
static uint32_t g_busy;
static uint32_t g_irq_armed, g_irq_complete, g_irq_cpu;
static spinlock_t g_first=SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_FIRST);
static spinlock_t g_second=SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_SECOND);
static spinlock_t g_instances[2]={SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_INSTANCES),SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_INSTANCES)};
static lock_statistics_t g_before[LOCK_GRAPH_CLASSES],g_after[LOCK_GRAPH_CLASSES];
static uint32_t g_order[LOCK_CLASS_COUNT];

typedef struct {
    lock_context_t context;
    uint64_t sequence;
    uint32_t count, held, pending, first_owned, second_owned;
    uint64_t first_generation, second_generation;
    bool enabled;
} local_observation_t;
static local_observation_t g_observations[6];
static void observe(uint32_t index)
{
    local_observation_t *row=&g_observations[index];
    uint64_t flags=irq_save();
    row->count=preempt_count();row->enabled=(flags&512u)!=0;
    row->first_owned=spinlock_owned(&g_first);row->second_owned=spinlock_owned(&g_second);
    row->first_generation=g_first.validator_generation;row->second_generation=g_second.validator_generation;
    if(lock_validator_local_count(&row->context,&row->held,&row->pending,&row->sequence)!=LOCK_OK)
        kpanic("LOCK: local observation rejected");
    irq_restore(flags);
}
static void emit_observations(void)
{
    char line[512];
    for(uint32_t i=0;i<6;++i){const local_observation_t *r=&g_observations[i];
        int n=ksnprintf(line,sizeof(line),"[LOCK_VALIDATOR][LOCAL] index=%u slot=%u apic=%u task=%llu lifecycle=%llu irq=%u depth=%u count=%u if=%u held=%u pending=%u sequence=%llu first=0x%llx first_generation=%llu first_owned=%u second=0x%llx second_generation=%llu second_owned=%u\n",
            i,r->context.cpu,r->context.apic,(unsigned long long)r->context.task,
            (unsigned long long)r->context.lifecycle,r->context.irq,r->context.depth,
            r->count,r->enabled,r->held,r->pending,(unsigned long long)r->sequence,
            (unsigned long long)(uintptr_t)&g_first,(unsigned long long)r->first_generation,r->first_owned,
            (unsigned long long)(uintptr_t)&g_second,(unsigned long long)r->second_generation,r->second_owned);
        if(n<0||(size_t)n>=sizeof(line))kpanic("LOCK: local observation truncated");
        serial_write_all(line);
    }
}

/* A single armed real LAPIC delivery, only in an owned destructive fixture.
 * No software interrupt is represented as asynchronous hardware evidence. */
void lockdiag_irq_probe(uint8_t vector)
{
    if (vector != INT_VECTOR_LAPIC_TIMER ||
        !__atomic_load_n(&g_irq_armed, __ATOMIC_ACQUIRE) ||
        cpu_local_slot_raw() != g_irq_cpu) return;
    uint32_t expected = 1;
    if (!__atomic_compare_exchange_n(&g_irq_armed, &expected, 0, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    spin_lock(&g_first);
    spin_unlock(&g_first);
    __atomic_store_n(&g_irq_complete, 1, __ATOMIC_RELEASE);
}

static int irq_fault(bool enable_held)
{
    panic_config(PANIC_ACTION_HALT,0);
    serial_write_all(enable_held ? "[LOCK_VALIDATOR][FIXTURE] kind=irq-enable source=lapic\n" :
                                  "[LOCK_VALIDATOR][FIXTURE] kind=irq-use source=lapic\n");
    preempt_disable();
    if (!enable_held) spin_lock(&g_first);
    uint64_t flags = irq_save();
    g_irq_cpu = cpu_local_slot_raw();
    __atomic_store_n(&g_irq_complete,0,__ATOMIC_RELEASE);
    __atomic_store_n(&g_irq_armed,1,__ATOMIC_RELEASE);
    irq_restore(flags);
    uint64_t start = clock_monotonic_ns();
    while (!__atomic_load_n(&g_irq_complete,__ATOMIC_ACQUIRE) &&
           clock_monotonic_ns()-start < 1000000000ull) spin_cpu_relax();
    if (enable_held && __atomic_load_n(&g_irq_complete,__ATOMIC_ACQUIRE)) {
        flags = spin_lock_irqsave(&g_first);
        /* Rejected before IF becomes one, while the real lock remains owned. */
        irq_restore(flags);
    }
    kpanic("LOCK: IRQ fixture did not reach its required rejection");
}

static bool snapshot(lock_statistics_t *out,uint64_t *seq,uint64_t *pending,uint64_t *owned)
{
    return lock_validator_snapshot(out,seq,pending,owned)==LOCK_OK;
}
static int statistics(void)
{
    uint64_t seq,pending,owned;char line[768];
    /* Command serialization keeps the collection control stable while the
     * graph snapshot is copied. Other CPUs continue normal lock activity. */
    lock_timing_state_t timing=lock_validator_timing_state();
    if(!snapshot(g_after,&seq,&pending,&owned))return 1;
    int n=ksnprintf(line,sizeof(line),"[LOCK_STAT][SNAPSHOT] sequence=%llu epoch=boot pending=%llu owned=%llu classes=%u unit=ns authority=diagnostic reset=none timing=%s collection=%llu\n",
        (unsigned long long)seq,(unsigned long long)pending,(unsigned long long)owned,LOCK_CLASS_COUNT-1,
        timing.enabled?"enabled":"disabled",(unsigned long long)timing.generation);
    if(n<0||(size_t)n>=sizeof(line))return 1;
        serial_write_all(line);
    for(uint32_t i=1;i<LOCK_CLASS_COUNT;++i)g_order[i-1]=i;
    for(uint32_t i=1;i<LOCK_CLASS_COUNT-1;++i){uint32_t key=g_order[i],j=i;
        while(j&&(g_after[g_order[j-1]].wait_total<g_after[key].wait_total ||
            (g_after[g_order[j-1]].wait_total==g_after[key].wait_total&&g_order[j-1]>key))){g_order[j]=g_order[j-1];--j;}
        g_order[j]=key;
    }
    for(uint32_t i=0;i<LOCK_CLASS_COUNT-1;++i){uint32_t id=g_order[i];const lock_statistics_t *s=&g_after[id];
        n=ksnprintf(line,sizeof(line),"[LOCK_STAT][CLASS] id=%u name=%s attempts=%llu acquired=%llu released=%llu contended=%llu try_failed=%llu pending=%llu owned=%llu wait_total=%llu wait_max=%llu hold_max=%llu wait_valid=%llu wait_invalid=%llu wait_unavailable=%llu hold_valid=%llu hold_invalid=%llu hold_unavailable=%llu wait_state=%s hold_state=%s\n",
            id,lock_validator_class_name(id),(unsigned long long)s->attempts,(unsigned long long)s->acquired,
            (unsigned long long)s->released,(unsigned long long)s->contended,(unsigned long long)s->try_failed,
            (unsigned long long)s->pending,(unsigned long long)s->owned,(unsigned long long)s->wait_total,(unsigned long long)s->wait_max,(unsigned long long)s->hold_max,
            (unsigned long long)s->wait_valid,(unsigned long long)s->wait_invalid,(unsigned long long)s->wait_unavailable,
            (unsigned long long)s->hold_valid,(unsigned long long)s->hold_invalid,(unsigned long long)s->hold_unavailable,
            s->wait_valid?"measured":"unavailable",s->hold_valid?"measured":"unavailable");
        if(n<0||(size_t)n>=sizeof(line))return 1;
        serial_write_all(line);
    }
    serial_write_all("[LOCK_STAT][END] status=PASS snapshot=copy-only comparison=NOT_AUTHORITATIVE\n");return 0;
}
static int timing_control(bool enabled)
{
    if(lock_validator_timing_set(enabled)!=LOCK_OK)return 1;
    lock_timing_state_t timing=lock_validator_timing_state();char line[192];
    int n=ksnprintf(line,sizeof(line),"[LOCK_STAT][TIMING] enabled=%u collection=%llu validation=enabled counts=continuous reset=none\n",
        timing.enabled,(unsigned long long)timing.generation);
    if(n<0||(size_t)n>=sizeof(line))return 1;
    serial_write_all(line);return timing.enabled==enabled?0:1;
}
static int positive(void)
{
    if(!irq_is_enabled()||preempt_count())return 1;
    uint64_t seq,pending,owned;
    if(!snapshot(g_before,&seq,&pending,&owned))return 1;
    spin_lock(&g_first);observe(0);spin_lock(&g_second);observe(1);
    bool ok=preempt_count()==2&&irq_is_enabled();
    spin_unlock(&g_first);observe(2);ok=ok&&preempt_count()==1;
    irq_flags_t untouched=0xabc;
    ok=ok&&!spin_trylock_irqsave(&g_second,&untouched)&&untouched==0xabc&&irq_is_enabled()&&preempt_count()==1;
    observe(3);
    bool got=spin_trylock(&g_first);ok=ok&&got&&preempt_count()==2;
    observe(4);
    if(got)spin_unlock(&g_first);
    spin_unlock(&g_second);observe(5);
    spin_lock(&g_instances[0]);spin_lock(&g_instances[1]);
    spin_unlock(&g_instances[0]);spin_unlock(&g_instances[1]);
    ok=ok&&preempt_count()==0&&irq_is_enabled();
    if(!snapshot(g_after,&seq,&pending,&owned))return 1;
    const lock_statistics_t *a=&g_after[LOCK_CLASS_FIXTURE_FIRST],*b=&g_after[LOCK_CLASS_FIXTURE_SECOND];
    const lock_statistics_t *p=&g_before[LOCK_CLASS_FIXTURE_FIRST],*q=&g_before[LOCK_CLASS_FIXTURE_SECOND];
    ok=ok&&a->attempts-p->attempts==2&&a->acquired-p->acquired==2&&a->released-p->released==2&&
        b->attempts-q->attempts==2&&b->acquired-q->acquired==1&&b->released-q->released==1&&b->try_failed-q->try_failed==1;
    emit_observations();
    serial_write_all(ok?"[LOCK_VALIDATOR][CHECK] PASS non_lifo=1 failed_try=1 nonblocking_reverse=1 ordered_instances=1 count=0 if=1\n":"[LOCK_VALIDATOR][CHECK] FAIL\n");return ok?0:1;
}
int cmd_lockdiag(int argc,char **argv)
{
    if(argc!=2)return 2;
    uint32_t expected=0;
    if(!__atomic_compare_exchange_n(&g_busy,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return 1;
    int result=2;
    if(!strcmp(argv[1],"check"))result=positive();
    else if(!strcmp(argv[1],"stats"))result=statistics();
    else if(!strcmp(argv[1],"timing-on"))result=timing_control(true);
    else if(!strcmp(argv[1],"timing-off"))result=timing_control(false);
    else if(!strcmp(argv[1],"irq-use"))result=irq_fault(false);
    else if(!strcmp(argv[1],"irq-enable"))result=irq_fault(true);
    else if(!strcmp(argv[1],"cycle")){
        panic_config(PANIC_ACTION_HALT,0);spin_lock(&g_first);spin_lock(&g_second);spin_unlock(&g_second);spin_unlock(&g_first);
        spin_lock(&g_second);spin_lock(&g_first);result=1;
    }else if(!strcmp(argv[1],"recursive")){
        panic_config(PANIC_ACTION_HALT,0);spin_lock(&g_first);spin_lock(&g_first);result=1;
    }else if(!strcmp(argv[1],"instance-order")){
        panic_config(PANIC_ACTION_HALT,0);spin_lock(&g_instances[1]);spin_lock(&g_instances[0]);result=1;
    }else if(!strcmp(argv[1],"live-reinit")){
        panic_config(PANIC_ACTION_HALT,0);spin_lock(&g_first);spinlock_init_named(&g_first,LOCK_CLASS_FIXTURE_FIRST);result=1;
    }else if(!strcmp(argv[1],"double-unlock")){
        panic_config(PANIC_ACTION_HALT,0);spin_lock(&g_first);spin_unlock(&g_first);spin_unlock(&g_first);result=1;
    }
    __atomic_store_n(&g_busy,0,__ATOMIC_RELEASE);return result;
}
#endif
