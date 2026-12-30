/* Real GS counters and lock bodies. Only boot identity, privileged IF
 * delivery and the scheduler boundary are supplied by the hosted process. */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "spinlock.h"
#include "preempt.h"
#include "../kernel/src/smp/cpu_local.h"
#include "../kernel/src/core/interrupt_context.h"

#define CHECK(condition, name) do { if (!(condition)) { \
    fprintf(stderr, "REJECT %s\n", name); _Exit(41); } } while (0)
#define load(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define set(x,v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#define wait_for(x) do { while (!load(x)) sched_yield(); } while (0)

static _Thread_local cpu_local_t area;
static _Thread_local irq_flags_t flags = 0x246;
static _Thread_local unsigned long saved;
static _Thread_local unsigned id, offline, nesting;
volatile int g_panic_in_progress;

static void bind_cpu(unsigned index, unsigned slot, unsigned boot)
{
    id = index;
    offline = boot;
    area = (cpu_local_t){.self=&area, .bound=1, .slot=slot,
                         .apic_id=0x105u + slot*11u, .preempt_active=1};
    CHECK(syscall(SYS_arch_prctl, ARCH_GET_GS, &saved) == 0, "save-gs");
    CHECK(syscall(SYS_arch_prctl, ARCH_SET_GS, boot ? NULL : &area) == 0, "set-gs");
}

static void restore_cpu(void)
{
    CHECK(!area.preempt_count && flags == 0x246, "restore");
    CHECK(syscall(SYS_arch_prctl, ARCH_SET_GS, saved) == 0, "restore-gs");
}

irq_flags_t irq_save(void) { irq_flags_t old=flags; flags &= ~512u; return old; }
void irq_restore(irq_flags_t f) { flags=f; }
bool irq_is_enabled(void) { return !!(flags & 512u); }
bool cpu_local_access_ready(void) { return !offline && !load(g_panic_in_progress); }
bool cpu_local_runtime_ready(void) { return !offline; }
bool cpu_local_current_slot(cpu_slot_t *out)
{
    *out=CPU_SLOT_INVALID;
    if (!cpu_local_access_ready()) return false;
    CHECK(preempt_count() && cpu_local_apic_raw()==area.apic_id, "identity");
    *out=cpu_local_slot_raw();
    return *out < HOBBYOS_MAX_CPUS;
}
bool interrupts_reschedule_pending(void) { return false; }
bool interrupt_context_snapshot(cpu_slot_t slot, interrupt_cpu_snapshot_t *out)
{ (void)slot; *out=(interrupt_cpu_snapshot_t){0}; return true; }
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot) { (void)slot; return true; }
void scheduler_preempt_deferred(void) { abort(); }
void kpanic(const char *message) { fprintf(stderr,"%s\n",message); abort(); }

static void queue_probe(const char *, spinlock_t *, uint64_t, uint32_t);
#define HOBBYOS_QUEUED_LOCK_HOST_TEST 1
#ifndef QUEUED_IMPLEMENTATION
#define QUEUED_IMPLEMENTATION "spinlock.c"
#endif
#include QUEUED_IMPLEMENTATION

/* Real concurrent participants cross two word boundaries. Check the
 * complete configured rank and tail space independently of pthread limits. */
enum { LIMIT=HOBBYOS_MAX_CPUS < 65 ? HOBBYOS_MAX_CPUS : 65, ROUNDS=20000 };
typedef struct {
    pthread_t thread;
    unsigned index, slot, early, priority, start, held, stop, distance, rank;
    unsigned admitted, pending, published, direct, claim, delayed, local, caught;
    unsigned earlier, signalled, promoted, reserved, linked, acquired, returned;
    unsigned hold_claim, hold_pending, hold_publish, hold_direct, hold_attempt;
    spinlock_t *lock;
} participant_t;

static participant_t workers[LIMIT];
static spinlock_t instance[5];
static unsigned stress, nested, release_race, try_race, launch, ready;
static unsigned sequence[5], inside[5], calls;
static uint64_t payload[5], checksum[5];
static pthread_barrier_t barrier;

static void record(spinlock_t *lock, unsigned expected)
{
    unsigned i=(unsigned)(lock-instance);
    CHECK(spinlock_owned(lock), "ownership");
    CHECK(__atomic_fetch_add(&inside[i],1,__ATOMIC_RELAXED)==0, "exclusive");
    CHECK(checksum[i]==~payload[i], "visibility");
    if (expected) CHECK(sequence[i]+1==expected, "fifo");
    ++sequence[i];
    payload[i]+=UINT64_C(0x123456789abcdef);
    checksum[i]=~payload[i];
    __atomic_fetch_sub(&inside[i],1,__ATOMIC_RELAXED);
}

