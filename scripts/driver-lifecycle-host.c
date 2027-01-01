/* The optional interposition build forces a full stop and restart between
 * the stale admission's load and compare. The regular matrix has no hooks. */
#ifdef LIFECYCLE_INTERPOSE
void lifecycle_before_cas(void *object);
#define __atomic_compare_exchange_n(p, ...) \
    (lifecycle_before_cas((p)), __atomic_compare_exchange_n((p), __VA_ARGS__))
#else
#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/drivers/driver_lifecycle.h"

static const driver_stop_proof_t clean = {
    .irq_masked = true, .irq_drained = true, .workers_drained = true,
    .controller_halted = true, .bus_master_off = true, .dma_released = true
};

static driver_snapshot_t observe(driver_lifecycle_t *life, driver_state_t state, uint64_t gen)
{
    driver_snapshot_t s;
    assert(driver_lifecycle_snapshot(life, &s));
    assert(s.state == state && s.generation == gen && s.owner_id == 42);
    assert(driver_lifecycle_generation(life) == gen);
    return s;
}

static void activate(driver_lifecycle_t *life)
{
    assert(driver_lifecycle_init(life, 42, 1));
    assert(driver_lifecycle_start(life, 2, 6) == 1);
    assert(driver_lifecycle_ready(life, 1, 3));
}

static void refused(driver_lifecycle_t *life, uint64_t gen)
{
    driver_activity_t t = {0};
    assert(!driver_activity_enter(life, gen, DRIVER_ACTIVITY_IRQ, &t));
    assert(!driver_activity_enter(life, gen, DRIVER_ACTIVITY_WORK, &t));
    assert(!driver_activity_leave(&t));
}

