#include "rcu_internal.h"
#include "preempt.h"
#include "spinlock.h"
#include "panic.h"

typedef struct {
    uint64_t ack, sections, interrupt_sections;
    uint32_t depth, irq_depth, slot, apic;
} __attribute__((aligned(128))) rcu_reader_t;

typedef struct {
    rcu_head_t *first, *last;
    uint64_t leases, submitted, completed, refused;
    uint32_t reserved, queued, running;
} rcu_queue_t;

static rcu_reader_t readers[HOBBYOS_MAX_CPUS];
static rcu_queue_t queues[HOBBYOS_MAX_CPUS];
static spinlock_t coordinator = SPINLOCK_INITIALIZER(LOCK_CLASS_RCU);
static uint32_t participants, slots, cursor, reservations;
static bool online, parked, warned;
static uint64_t announced, requested, completed, started_ns, warnings;

#define SAMPLE(field) __atomic_load_n(&(field), __ATOMIC_RELAXED)
#define LOCAL_STORE(field, value) __atomic_store_n(&(field), (value), __ATOMIC_RELAXED)

bool rcu_start(const uint32_t *apics, uint32_t count)
{
    if (!apics || !count || count>HOBBYOS_MAX_CPUS || online) return false;
    for (uint32_t i=0;i<count;i++)
        for (uint32_t j=0;j<i;j++)
            if (apics[i]==apics[j]) return false;
    spinlock_init_named(&coordinator, LOCK_CLASS_RCU);
    for (uint32_t i=0;i<count;i++) {
        readers[i].slot=i;
        readers[i].apic=apics[i];
    }
    slots=count;
    participants=smp_low_mask(count);
    __atomic_store_n(&online,true,__ATOMIC_RELEASE);
    return true;
}

static rcu_reader_t *local_reader(bool *in_irq)
{
    uint32_t slot, apic;
    if (!__atomic_load_n(&online,__ATOMIC_ACQUIRE) ||
        !rcu_local_identity(&slot,&apic,in_irq) || slot>=slots ||
        readers[slot].apic!=apic || readers[slot].slot!=slot) return NULL;
    return &readers[slot];
}

/* Only this CPU writes ack, with IF clear throughout. No other CPU is
 * entitled to interpret a zero depth as proof about this generation. */
static void acknowledge(rcu_reader_t *reader)
{
    uint64_t epoch=__atomic_load_n(&announced,__ATOMIC_SEQ_CST);
    if (SAMPLE(reader->ack)!=epoch)
        __atomic_store_n(&reader->ack,epoch,__ATOMIC_RELEASE);
}

void rcu_quiescent(void)
{
    bool interrupt;
    if (irq_is_enabled()) return;
    rcu_reader_t *reader=local_reader(&interrupt);
    if (reader && !SAMPLE(reader->depth)) acknowledge(reader);
}

static void count_section(uint64_t *value)
{
    uint64_t old=SAMPLE(*value);
    if (old!=UINT64_MAX) LOCAL_STORE(*value,old+1);
}

bool rcu_read_lock(void)
{
    irq_flags_t flags=irq_save();
    if (!__atomic_load_n(&online,__ATOMIC_ACQUIRE) || preempt_count()==UINT32_MAX) {
        irq_restore(flags);
        return false;
    }
    preempt_disable();
    bool interrupt;
    rcu_reader_t *reader=local_reader(&interrupt);
    if (!reader || SAMPLE(reader->depth)==UINT32_MAX) {
        preempt_enable_no_resched();
        irq_restore(flags);
        return false;
    }
    uint32_t depth=SAMPLE(reader->depth);
    if (!depth) acknowledge(reader);
    LOCAL_STORE(reader->depth,depth+1);
    count_section(&reader->sections);
    if (interrupt) {
        ++reader->irq_depth;
        count_section(&reader->interrupt_sections);
    }
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    irq_restore(flags);
    return true;
}

bool rcu_read_unlock(void)
{
    irq_flags_t flags=irq_save();
    bool interrupt;
    rcu_reader_t *reader=local_reader(&interrupt);
    if (!reader || !SAMPLE(reader->depth) || !preempt_count() ||
        (interrupt != (reader->irq_depth!=0))) {
        irq_restore(flags);
        return false;
    }
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    if (interrupt) --reader->irq_depth;
    uint32_t depth=SAMPLE(reader->depth)-1;
    LOCAL_STORE(reader->depth,depth);
    if (!depth) acknowledge(reader);
    preempt_enable_no_resched();
    irq_restore(flags);
    return true;
}

static smp_mask_t pending_locked(void)
{
    smp_mask_t mask={0};
    if (completed!=announced)
        for (uint32_t i=0;i<slots;i++)
            if (__atomic_load_n(&readers[i].ack,__ATOMIC_ACQUIRE)!=announced)
                smp_add(&mask,i);
    return mask;
}