static void queue_probe(const char *event, spinlock_t *lock, uint64_t state, uint32_t code)
{
    participant_t *w=&workers[id];
    if (stress) {
        if (!strcmp(event,"admitted")) {
            CHECK(spinlock_depth(state)<stress+!w->admitted, "distance");
            w->admitted=1;
        }
        if (!strcmp(event,"local_wait")) set(w->local,1);
        return;
    }
    if (cpu_local_access_ready()) CHECK(preempt_count(), "pin");
    if (!strcmp(event,"release_attempt")) {
        CHECK(state & SPINLOCK_OWNED, "release-owner");
        if (!id && release_race) {
            ++calls;
            CHECK(calls==1, "release-bound");
            set(launch,1);
            wait_for(workers[1].pending);
        }
    } else if (!strcmp(event,"try_attempt")) {
        CHECK(!state, "try-busy-rmw");
        if (try_race) {
            CHECK(++calls==1,"try-bound");
            set(launch,1);
            wait_for(workers[1].held);
        }
    } else if (!strcmp(event,"admitted")) {
        w->distance=spinlock_depth(state);
        w->rank=code;
        set(w->admitted,1);
    } else if (!strcmp(event,"pending_attempt")) {
        CHECK(state & SPINLOCK_OWNED, "pending-owner");
        set(w->caught,1);
        while (load(w->hold_attempt)) sched_yield();
    } else if (!strcmp(event,"pending")) {
        CHECK(!(state & (SPINLOCK_PENDING|QUEUE_TAIL_MASK)), "unique-pending");
        set(w->pending,1);
        while (load(w->hold_pending)) sched_yield();
    } else if (!strcmp(event,"reserved")) {
        CHECK(!offline && code >= 1 && code <= QUEUE_NODES*HOBBYOS_MAX_CPUS,
              "node-bounds");
        CHECK(code == area.slot*QUEUE_NODES+nesting+1, "node-slot");
        CHECK(load(queue_node(code)->active), "node-lifetime");
        ++w->reserved;
        if (nested && id==6) {
            CHECK(nesting<4, "exhaustion");
            ++nesting;
            irq_flags_t f=spin_lock_irqsave(&instance[nesting]);
            CHECK(!irq_is_enabled() && preempt_count()==nesting+1, "nested-pin");
            record(&instance[nesting],2);
            spin_unlock_irqrestore(&instance[nesting],f);
            CHECK(!irq_is_enabled() && preempt_count()==nesting, "nested-restore");
            --nesting;
            CHECK(load(queue_node(code)->active), "nested-reuse");
        }
    } else if (!strcmp(event,"published")) {
        CHECK(!offline && code>area.slot*QUEUE_NODES &&
              code<=(area.slot+1)*QUEUE_NODES, "foreign-node");
        CHECK(queue_tail(spinlock_state(lock))!=0, "lost-tail");
        CHECK(load(queue_node(code)->active), "early-recycle");
        CHECK(!load(queue_node(code)->promoted), "stale-promotion");
        set(w->published,1);
        while (load(w->hold_publish)) sched_yield();
    } else if (!strcmp(event,"linked")) {
        CHECK(queue_tail(state) && load(queue_node(code)->active), "link");
        set(w->linked,1);
    } else if (!strcmp(event,"local_wait")) {
        CHECK(load(queue_node(code)->active), "local-recycle");
        set(w->local,1);
    } else if (!strcmp(event,"direct")) {
        CHECK(offline || (nested && id==6 && nesting==4), "false-fallback");
        set(w->direct,1);
        while (load(w->hold_direct)) sched_yield();
    } else if (!strcmp(event,"earlier_rank")) {
        set(w->earlier,1);
    } else if (!strcmp(event,"claim")) {
        CHECK(!(state & SPINLOCK_OWNED), "owner-bypass");
        if (!nested || id==7) CHECK(queue_head(state)==w->rank, "rank-bypass");
        if (code) CHECK(load(queue_node(code)->active), "claim-recycle");
        set(w->claim,1);
        while (load(w->hold_claim)) sched_yield();
    } else if (!strcmp(event,"link_wait")) {
        CHECK(load(queue_node(code)->active), "link-recycle");
        set(w->delayed,1);
    } else if (!strcmp(event,"promoted")) {
        CHECK(load(queue_node(code)->promoted)==1, "promotion");
        CHECK(++w->promoted==1,"duplicate-promotion");
    } else if (!strcmp(event,"signalled")) {
        CHECK(++w->signalled==1, "duplicate-wake");
    } else if (!strcmp(event,"returned")) {
        CHECK(!load(queue_node(code)->active), "node-return");
        ++w->returned;
    } else if (!strcmp(event,"acquired")) {
        CHECK(code==queue_head(spinlock_state(lock)),"acquired-rank");
        CHECK(spinlock_owned(lock), "false-acquisition");
        set(w->acquired,1);
    }
}