static void guards(void)
{
    driver_lifecycle_t l = {0}, other = {0};
    driver_activity_t work = {0}, irq = {0};
    driver_snapshot_t s = {.owner_id=99};
    assert(!driver_lifecycle_snapshot(&l, &s) && s.owner_id == 99);
    assert(!driver_lifecycle_init(NULL,42,1) && !driver_lifecycle_init(&l,0,1));
    assert(!driver_lifecycle_init(&l,UINT32_MAX,1));
    assert(!driver_lifecycle_start(&l,1,2) && !driver_lifecycle_wait(&l,1,2));
    assert(!driver_lifecycle_expire(&l,0,5));
    assert(!driver_activity_enter(NULL,1,DRIVER_ACTIVITY_WORK,&work));
    assert(!driver_activity_leave(NULL) && !driver_lifecycle_generation(NULL));
    assert(driver_lifecycle_init(&l,42,10));
    assert(!driver_lifecycle_init(&l,43,12));
    assert(!driver_lifecycle_snapshot(&l,NULL));
    assert(!driver_lifecycle_wait(&l,9,20) && !driver_lifecycle_wait(&l,10,10));
    assert(!driver_lifecycle_stop(&l,0,10,20) && !driver_lifecycle_remove(&l,0,10));
    assert(!driver_lifecycle_ready(&l,0,10) && !driver_lifecycle_fail(&l,0,10,1,1));
    assert(observe(&l,DRIVER_FOUND,0).since_ns == 10);
    assert(driver_lifecycle_wait(&l,11,25));
    assert(!driver_lifecycle_wait(&l,12,26));
    assert(observe(&l,DRIVER_WAITING,0).deadline_ns == 25);
    assert(!driver_lifecycle_start(&l,10,30) && !driver_lifecycle_start(&l,12,12));
    assert(driver_lifecycle_start(&l,12,30)==1);
    assert(!driver_lifecycle_start(&l,13,30));
    assert(!driver_lifecycle_ready(&l,2,15) && !driver_lifecycle_ready(&l,1,11));
    assert(!driver_activity_enter(&l,1,DRIVER_ACTIVITY_IRQ,&irq));
    assert(driver_activity_enter(&l,1,DRIVER_ACTIVITY_WORK,&work));
    assert(!driver_activity_enter(&l,1,DRIVER_ACTIVITY_WORK,&work));
    driver_activity_t copy = work;
    assert(!driver_activity_leave(&copy));
    assert(observe(&l,DRIVER_STARTING,1).work_active == 1);
    assert(driver_lifecycle_ready(&l,1,15));
    assert(!driver_lifecycle_ready(&l,1,16));
    assert(!driver_activity_enter(&l,1,DRIVER_ACTIVITY_WORK,NULL));
    assert(!driver_activity_enter(&l,1,(driver_activity_kind_t)99,&irq));
    assert(!driver_lifecycle_stop(&l,1,14,16) && !driver_lifecycle_stop(&l,1,16,16));
    assert(!driver_lifecycle_stop(&l,2,16,20));
    assert(!driver_lifecycle_drained(&l,1));
    assert(!driver_lifecycle_remove(&l,1,17));
    refused(&l,0);
    refused(&l,UINT64_C(0x100000001));
    /* Model an IRQ preempting a control owner. Pins must be independent. */
    __atomic_store_n(&l.control,1,__ATOMIC_RELEASE);
    assert(driver_activity_enter(&l,1,DRIVER_ACTIVITY_IRQ,&irq));
    assert(!driver_lifecycle_snapshot(&l,&s) && s.owner_id==99);
    assert(!driver_lifecycle_stop(&l,1,17,20));
    assert(driver_activity_leave(&irq));
    __atomic_store_n(&l.control,0,__ATOMIC_RELEASE);
    assert(driver_activity_enter(&l,1,DRIVER_ACTIVITY_IRQ,&irq));
    s = observe(&l,DRIVER_READY,1);
    assert(s.irq_active==1 && s.work_active==1 && !s.deadline_ns);
    activate(&other);
    assert(!driver_activity_enter(&other,1,DRIVER_ACTIVITY_WORK,&work));
    assert(!observe(&other,DRIVER_READY,1).work_active);
    assert(driver_lifecycle_stop(&l,1,18,30));
    assert(!driver_lifecycle_stop(&l,1,19,31));
    assert(!driver_lifecycle_ready(&l,1,19) && !driver_lifecycle_start(&l,19,31));
    assert(!driver_lifecycle_fail(&l,1,19,3,3));
    assert(!driver_lifecycle_finish(&l,1,19,NULL));
    assert(!driver_lifecycle_finish(&l,1,17,&clean));
    assert(!driver_lifecycle_finish(&l,2,19,&clean));
    refused(&l,1);
    assert(!driver_lifecycle_drained(&l,1));
    assert(driver_activity_leave(&irq) && !driver_activity_leave(&irq));
    assert(!driver_lifecycle_drained(&l,1));
    assert(driver_activity_leave(&work) && !driver_activity_leave(&work));
    assert(driver_lifecycle_drained(&l,1) && !driver_lifecycle_drained(&l,2));
    assert(driver_lifecycle_finish(&l,1,29,&clean));
    assert(!driver_lifecycle_finish(&l,1,29,&clean));
    assert(!driver_lifecycle_drained(&l,1));
    refused(&l,1);
    assert(!driver_lifecycle_remove(&l,2,30) && !driver_lifecycle_remove(&l,1,28));
    assert(driver_lifecycle_remove(&l,1,30) && driver_lifecycle_remove(&l,1,31));
    assert(observe(&l,DRIVER_REMOVED,1).since_ns==30);
    assert(!driver_lifecycle_start(&l,32,40) && !driver_lifecycle_init(&l,42,32));
    assert(!driver_lifecycle_stop(&l,1,32,40));
    refused(&l,1);
    assert(!strcmp(driver_state_name((driver_state_t)99),"invalid"));
    assert(!strcmp(driver_failure_name((driver_failure_t)99),"invalid"));
    puts("PASS guards states=8 independent_instances=2 preempted_control=1 repeat_remove=1");
}