static bool owns(const rcu_reservation_t *token)
{
    return token && token->head && token->slot<slots &&
        token->head->state==RCU_RESERVED && token->head->slot==token->slot &&
        token->head->lease==token->lease;
}

rcu_result_t rcu_reserve(rcu_head_t *head, rcu_callback_t run, rcu_reservation_t *out)
{
    if (!head || !run || !out) return RCU_INVALID;
    irq_flags_t flags=irq_save();
    bool interrupt;
    rcu_reader_t *reader=local_reader(&interrupt);
    if (!reader || interrupt || SAMPLE(reader->depth)) {
        irq_restore(flags);
        return RCU_CONTEXT;
    }
    uint32_t slot=reader->slot;
    spin_lock(&coordinator);
    rcu_queue_t *q=&queues[slot];
    rcu_result_t result=RCU_OK;
    if (head->state!=RCU_FREE) result=RCU_BUSY;
    else if (q->reserved+q->queued+q->running>=RCU_QUEUE_LIMIT) result=RCU_FULL;
    else if (q->leases==UINT64_MAX || requested>=UINT64_MAX-reservations)
        result=RCU_OVERFLOW;
    if (result==RCU_OK) {
        ++q->reserved;
        ++reservations;
        *head=(rcu_head_t){.state=RCU_RESERVED,.run=run,.slot=slot,.lease=++q->leases};
        *out=(rcu_reservation_t){head,head->lease,slot};
    } else if (q->refused!=UINT64_MAX) ++q->refused;
    spin_unlock(&coordinator);
    irq_restore(flags);
    return result;
}

rcu_result_t rcu_cancel(rcu_reservation_t *token)
{
    irq_flags_t flags=spin_lock_irqsave(&coordinator);
    bool valid=owns(token);
    if (valid) {
        --queues[token->slot].reserved;
        --reservations;
        *token->head=(rcu_head_t){0};
        *token=(rcu_reservation_t){0};
    }
    spin_unlock_irqrestore(&coordinator,flags);
    return valid ? RCU_OK : RCU_INVALID;
}

/* Under coordinator, completed <= announced <= requested <= announced+1.
 * Outstanding reservations each have one unit of headroom above requested.
 * Each queue sequence is bounded by the number of leases issued there. */
rcu_result_t rcu_publish(rcu_reservation_t *token)
{
    irq_flags_t flags=spin_lock_irqsave(&coordinator);
    if (!owns(token)) {
        spin_unlock_irqrestore(&coordinator,flags);
        return RCU_INVALID;
    }
    rcu_queue_t *q=&queues[token->slot];
    rcu_head_t *head=token->head;
    --q->reserved;
    --reservations;
    ++q->queued;
    head->state=RCU_QUEUED;
    head->sequence=++q->submitted;
    head->target=requested=announced+1;
    if (q->last) q->last->next=head;
    else q->first=head;
    q->last=head;
    *token=(rcu_reservation_t){0};
    bool notify=parked;
    parked=false;
    spin_unlock_irqrestore(&coordinator,flags);
    if (notify) rcu_notify();
    return RCU_OK;
}

static bool can_enter(bool submit)
{
    return __atomic_load_n(&online,__ATOMIC_ACQUIRE) && irq_is_enabled() &&
        !preempt_count() && rcu_task_context(submit);
}

rcu_result_t call_rcu(rcu_head_t *head, rcu_callback_t run)
{
    if (!can_enter(true)) return RCU_CONTEXT;
    rcu_reservation_t token;
    rcu_result_t result=rcu_reserve(head,run,&token);
    return result==RCU_OK ? rcu_publish(&token) : result;
}

rcu_result_t synchronize_rcu(void)
{
    if (!can_enter(false)) return RCU_CONTEXT;
    irq_flags_t flags=spin_lock_irqsave(&coordinator);
    if (announced>=UINT64_MAX-reservations) {
        spin_unlock_irqrestore(&coordinator,flags);
        return RCU_OVERFLOW;
    }
    uint64_t goal=requested=announced+1;
    bool notify=parked;
    parked=false;
    spin_unlock_irqrestore(&coordinator,flags);
    if (notify) rcu_notify();
    while (__atomic_load_n(&completed,__ATOMIC_ACQUIRE)<goal) rcu_delay();
    return RCU_OK;
}

rcu_result_t rcu_barrier(void)
{
    if (!can_enter(false)) return RCU_CONTEXT;
    /* Serialize barriers only. Never hold coordinator while waiting.
     * The dispatcher cannot recursively enter the barrier. */
    static uint64_t tails[HOBBYOS_MAX_CPUS];
    static bool busy;
    while (__atomic_test_and_set(&busy,__ATOMIC_ACQUIRE)) rcu_delay();
    irq_flags_t flags=spin_lock_irqsave(&coordinator);
    for (uint32_t i=0;i<slots;i++) tails[i]=queues[i].submitted;
    spin_unlock_irqrestore(&coordinator,flags);
    for (uint32_t i=0;i<slots;i++)
        while (__atomic_load_n(&queues[i].completed,__ATOMIC_ACQUIRE)<tails[i])
            rcu_delay();
    __atomic_clear(&busy,__ATOMIC_RELEASE);
    return RCU_OK;
}