static void *run_worker(void *arg)
{
    participant_t *w=arg;
    bind_cpu(w->index,w->slot,w->early);
    if (stress) {
        pthread_barrier_wait(&barrier);
        for (unsigned i=0;i<ROUNDS;i++) {
            irq_flags_t f=spin_lock_irqsave(w->lock);
            CHECK(!irq_is_enabled() && preempt_count()==1, "worker-pin");
            record(w->lock,0);
            spin_unlock_irqrestore(w->lock,f);
            CHECK(irq_is_enabled() && !preempt_count(), "worker-restore");
        }
    } else {
        if (w->start) { set(ready,1); wait_for(launch); }
        irq_flags_t f=spin_lock_irqsave(w->lock);
        CHECK(!irq_is_enabled() && preempt_count()==!offline,"irq-pin");
        record(w->lock,w->priority);
        set(w->held,1);
        while (load(w->stop)) sched_yield();
        spin_unlock_irqrestore(w->lock,f);
    }
    restore_cpu();
    return NULL;
}

static participant_t *prepare(unsigned n, unsigned index, unsigned priority)
{
    workers[n]=(participant_t){.index=n, .slot=(n*13u)%31u,
                               .priority=priority, .lock=&instance[index]};
    return &workers[n];
}
static void start(unsigned n)
{
    participant_t *w=&workers[n];
    CHECK(!pthread_create(&w->thread,NULL,run_worker,w),"create");
}
static void join(unsigned n) { CHECK(!pthread_join(workers[n].thread,NULL),"join"); }

static void drained(void)
{
    for (unsigned i=0;i<5;i++) CHECK(spinlock_quiescent(&instance[i]),"drain");
    for (unsigned i=1;i<=QUEUE_NODES*HOBBYOS_MAX_CPUS;i++)
        CHECK(!load(queue_node(i)->active), "leaked-node");
}
static void refuse(spinlock_t *lock)
{
    uint64_t state=spinlock_state(lock);
    uint32_t pins=preempt_count();
    irq_flags_t original=flags, out=123;
    CHECK(state && spinlock_occupied(lock), "empty-reservation");
    CHECK(!spin_trylock_irqsave(lock,&out), "try-barge");
    CHECK(spinlock_state(lock)==state && out==123, "try-residue");
    CHECK(pins==preempt_count() && original==flags, "try-restore");
    spinlock_init(lock);
    CHECK(spinlock_state(lock)==state, "live-reinit");
}
static void basic(void)
{
    spinlock_t other=SPINLOCK_INITIALIZER(LOCK_CLASS_FIXTURE_FIRST);
    spinlock_init_named(&other,LOCK_CLASS_FIXTURE_FIRST);
    CHECK(sizeof(other)==8 && _Alignof(spinlock_t)==8,"layout");
    for (unsigned enabled=0;enabled<=1;enabled++) {
        flags=0x46+enabled*512;
        irq_flags_t f=0;
        CHECK(spin_trylock_irqsave(&other,&f) && !irq_is_enabled(),"try-free");
        CHECK(preempt_count()==1 && f==0x46+enabled*512, "try-pin");
        refuse(&other);
        spin_unlock_irqrestore(&other,f);
        CHECK(flags==f && !preempt_count() && spinlock_quiescent(&other),"irq-restore");
    }
    set(g_panic_in_progress,1);
    CHECK(!spinlock_occupied(&other) && !cpu_local_access_ready(), "panic-free");
    spin_lock(&other);
    CHECK(spinlock_occupied(&other) && !preempt_count(),"panic-owner");
    spin_unlock(&other);
    set(g_panic_in_progress,0);
}