static void deadlines(void)
{
    driver_lifecycle_t l = {0};
    assert(driver_lifecycle_init(&l,42,0));
    assert(driver_lifecycle_wait(&l,1,10));
    assert(!driver_lifecycle_expire(&l,1,10) && !driver_lifecycle_expire(&l,0,9));
    assert(!driver_lifecycle_start(&l,10,20));
    driver_snapshot_t s = observe(&l,DRIVER_FAILED,0);
    assert(s.failure==DRIVER_FAILURE_TIMEOUT && s.failed_state==DRIVER_WAITING);
    assert(s.failed_deadline_ns==10 && s.failure_ns==10);
    assert(driver_lifecycle_start(&l,11,20)==1);
    assert(!driver_lifecycle_ready(&l,1,20));
    s = observe(&l,DRIVER_FAILED,1);
    assert(s.failed_state==DRIVER_STARTING && s.failed_deadline_ns==20);
    assert(!driver_lifecycle_start(&l,21,30));
    assert(driver_lifecycle_stop(&l,1,21,30));
    assert(!driver_lifecycle_finish(&l,1,30,&clean));
    s = observe(&l,DRIVER_FAILED,1);
    assert(s.failed_state==DRIVER_STOPPING && s.failure_ns==30);
    assert(!driver_lifecycle_remove(&l,1,30));
    assert(driver_lifecycle_stop(&l,1,31,40));
    assert(driver_lifecycle_expire(&l,1,41));
    assert(!driver_lifecycle_finish(&l,1,42,&clean));
    assert(driver_lifecycle_stop(&l,1,42,50));
    assert(driver_lifecycle_finish(&l,1,49,&clean));
    assert(driver_lifecycle_start(&l,50,60)==2);
    assert(driver_lifecycle_stop(&l,2,61,70));
    s = observe(&l,DRIVER_STOPPING,2);
    assert(s.failure==DRIVER_FAILURE_TIMEOUT && s.failed_state==DRIVER_STARTING);
    assert(driver_lifecycle_finish(&l,2,69,&clean));
    assert(driver_lifecycle_start(&l,UINT64_MAX-3,UINT64_MAX)==3);
    assert(driver_lifecycle_ready(&l,3,UINT64_MAX-2));
    assert(!driver_lifecycle_stop(&l,3,UINT64_MAX-1,1));
    assert(driver_lifecycle_stop(&l,3,UINT64_MAX-1,UINT64_MAX));
    assert(driver_lifecycle_expire(&l,3,UINT64_MAX));
    assert(!driver_lifecycle_stop(&l,3,UINT64_MAX,UINT64_MAX));
    puts("PASS deadlines exclusive=1 waiting=1 starting=1 stopping=1 clock_wrap_refused=1");
}

static void injections(void)
{
    driver_lifecycle_t l = {0};
    assert(driver_lifecycle_init(&l,42,0));
    for (uint32_t stage=1; stage<=32; ++stage) {
        uint64_t t = stage * 10, gen = driver_lifecycle_start(&l,t,t+9);
        assert(gen==stage);
        if (stage%2) assert(driver_lifecycle_ready(&l,gen,t+1));
        driver_activity_t pin={0};
        assert(driver_activity_enter(&l,gen,DRIVER_ACTIVITY_WORK,&pin));
        assert(!driver_lifecycle_fail(&l,gen-1,t+2,stage,stage+500));
        assert(driver_lifecycle_fail(&l,gen,t+2,stage,stage+500));
        refused(&l,gen);
        assert(!driver_lifecycle_start(&l,t+3,t+9));
        assert(!driver_lifecycle_remove(&l,gen,t+3));
        driver_snapshot_t s=observe(&l,DRIVER_FAILED,gen);
        assert(s.failure==DRIVER_FAILURE_DRIVER && s.work_active==1);
        assert(s.failed_state==(stage%2 ? DRIVER_READY : DRIVER_STARTING));
        assert(driver_lifecycle_stop(&l,gen,t+3,t+9));
        assert(driver_activity_leave(&pin) && driver_lifecycle_drained(&l,gen));
        assert(driver_lifecycle_finish(&l,gen,t+4,&clean));
        s=observe(&l,DRIVER_STOPPED,gen);
        assert(s.failure_generation==gen && s.stage==stage && s.error==stage+500);
        assert(s.failure_ns==t+2 && s.proof.dma_released);
    }
    puts("PASS injections stages=32 starting=16 ready=16 cleanup=32");
}