static rcu_head_t *detach_locked(void)
{
    for (uint32_t i=0;i<slots;i++) {
        rcu_queue_t *q=&queues[cursor];
        cursor=(cursor+1)%slots;
        rcu_head_t *head=q->first;
        if (!head || head->target>completed) continue;
        q->first=head->next;
        if (!q->first) q->last=NULL;
        --q->queued;
        q->running=1;
        head->next=NULL;
        head->state=RCU_RUNNING;
        return head;
    }
    return NULL;
}

/* Only the service task invokes this. It never calls out under coordinator. */
rcu_work_t rcu_dispatch(void)
{
    uint64_t now=rcu_time();
    irq_flags_t flags=spin_lock_irqsave(&coordinator);
    smp_mask_t missing=pending_locked();
    if (completed!=announced && smp_empty(&missing))
        __atomic_store_n(&completed,announced,__ATOMIC_RELEASE);
    if (completed==announced && requested!=announced) {
        started_ns=now;
        warned=false;
        __atomic_store_n(&announced,requested,__ATOMIC_SEQ_CST);
    }
    missing=pending_locked();
    if (!smp_empty(&missing) && !warned && now>=started_ns && now-started_ns>=RCU_STALL_NS) {
        uint64_t epoch=announced, age=now-started_ns;
        warned=true;
        spin_unlock_irqrestore(&coordinator,flags);
        rcu_warn(epoch,age,&missing);
        flags=spin_lock_irqsave(&coordinator);
        /* The warning count witnesses completed transport. The sole worker
         * cannot advance this generation while it emits the pending rows. */
        ++warnings;
    }
    for (uint32_t i=0;i<RCU_DISPATCH_BUDGET;i++) {
        rcu_head_t *head=detach_locked();
        if (!head) {
            parked=completed==requested;
            rcu_work_t work=parked ? RCU_PARK : RCU_DELAY;
            spin_unlock_irqrestore(&coordinator,flags);
            return work;
        }
        spin_unlock_irqrestore(&coordinator,flags);
        head->run(head);
        flags=spin_lock_irqsave(&coordinator);
        rcu_queue_t *q=&queues[head->slot];
        if (head->state!=RCU_RUNNING || !q->running || head->sequence!=q->completed+1)
            kpanic("RCU callback ownership");
        q->running=0;
        uint64_t sequence=head->sequence;
        *head=(rcu_head_t){0};
        __atomic_store_n(&q->completed,sequence,__ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&coordinator,flags);
    return RCU_MORE;
}

bool rcu_snapshot(rcu_snapshot_t *out)
{
    if (!out || !__atomic_load_n(&online,__ATOMIC_ACQUIRE)) return false;
    uint64_t now=rcu_time();
    irq_flags_t flags=spin_lock_irqsave(&coordinator);
    rcu_snapshot_t value={.announced=announced,.completed=completed,.requested=requested,
        .start_ns=started_ns,.warnings=warnings,.participants=participants,
        .participant_count=slots,.pending_set=pending_locked(),.reserved=reservations};
    value.pending=(uint32_t)value.pending_set.words[0];
    if (announced!=completed && now>=started_ns) value.age_ns=now-started_ns;
    for (uint32_t i=0;i<slots;i++) {
        value.queued+=queues[i].queued;
        value.running+=queues[i].running;
    }
    spin_unlock_irqrestore(&coordinator,flags);
    *out=value;
    return true;
}

bool rcu_cpu_snapshot(uint32_t slot, rcu_cpu_snapshot_t *out)
{
    if (!out || !__atomic_load_n(&online,__ATOMIC_ACQUIRE) || slot>=slots) return false;
    const rcu_reader_t *r=&readers[slot];
    irq_flags_t flags=spin_lock_irqsave(&coordinator);
    const rcu_queue_t *q=&queues[slot];
    rcu_cpu_snapshot_t value={.slot=slot,.apic=r->apic,.depth=SAMPLE(r->depth),
        .ack=__atomic_load_n(&r->ack,__ATOMIC_ACQUIRE),.sections=SAMPLE(r->sections),
        .interrupt_sections=SAMPLE(r->interrupt_sections),.submitted=q->submitted,
        .completed=q->completed,.refused=q->refused,.reserved=q->reserved,
        .queued=q->queued,.running=q->running};
    spin_unlock_irqrestore(&coordinator,flags);
    *out=value;
    return true;
}
