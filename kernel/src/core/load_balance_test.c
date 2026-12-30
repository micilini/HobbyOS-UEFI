#include "scheduler_balance_test.h"
#include "scheduler.h"
#include "clock.h"
#include "preempt.h"
#include "../apic/lapic.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../libc/string.h"
#include "../smp/cpu_local.h"

#define READ(field) __atomic_load_n(&(field),__ATOMIC_ACQUIRE)
#define WRITE(field,value) __atomic_store_n(&(field),(value),__ATOMIC_RELEASE)
#define WIDE(value) ((unsigned long long)(value))
#define TRACE g_balance_trace
enum {
    UNRESTRICTED, CREATOR, RECEIVER, RECEIVER_PEER, DONOR_PEER, MOBILE,
    MOBILE_END=MOBILE+6, OCCUPANT=MOBILE_END, LOCALITY, REMOTE,
    CLASS_DRIVER, CLASS_HOLDER, CLASS_LOW, CLASS_HIGH,
    CHURN, MIXED=CHURN+6, SUBJECTS=MIXED+6, CYCLES=12
};
typedef struct {
    task_handle_t handle, observed;
    uint32_t role, task_class, permitted, first, last, done;
    uint32_t samples[HOBBYOS_MAX_CPUS], apic[HOBBYOS_MAX_CPUS];
    uint32_t rounds, witness, locations, chunks;
    uint64_t work;
} subject_t;

static struct {
    subject_t rows[SUBJECTS];
    uint64_t deadline, batch_started, converged, stable_end, renewed, redistributed;
    uint32_t busy, error, pair, prepared, release, finish, measure, window_seen[2];
    uint32_t occupied, release_occupant, holder, served, after_high;
    uint32_t start[2], coverage[2];
    uint64_t launched[2], spread[2];
} trial;