static void proofs(void)
{
    unsigned accepted=0, refused_count=0;
    for (unsigned mask=0; mask<128; ++mask) {
        driver_stop_proof_t proof = {
            .irq_masked=mask&1, .irq_drained=mask&2, .workers_drained=mask&4,
            .controller_halted=mask&8, .bus_master_off=mask&16,
            .dma_released=mask&32, .dma_quarantined=mask&64
        };
        for (unsigned pins=0; pins<4; ++pins) {
            driver_lifecycle_t l={0};
            driver_activity_t irq={0}, work={0};
            activate(&l);
            if (pins&1) assert(driver_activity_enter(&l,1,DRIVER_ACTIVITY_IRQ,&irq));
            if (pins&2) assert(driver_activity_enter(&l,1,DRIVER_ACTIVITY_WORK,&work));
            assert(driver_lifecycle_stop(&l,1,4,10));
            assert(driver_lifecycle_drained(&l,1)==!pins);
            bool ok=driver_lifecycle_finish(&l,1,5,&proof);
            assert(ok==(mask==63 && !pins));
            if (ok) ++accepted;
            else {
                ++refused_count;
                driver_snapshot_t s=observe(&l,DRIVER_FAILED,1);
                assert(s.failure==(proof.dma_quarantined ? DRIVER_FAILURE_QUARANTINE :
                                   DRIVER_FAILURE_STOP_PROOF));
                assert(s.proof.irq_drained==(proof.irq_drained && !(pins&1)));
                assert(s.proof.workers_drained==(proof.workers_drained && !(pins&2)));
                assert(s.proof.dma_quarantined==proof.dma_quarantined);
                assert(!driver_lifecycle_remove(&l,1,6) && !driver_lifecycle_start(&l,6,10));
                assert(!driver_lifecycle_finish(&l,1,6,&clean));
                refused(&l,1);
                if (pins&1) assert(driver_activity_leave(&irq));
                if (pins&2) assert(driver_activity_leave(&work));
                assert(driver_lifecycle_stop(&l,1,7,10));
                assert(driver_lifecycle_finish(&l,1,8,&clean));
            }
            assert(driver_lifecycle_start(&l,9,20)==2);
            assert(driver_lifecycle_ready(&l,2,10));
            refused(&l,1);
            assert(!driver_lifecycle_stop(&l,1,11,20));
            assert(!driver_lifecycle_fail(&l,1,11,1,1));
            assert(!observe(&l,DRIVER_READY,2).proof.dma_released);
        }
    }
    assert(accepted==1 && refused_count==511);
    puts("PASS proof combinations=512 accepted=1 refused=511 restart_after_confirmation=512");
}

static driver_activity_t all[2][DRIVER_ACTIVITY_LIMIT];
static void capacity(void)
{
    driver_lifecycle_t l={0};
    activate(&l);
    for (unsigned i=0; i<DRIVER_ACTIVITY_LIMIT; ++i) {
        assert(driver_activity_enter(&l,1,DRIVER_ACTIVITY_IRQ,&all[0][i]));
        assert(driver_activity_enter(&l,1,DRIVER_ACTIVITY_WORK,&all[1][i]));
    }
    refused(&l,1);
    driver_snapshot_t s=observe(&l,DRIVER_READY,1);
    assert(s.irq_active==32767 && s.work_active==32767);
    assert(driver_lifecycle_stop(&l,1,4,10));
    for (unsigned i=0; i<DRIVER_ACTIVITY_LIMIT; ++i) {
        assert(driver_activity_leave(&all[0][i]));
        assert(driver_activity_leave(&all[1][i]));
    }
    assert(driver_lifecycle_drained(&l,1));
    assert(driver_lifecycle_finish(&l,1,6,&clean));
    /* Place a stopped, private test instance just before exhaustion. */
    l.snapshot.generation=DRIVER_GENERATION_LIMIT-1;
    l.gate=l.snapshot.generation<<32;
    uint64_t last=driver_lifecycle_start(&l,7,10);
    assert(last==DRIVER_GENERATION_LIMIT && driver_lifecycle_ready(&l,last,8));
    refused(&l,1);
    assert(driver_lifecycle_stop(&l,last,9,12));
    assert(driver_lifecycle_finish(&l,last,10,&clean));
    assert(!driver_lifecycle_start(&l,11,21));
    assert(driver_lifecycle_remove(&l,last,12));
    puts("PASS capacity irq=32767 work=32767 wrap_refused=1");
}