static void ordered(bool race, unsigned offline_mode)
{
    spinlock_t *lock=instance;
    spin_lock(lock);
    CHECK(spinlock_state(lock)==SPINLOCK_HELD, "initial-word");
    prepare(1,0,1)->hold_pending=1;
    start(1);
    wait_for(workers[1].pending);
    CHECK(spinlock_waiter_present(lock), "waiter");
    if (offline_mode) {
        prepare(2,0,2)->early=offline_mode;
        workers[2].hold_direct=1;
        start(2);
        wait_for(workers[2].direct);
        spin_unlock(lock);
        refuse(lock);
        set(workers[1].hold_pending,0);
        join(1);
        CHECK(!spinlock_owned(lock) && spinlock_depth(spinlock_state(lock))==1,"direct-gap");
        prepare(3,0,3);
        start(3);
        wait_for(workers[3].published);
        refuse(lock);
        set(workers[2].hold_direct,0);
        join(2); join(3);
        CHECK(!workers[2].reserved && workers[3].reserved==1, "bootstrap-slots");
        return;
    }
    prepare(2,0,2)->hold_claim=1;
    start(2);
    wait_for(workers[2].published);
    if (race) {
        spin_unlock(lock);
        set(workers[1].hold_pending,0);
        join(1);
        wait_for(workers[2].claim);
        CHECK(queue_tail(spinlock_state(lock)) && !spinlock_owned(lock),"tail-gap");
        refuse(lock);
    }
    prepare(3,0,3)->hold_publish=1;
    start(3);
    wait_for(workers[3].published);
    prepare(4,0,4);
    start(4);
    wait_for(workers[4].local);
    uint64_t before=spinlock_state(lock);
    CHECK(queue_tail(before)==1+workers[4].slot*QUEUE_NODES, "tail-publication");
    if (!race) {
        CHECK(spinlock_depth(before)==5 && (before&SPINLOCK_PENDING), "pending-tail");
        for (unsigned i=1;i<=4;i++)
            CHECK(workers[i].rank==i-1 && workers[i].distance==i, "arrival-order");
        spin_unlock(lock);
        CHECK(spinlock_state(lock)==before-SPINLOCK_HELD, "release-preserve");
        refuse(lock);
        set(workers[1].hold_pending,0);
        join(1);
        wait_for(workers[2].claim);
    }
    CHECK(!spinlock_owned(lock) && !workers[2].acquired,"head-only");
    refuse(lock);
    set(workers[2].hold_claim,0);
    wait_for(workers[2].delayed);
    CHECK(!load(workers[2].acquired) && spinlock_owned(lock),"delayed-link");
    uint32_t code=1+workers[2].slot*QUEUE_NODES;
    CHECK(load(queue_node(code)->active) && !load(queue_node(code)->next), "predecessor-retained");
    /* Re-enter on the old owner's slot while the delayed linker is live. */
    prepare(5,0,5)->slot=HOBBYOS_MAX_CPUS-1;
    start(5);
    wait_for(workers[5].local);
    CHECK(workers[5].distance==3 && workers[5].rank==4, "old-owner-cycle");
    set(workers[3].hold_publish,0);
    for (unsigned i=2;i<=5;i++) {
        join(i);
        CHECK(workers[i].returned==1 && workers[i].promoted==(i!=2) &&
              workers[i].signalled==(i!=5), "link-balance");
    }
    CHECK(sequence[0]==5, "completion");
}
static void simultaneous(bool attempt, bool abandon)
{
    spinlock_t *lock=instance;
    if (!attempt) spin_lock(lock);
    participant_t *w=prepare(1,0,1);
    w->start=!abandon;
    w->stop=attempt;
    w->hold_pending=!attempt && !abandon;
    w->hold_attempt=abandon;
    start(1);
    if (abandon) {
        wait_for(w->caught);
        spin_unlock(lock);
        CHECK(!spinlock_owned(lock) && !(spinlock_state(lock)&SPINLOCK_PENDING),
              "unpublished");
        refuse(lock);
        set(w->hold_attempt,0);
    } else {
        wait_for(ready);
        if (attempt) {
            try_race=1;
            irq_flags_t f=7;
            CHECK(!spin_trylock_irqsave(lock,&f) && f==7 && !preempt_count() &&
                  irq_is_enabled() && calls==1,"try-race");
            set(w->stop,0);
        } else {
            release_race=1;
            spin_unlock(lock);
            CHECK(calls==1 && (spinlock_state(lock)&SPINLOCK_PENDING) &&
                  !spinlock_owned(lock), "release-race");
            refuse(lock);
            set(w->hold_pending,0);
        }
    }
    join(1);
    if (abandon) CHECK(!w->pending && w->published && w->returned==1,"stale-pending");
}
static void exhaust(void)
{
    nested=1;
    for (unsigned i=0;i<5;i++) {
        spin_lock(&instance[i]);
        prepare(i+1,i,1);
        start(i+1);
        wait_for(workers[i+1].pending);
    }
    prepare(6,0,2)->hold_direct=1;
    workers[6].slot=HOBBYOS_MAX_CPUS-1;
    start(6);
    wait_for(workers[6].direct);
    for (unsigned i=0;i<4;i++)
        CHECK(load(queue_nodes[HOBBYOS_MAX_CPUS-1][i].active), "reservation-stolen");
    CHECK(workers[6].reserved==4,"four-nodes");
    prepare(7,4,3);
    start(7);
    wait_for(workers[7].published);
    spin_unlock(&instance[4]);
    join(5);
    wait_for(workers[7].earlier);
    refuse(&instance[4]);
    set(workers[6].hold_direct,0);
    for (unsigned i=4;i>0;i--) {
        while (!queue_tail(spinlock_state(&instance[i-1]))) sched_yield();
        spin_unlock(&instance[i-1]);
        join(i);
    }
    join(6); join(7);
    CHECK(workers[6].returned==4 && sequence[4]==3,"recovery");
}
static void concurrent(void)
{
    stress=8;
    CHECK(!pthread_barrier_init(&barrier,NULL,stress),"barrier");
    spin_lock(instance);
    for (unsigned i=1;i<=stress;i++) { prepare(i,0,0); start(i); }
    while (spinlock_depth(spinlock_state(instance))!=stress+1) sched_yield();
    spin_unlock(instance);
    unsigned local=0;
    for (unsigned i=1;i<=stress;i++) { join(i); local+=!!workers[i].local; }
    CHECK(local && sequence[0]==stress*ROUNDS,"stress-count");
    CHECK(!pthread_barrier_destroy(&barrier),"barrier-end");
}
static void fifo(unsigned population)
{
    spin_lock(instance);
    for (unsigned i=1;i<population;i++) {
        participant_t *w=prepare(i,0,i);
        w->slot=i;
        start(i);
        wait_for(w->admitted);
        CHECK(w->distance==i && w->rank==i-1,"exact-distance");
    }
    CHECK(spinlock_depth(spinlock_state(instance))==population,"full-depth");
    spin_unlock(instance);
    for (unsigned i=1;i<population;i++) join(i);
    CHECK(sequence[0]==population-1,"all-ranks");
}
int main(int argc,char **argv)
{
    alarm(90);
    CHECK(argc==2,"arguments");
    bind_cpu(0,0,0);
    for (unsigned i=0;i<5;i++) checksum[i]=UINT64_MAX;
    if (!strcmp(argv[1],"basic")) basic();
    else if (!strcmp(argv[1],"ordered")) ordered(false,0);
    else if (!strcmp(argv[1],"tail-race")) ordered(true,0);
    else if (!strcmp(argv[1],"bootstrap")) ordered(false,1);
    else if (!strcmp(argv[1],"release-race")) simultaneous(false,false);
    else if (!strcmp(argv[1],"pending-race")) simultaneous(false,true);
    else if (!strcmp(argv[1],"try-race")) simultaneous(true,false);
    else if (!strcmp(argv[1],"nested")) exhaust();
    else if (!strcmp(argv[1],"stress")) concurrent();
    else if (!strcmp(argv[1],"fifo")) fifo(8);
    else if (!strcmp(argv[1],"capacity")) {
        for (uint32_t i=1;i<=HOBBYOS_MAX_CPUS;i++) {
            uint64_t value=(uint64_t)i*QUEUE_ARRIVAL | (uint64_t)(i*QUEUE_NODES)<<QUEUE_TAIL_SHIFT;
            CHECK(queue_head(value)==0 && spinlock_depth(value)==i,"depth-range");
            CHECK(queue_tail(value)==i*QUEUE_NODES &&
                  queue_node(queue_tail(value))==&queue_nodes[i-1][QUEUE_NODES-1],"tail-range");
        }
        fifo(LIMIT);
    }
    else CHECK(false,"case");
    drained();
    restore_cpu();
    printf("PASS case=%s size=%zu nodes=%u total=%u\n",argv[1],sizeof(spinlock_t),
           QUEUE_NODES,sequence[0]);
    return 0;
}