static void reject(uint32_t error)
{
    uint32_t expected=0;
    __atomic_compare_exchange_n(&trial.error,&expected,error,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

static bool active(void)
{
    if (READ(trial.error)) return false;
    if (clock_monotonic_ns()<trial.deadline) return true;
    reject(1);
    return false;
}

static uint32_t bit(cpu_slot_t slot)
{
    return slot<32 ? UINT32_C(1)<<slot : 0;
}

static bool same(task_handle_t a,task_handle_t b)
{
    return a.id && a.lifecycle_generation && a.id==b.id &&
        a.lifecycle_generation==b.lifecycle_generation;
}

/* Each row has one running writer. Check both the current handoff owner and
 * a fresh physical APIC read with IF clear. A slot number is never an APIC. */
static void observe(subject_t *row)
{
    irq_flags_t flags=irq_save();
    scheduler_preempt_sample_t sample;
    task_t *t=get_current_task();
    uint32_t apic=lapic_get_id();
    if (!scheduler_preempt_sample(&sample) || sample.slot>=g_cpu_count || sample.apic!=apic ||
        !sample.sequence || !t || !t->on_cpu || t->current_cpu_slot!=sample.slot ||
        t->id!=sample.task || t->lifecycle_generation!=sample.lifecycle ||
        t->task_class!=(int)row->task_class || t->test_cpu_plus_one ||
        t->affinity.restricted!=(row->permitted!=0) ||
        (row->permitted && (t->affinity.allowed.words[0]!=row->permitted ||
                           !(row->permitted&bit(sample.slot))))) {
        reject(2);
    } else {
        task_handle_t live={sample.task,sample.lifecycle};
        if (!row->observed.id) {
            row->observed=live;
            row->first=sample.slot;
        }
        uint32_t i=sample.slot;
        if (!same(live,row->observed) || (row->samples[i] && row->apic[i]!=apic)) reject(3);
        row->apic[i]=apic;
        ++row->samples[i];
        row->last=i;
        row->locations|=bit(i);
    }
    irq_restore(flags);
}

static void work(subject_t *row)
{
    uint64_t v=row->work+row->role+1;
    for (uint32_t i=0;i<2048;++i) v=(v^(v>>17))*UINT64_C(11400714819323198485)+i;
    row->work=v;

}

static void worker(void *context);
static bool create(uint32_t role,uint32_t allowed,int task_class)
{
    subject_t *row=&trial.rows[role];
    row->role=role;
    row->permitted=allowed;
    row->task_class=task_class;
    cpu_topology_mask_t copy={.words={allowed}};
    task_create_options_t options={.task_class=task_class,.name="placement-worker",
        .flags=TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED,.affinity=allowed ? &copy : NULL};
    bool ok=thread_create_ex_handle(worker,row,&options,&row->handle);
    /* The caller's automatic mask expires before most physical samples. */
    if (!ok) reject(100+role);
    return ok;
}

static bool complete(uint32_t first,uint32_t end)
{
    for (uint32_t i=first;i<end;++i) {
        while (!READ(trial.rows[i].done) && active()) timer_sleep(2);
        if (!READ(trial.rows[i].done)) return false;
    }
    return !READ(trial.error);
}

static void resident(subject_t *row)
{
    if (row->role==RECEIVER) {
        preempt_disable();
        uint64_t armed=clock_monotonic_ns()+UINT64_C(80000000);
        while (clock_monotonic_ns()<armed && active()) spin_cpu_relax();
        WRITE(trial.prepared,1);
        while (!READ(trial.release) && active()) spin_cpu_relax();
        if (READ(trial.error)) preempt_enable();
        else if (!scheduler_load_contend()) reject(4);
    }
    while (!READ(trial.finish) && active()) {
        work(row);
        ++row->rounds;
        uint32_t window=READ(trial.measure);
        observe(row);
        if (row->role>=MOBILE && window && window<=2 && row->witness!=window) {
            row->witness=window;
            __atomic_fetch_or(&trial.window_seen[window-1],
                              bit(row->role-MOBILE+(row->last==TRACE.receiver ? 8 : 0)),
                              __ATOMIC_ACQ_REL);
        }
    }
}

static bool distributed(uint32_t sample,uint32_t count)
{
    uint32_t donor=sample&255, receiver=sample>>8;
    uint32_t residents=0;
    for (uint32_t i=0;i<count;++i) if (receiver&bit(i)) ++residents;
    return !(donor&receiver) && (donor|receiver)==bit(count)-1 &&
        residents==count/2;
}

static bool converge(uint32_t count,uint32_t needed,uint32_t sample)
{
    uint64_t start=sample==1 ? trial.batch_started : trial.renewed;
    while (READ(TRACE.moves)<needed && active()) {
        if (clock_monotonic_ns()-start>UINT64_C(4000000000)) return false;
        spin_cpu_relax();
    }
    WRITE(trial.measure,sample);
    while (active() && READ(TRACE.moves)==needed) {
        if (clock_monotonic_ns()-start>UINT64_C(4000000000)) return false;
        if (distributed(READ(trial.window_seen[sample-1]),count)) return true;
        spin_cpu_relax();
    }
    return false;
}

static void batch(void)
{
    if (g_cpu_count==1) {
        for (unsigned i=MOBILE;i<MOBILE_END;++i)
            if (!create(i,trial.pair,TASK_CLASS_NORMAL)) return;
        if (!complete(MOBILE,MOBILE_END)) reject(5);
        return;
    }
    if (!create(RECEIVER,bit(TRACE.receiver),TASK_CLASS_NORMAL) ||
        !create(RECEIVER_PEER,bit(TRACE.receiver),TASK_CLASS_NORMAL) ||
        !create(DONOR_PEER,bit(TRACE.donor),TASK_CLASS_NORMAL)) return;
    for (unsigned i=MOBILE;i<MOBILE+4;++i)
        if (!create(i,trial.pair,TASK_CLASS_NORMAL)) return;
    while (!READ(trial.prepared) && active()) spin_cpu_relax();
    if (!active()) return;
    trial.batch_started=clock_monotonic_ns();
    WRITE(TRACE.window,1);
    irq_flags_t flags=irq_save();
    WRITE(trial.release,1);
    bool refused=scheduler_load_refuse(trial.rows[MOBILE].handle);
    irq_restore(flags);
    if (!refused) reject(6);
    if (!converge(4,2,1)) reject(7);
    trial.converged=clock_monotonic_ns();
    WRITE(TRACE.window,2);
    while (READ(TRACE.stable)<8 && active()) {
        if (clock_monotonic_ns()-trial.converged>UINT64_C(4000000000)) reject(8);
        spin_cpu_relax();
    }
    trial.stable_end=clock_monotonic_ns();
    if (READ(TRACE.moves)!=2) reject(9);
    if (!active()) return;
    WRITE(trial.measure,0);
    trial.renewed=clock_monotonic_ns();
    WRITE(TRACE.window,3);
    for (unsigned i=MOBILE+4;i<MOBILE_END;++i)
        if (!create(i,trial.pair,TASK_CLASS_NORMAL)) return;
    if (!converge(6,3,2)) reject(10);
    trial.redistributed=clock_monotonic_ns();
    WRITE(TRACE.window,0);
    WRITE(trial.finish,1);
    if (!complete(RECEIVER,MOBILE_END)) reject(11);
}

/* Block without a timeout. The creator waits for a real off-CPU generation
 * before delivering the unique signal. No timer is a successful signal. */
static void park(void)
{
    scheduler_wait_admission_t admission;
    task_block_token_t token;
    if (!scheduler_wait_admit(&admission,0)) {reject(12);return;}
    irq_flags_t flags=irq_save();
    if (!scheduler_prepare_block(NULL,TASK_BLOCKED,TASK_WAIT_GENERIC,0,&token,&admission) ||
        scheduler_commit_block(&token)!=TASK_WAIT_RESULT_OK) reject(13);
    irq_restore(flags);
}

static void signal_parked(uint32_t role)
{
    bool pair=role==LOCALITY;
    if (!create(role,pair ? trial.pair : bit(TRACE.receiver),TASK_CLASS_NORMAL)) return;
    task_handle_t handle=trial.rows[role].handle;
    task_snapshot_t row;
    for (;;) {
        if (!active()) return;
        if (scheduler_snapshot_task_by_handle(handle,&row) && !row.on_cpu &&
            row.state==TASK_BLOCKED && row.wait_active && row.wake_reason==TASK_WAKE_NONE) break;
        schedule_voluntary();
    }
    if (pair) WRITE(trial.release_occupant,1);
    while (!scheduler_load_offer(TRACE.receiver) && active()) spin_cpu_relax();
    scheduler_load_watch(pair ? 1 : 2,handle);
    if (scheduler_wake_task_by_identity(handle.id,handle.lifecycle_generation,
        row.wait_generation,TASK_WAKE_SIGNAL)!=SCHED_WAKE_WON) reject(14);
    if (!complete(role,role+1)) reject(15);
    scheduler_load_watch(0,TASK_HANDLE_INVALID);
}

static void affinity_wake(void)
{
    if (!create(OCCUPANT,bit(TRACE.receiver),TASK_CLASS_NORMAL)) return;
    while (!READ(trial.occupied) && active()) spin_cpu_relax();
    signal_parked(LOCALITY);
    if (active()) signal_parked(REMOTE);
    balance_wake_t *a=&TRACE.wake[0],*b=&TRACE.wake[1];
    if (a->last!=TRACE.donor || a->deliveries!=1 || a->target!=a->published ||
        b->waker!=TRACE.donor || !b->cell || b->cell!=b->consumed || b->deliveries!=1 ||
        b->target!=TRACE.receiver || b->target!=b->published ||
        TRACE.hypothetical!=TRACE.receiver) reject(16);
}

static void class_driver(void)
{
    if (!create(CLASS_HOLDER,bit(TRACE.donor),TASK_CLASS_NORMAL)) return;
    while (!READ(trial.holder) && active()) spin_cpu_relax();
    /* The driver can exhaust its quantum during creation. Establish the
     * excluded demand on the occupied donor before NORMAL becomes READY. */
    if (!create(CLASS_HIGH,bit(TRACE.donor),TASK_CLASS_INTERACTIVE)) return;
    if (!create(CLASS_LOW,bit(TRACE.receiver),TASK_CLASS_NORMAL)) return;
    TRACE.normal=trial.rows[CLASS_LOW].handle;
    WRITE(TRACE.denial,1);
    while (!READ(TRACE.refusals) && active()) timer_sleep(2);
    WRITE(TRACE.denial,0);
    if (!complete(CLASS_HOLDER,CLASS_HIGH+1)) reject(17);
}

static void traffic(subject_t *row,uint32_t index)
{
    while (!READ(trial.start[index]) && active()) timer_sleep(1);
    for (unsigned i=0;i<CYCLES && active();++i) {
        timer_sleep(1+(row->role+i)%3);
        uint64_t until=clock_monotonic_ns()+UINT64_C(3000000);
        do {
            work(row);
            ++row->chunks;
        } while (clock_monotonic_ns()<until && active());
        observe(row);
        ++row->rounds;
        uint32_t mask=__atomic_or_fetch(&trial.coverage[index],bit(row->last),__ATOMIC_ACQ_REL);
        if (mask==trial.pair) {
            uint64_t none=0;
            __atomic_compare_exchange_n(&trial.spread[index],&none,clock_monotonic_ns(),
                                        false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        }
    }
}

static void creator(void)
{
    batch();
    if (g_cpu_count>1 && active()) affinity_wake();
    for (unsigned index=0;index<2 && active();++index) {
        uint32_t first=index ? MIXED : CHURN;
        for (unsigned i=0;i<6;++i) {
            if (!create(first+i,trial.pair,index && i%2 ? TASK_CLASS_INTERACTIVE :
                                                       TASK_CLASS_NORMAL)) return;
        }
        trial.launched[index]=clock_monotonic_ns();
        WRITE(trial.start[index],1);
        if (!complete(first,first+6) || READ(trial.coverage[index])!=trial.pair ||
            READ(trial.spread[index])-trial.launched[index]>UINT64_C(4000000000)) reject(18+index);
    }
}

static void worker(void *context)
{
    subject_t *row=context;
    observe(row);
    switch (row->role) {
        case UNRESTRICTED: work(row); ++row->rounds; break;
        case CREATOR: creator(); break;
        case OCCUPANT:
            preempt_disable();
            WRITE(trial.occupied,1);
            while (!READ(trial.release_occupant) && active()) spin_cpu_relax();
            preempt_enable();
            break;
        case LOCALITY: case REMOTE: park(); break;
        case CLASS_DRIVER: class_driver(); break;
        case CLASS_HOLDER:
            preempt_disable();
            WRITE(trial.holder,1);
            while (!READ(TRACE.refusals) && active()) spin_cpu_relax();
            preempt_enable();
            break;
        case CLASS_LOW: WRITE(trial.after_high,READ(TRACE.refusals)); break;
        case CLASS_HIGH: WRITE(trial.served,READ(TRACE.refusals)); break;
        default:
            if (row->role>=CHURN) traffic(row,row->role>=MIXED);
            else if (g_cpu_count>1) resident(row);
            else for (unsigned i=0;i<CYCLES;++i) {work(row);++row->rounds;schedule_voluntary();observe(row);}
    }
    observe(row);
    WRITE(row->done,1);
}

static bool retire(void)
{
    uint64_t deadline=clock_monotonic_ns()+UINT64_C(6000000000);
    do {
        scheduler_reap_zombies(0);
        bool all=true;
        for (unsigned i=0;i<SUBJECTS;++i) {
            subject_t *row=&trial.rows[i];
            if (!row->handle.id) continue;
            task_snapshot_t task;
            if (!READ(row->done) || scheduler_snapshot_task_by_handle(row->handle,&task)) {
                all=false;
                break;
            }
        }
        if (all && scheduler_test_retirements_complete())
            return clock_monotonic_ns() < deadline;
        timer_sleep(10);
    } while (clock_monotonic_ns()<deadline);
    return false;
}

static void emit(const char *format,...) __attribute__((format(printf,1,2)));
static void emit(const char *format,...)
{
    char line[544];
    va_list args;
    va_start(args,format);
    int n=kvsnprintf(line,sizeof(line),format,args);
    va_end(args);
    if (n<=0 || (size_t)n>=sizeof(line)) reject(30);
    else serial_write_all(line);
}

static void report_subjects(void)
{
    for (unsigned i=0;i<SUBJECTS;++i) {
        subject_t *r=&trial.rows[i];
        if (!r->handle.id) continue;
        if (!READ(r->done) || !same(r->handle,r->observed) || !r->locations) reject(31);
        emit("\n[BALANCE][SUBJECT] role=%u task=%llu life=%llu class=%u mask=%u first=%u last=%u locations=%u rounds=%u chunks=%u work=%llu done=%u\n",
            i,WIDE(r->handle.id),WIDE(r->handle.lifecycle_generation),r->task_class,r->permitted,
            r->first,r->last,r->locations,r->rounds,r->chunks,WIDE(r->work),r->done);
        for (uint32_t j=0;j<g_cpu_count;++j) {
            if (!r->samples[j]) continue;
            emit("\n[BALANCE][SAMPLE] role=%u task=%llu life=%llu slot=%u apic=%u count=%u\n",
                i,WIDE(r->observed.id),WIDE(r->observed.lifecycle_generation),j,r->apic[j],r->samples[j]);
        }
    }
}

static void report(void)
{
    emit("\n[BALANCE][BATCH] donor=%u receiver=%u started=%llu converged=%llu stable_end=%llu renewed=%llu redistributed=%llu first=%u second=%u moves=%u stable=%u\n",
        TRACE.donor,TRACE.receiver,WIDE(trial.batch_started),WIDE(trial.converged),
        WIDE(trial.stable_end),WIDE(trial.renewed),WIDE(trial.redistributed),
        trial.window_seen[0],trial.window_seen[1],TRACE.moves,TRACE.stable);
    for (uint32_t i=0;i<TRACE.moves && i<TRANSFER_LIMIT;++i) {
        const balance_transfer_t *e=&TRACE.events[i];
        emit("\n[BALANCE][MOVE] task=%llu life=%llu source=%u target=%u before=%llu after=%llu load=%u local=%u tier=%u due=%u ns=%llu window=%u occupied=%u\n",
            WIDE(e->task.id),WIDE(e->task.lifecycle_generation),e->from,e->to,WIDE(e->before),
            WIDE(e->after),e->source_load,e->target_load,e->tier,e->due,WIDE(e->time),
            e->window,e->occupied);
    }
    for (uint32_t i=0;i<2;++i)
        emit("\n[BALANCE][TRAFFIC] mixed=%u mask=%u start=%llu spread=%llu\n",
            i,trial.coverage[i],WIDE(trial.launched[i]),WIDE(trial.spread[i]));
    if (g_cpu_count==1) return;
    emit("\n[BALANCE][REFUSAL] task=%llu life=%llu busy=%u slot=%u due=%u pending=%u before=%llu after=%llu refs=%u remaining=%u samples=%u local_busy=%u\n",
        WIDE(trial.rows[MOBILE].handle.id),WIDE(trial.rows[MOBILE].handle.lifecycle_generation),
        TRACE.busy,TRACE.busy_slot,TRACE.before_due,TRACE.after_due,WIDE(TRACE.generation),
        WIDE(TRACE.preserved),TRACE.refs,TRACE.remaining,TRACE.samples,TRACE.local_busy);
    emit("\n[BALANCE][ADMISSION] task=%llu life=%llu refused=%u global=%u excluded=%u served=%u normal=%u\n",
        WIDE(TRACE.normal.id),WIDE(TRACE.normal.lifecycle_generation),TRACE.refusals,
        TRACE.global,TRACE.excluded,trial.served,trial.after_high);
    emit("\n[BALANCE][PRIVATE] excluded_last=%u mask=%u chosen=%u\n",
        TRACE.donor,bit(TRACE.receiver),TRACE.hypothetical);
    for (uint32_t i=0;i<WAKE_TRIALS;++i) {
        balance_wake_t *w=&TRACE.wake[i];
        emit("\n[BALANCE][SIGNAL] task=%llu life=%llu wait=%llu last=%u waker=%u target=%u tier=%u offered=%u cell=%llu consumed=%llu published=%u deliveries=%u\n",
            WIDE(w->owner.id),WIDE(w->owner.lifecycle_generation),WIDE(w->wait),w->last,
            w->waker,w->target,w->level,w->offered,WIDE(w->cell),WIDE(w->consumed),
            w->published,w->deliveries);
    }
}

int scheduler_load_test_run(void)
{
    uint32_t expected=0;
    if ((g_cpu_count!=1 && g_cpu_count<4) || g_cpu_count>32 ||
        !__atomic_compare_exchange_n(&trial.busy,&expected,1,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    TRACE.donor=g_cpu_count>1 ? 3 : 0;
    TRACE.receiver=g_cpu_count>1 ? 2 : 0;
    trial.pair=bit(TRACE.donor)|bit(TRACE.receiver);
    trial.deadline=clock_monotonic_ns()+UINT64_C(30000000000);
    if (create(UNRESTRICTED,0,TASK_CLASS_NORMAL) && complete(UNRESTRICTED,CREATOR) &&
        create(CREATOR,bit(TRACE.donor),TASK_CLASS_NORMAL)) {
        while (!READ(trial.rows[CREATOR].done) && active()) timer_sleep(250);
        if (active() && g_cpu_count>1 &&
            create(CLASS_DRIVER,bit(TRACE.receiver),TASK_CLASS_INTERACTIVE) &&
            (!complete(CLASS_DRIVER,CLASS_DRIVER+1) || !trial.served || !trial.after_high))
            reject(32);
    }
    bool retired=retire();
    if (!retired) reject(33);
    /* A failed live command is quarantined. Never read an unfinished row. */
    if (retired) report_subjects();
    if (retired) report();
    emit("\n[BALANCE][RESULT] schema=1 cpus=%u x2=%u retired=%u error=%u status=%s\n",
        g_cpu_count,lapic_is_x2apic(),retired,READ(trial.error),READ(trial.error) ? "FAIL" : "PASS");
    return READ(trial.error) ? 1 : 0;
}