enum { THREADS=8, ROUNDS=256 };
static driver_lifecycle_t shared;
static pthread_barrier_t rendezvous;
static bool admitted[THREADS];

static void meet(void)
{
    int result=pthread_barrier_wait(&rendezvous);
    assert(!result || result==PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *participant(void *context)
{
    uintptr_t id=(uintptr_t)context;
    driver_activity_kind_t kind=id%2 ? DRIVER_ACTIVITY_WORK : DRIVER_ACTIVITY_IRQ;
    for (unsigned g=1; g<=ROUNDS; ++g) {
        driver_activity_t pin={0};
        meet();
        if (g>1) refused(&shared,g-1);
        admitted[id]=driver_activity_enter(&shared,g,kind,&pin);
        meet();
        meet();
        refused(&shared,g);
        if (admitted[id]) {
            assert(pin.generation==g && pin.instance==&shared);
            assert(driver_activity_leave(&pin));
            assert(!driver_activity_leave(&pin));
        }
        meet();
    }
    return NULL;
}

static void launch(pthread_t *threads, void *(*entry)(void *))
{
    assert(!pthread_barrier_init(&rendezvous,NULL,THREADS+1));
    for (uintptr_t i=0; i<THREADS; ++i)
        assert(!pthread_create(&threads[i],NULL,entry,(void *)i));
}

static void join(pthread_t *threads)
{
    for (unsigned i=0; i<THREADS; ++i) assert(!pthread_join(threads[i],NULL));
    assert(!pthread_barrier_destroy(&rendezvous));
}

static void race(void)
{
    pthread_t threads[THREADS];
    assert(driver_lifecycle_init(&shared,42,1));
    launch(threads,participant);
    for (unsigned g=1; g<=ROUNDS; ++g) {
        uint64_t t=g*10;
        assert(driver_lifecycle_start(&shared,t,t+9)==g);
        assert(driver_lifecycle_ready(&shared,g,t+1));
        if (g%3==0) assert(driver_lifecycle_stop(&shared,g,t+2,t+9));
        meet();
        if (g%3==1) assert(driver_lifecycle_stop(&shared,g,t+2,t+9));
        meet();
        if (g%3==2) assert(driver_lifecycle_stop(&shared,g,t+2,t+9));
        unsigned irq=0, work=0;
        for (unsigned j=0; j<THREADS; ++j) {
            if (g%3==0) assert(!admitted[j]);
            if (g%3==2) assert(admitted[j]);
            if (admitted[j]) {
                if (j%2) ++work;
                else ++irq;
            }
        }
        driver_snapshot_t s=observe(&shared,DRIVER_STOPPING,g);
        assert(s.irq_active==irq && s.work_active==work);
        assert(driver_lifecycle_drained(&shared,g)==!(irq+work));
        meet();
        meet();
        assert(driver_lifecycle_drained(&shared,g));
        assert(driver_lifecycle_finish(&shared,g,t+3,&clean));
        assert(!observe(&shared,DRIVER_STOPPED,g).work_active);
    }
    join(threads);
    assert(driver_lifecycle_remove(&shared,ROUNDS,ROUNDS*10+4));
    puts("PASS race threads=8 rounds=256 before=85 concurrent=86 after=85");
}

static void *contender(void *context)
{
    uintptr_t i=(uintptr_t)context;
    for (unsigned op=0; op<5; ++op) {
        meet();
        switch(op) {
        case 0: admitted[i]=driver_lifecycle_start(&shared,2,10)==1; break;
        case 1: admitted[i]=driver_lifecycle_ready(&shared,1,3); break;
        case 2: admitted[i]=driver_lifecycle_stop(&shared,1,4,10); break;
        case 3: admitted[i]=driver_lifecycle_finish(&shared,1,5,&clean); break;
        default: admitted[i]=driver_lifecycle_remove(&shared,1,6); break;
        }
        meet();
    }
    return NULL;
}

static void controls(void)
{
    pthread_t threads[THREADS];
    const driver_state_t states[]={DRIVER_STARTING,DRIVER_READY,DRIVER_STOPPING,DRIVER_STOPPED,DRIVER_REMOVED};
    assert(driver_lifecycle_init(&shared,42,1));
    launch(threads,contender);
    for (unsigned op=0; op<5; ++op) {
        meet();
        meet();
        unsigned wins=0;
        for (unsigned i=0; i<THREADS; ++i) wins+=admitted[i];
        assert(op==4 ? wins>=1 : wins==1);
        assert(observe(&shared,states[op],1).since_ns==op+2);
    }
    join(threads);
    puts("PASS control threads=8 unique_transitions=4 idempotent=1");
}

static unsigned observing, done;
static void *observer(void *unused)
{
    (void)unused;
    for (;;) {
        driver_snapshot_t s;
        if (driver_lifecycle_snapshot(&shared,&s)) {
            assert(s.owner_id==42 && s.since_ns==s.last_ns && !s.irq_active && !s.work_active);
            uint64_t t=10*s.generation;
            switch(s.state) {
            case DRIVER_FOUND: assert(!s.generation && s.since_ns==1); break;
            case DRIVER_STARTING: assert(s.since_ns==t && s.deadline_ns==t+2); break;
            case DRIVER_READY: assert(s.since_ns==t+1 && !s.deadline_ns); break;
            case DRIVER_STOPPING: assert(s.since_ns==t+2 && s.deadline_ns==t+5); break;
            case DRIVER_STOPPED: assert(s.since_ns==t+3 && !s.deadline_ns); break;
            default: assert(0);
            }
            assert(s.proof.dma_released==(s.state==DRIVER_STOPPED));
            __atomic_store_n(&observing,1,__ATOMIC_RELEASE);
        }
        if (__atomic_load_n(&done,__ATOMIC_ACQUIRE)) return NULL;
        sched_yield();
    }
}

#define TRY_CONTROL(action) do { \
    unsigned attempts=0; \
    while (!(action)) { assert(++attempts<100000); sched_yield(); } \
} while (0)

static void snapshots(void)
{
    pthread_t thread;
    assert(driver_lifecycle_init(&shared,42,1));
    assert(!pthread_create(&thread,NULL,observer,NULL));
    TRY_CONTROL(__atomic_load_n(&observing,__ATOMIC_ACQUIRE));
    for (unsigned g=1; g<=4096; ++g) {
        uint64_t t=g*10;
        TRY_CONTROL(driver_lifecycle_start(&shared,t,t+2)==g);
        TRY_CONTROL(driver_lifecycle_ready(&shared,g,t+1));
        TRY_CONTROL(driver_lifecycle_stop(&shared,g,t+2,t+5));
        TRY_CONTROL(driver_lifecycle_finish(&shared,g,t+3,&clean));
    }
    __atomic_store_n(&done,1,__ATOMIC_RELEASE);
    assert(!pthread_join(thread,NULL));
    observe(&shared,DRIVER_STOPPED,4096);
    puts("PASS snapshot generations=4096 coherent=1");
}

static bool inject;
static unsigned interrupted;
void lifecycle_before_cas(void *object)
{
    if (!inject || object!=&shared.gate) return;
    inject=false;
    ++interrupted;
    assert(driver_lifecycle_stop(&shared,1,4,10));
    assert(driver_lifecycle_drained(&shared,1));
    assert(driver_lifecycle_finish(&shared,1,5,&clean));
    assert(driver_lifecycle_start(&shared,6,10)==2);
    assert(driver_lifecycle_ready(&shared,2,7));
}

static void aba(void)
{
    activate(&shared);
    inject=true;
    driver_activity_t pin={0};
    assert(!driver_activity_enter(&shared,1,DRIVER_ACTIVITY_IRQ,&pin));
    assert(interrupted==1 && !inject);
    assert(!observe(&shared,DRIVER_READY,2).irq_active);
    assert(driver_activity_enter(&shared,2,DRIVER_ACTIVITY_IRQ,&pin));
    assert(driver_activity_leave(&pin));
    puts("PASS stale_compare old=1 new=2 rejected=1");
}

int main(int argc, char **argv)
{
    assert(argc==2);
#define RUN(key) if (!strcmp(argv[1],#key)) { key(); return 0; }
    RUN(guards)
    RUN(deadlines)
    RUN(proofs)
    RUN(injections)
    RUN(capacity)
    RUN(race)
    RUN(controls)
    RUN(snapshots)
    RUN(aba)
    return 2;
}
#endif
