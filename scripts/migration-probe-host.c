/* The real observer and CPUID store run with simulated CPU dispatch. Host
 * timestamps exercise chronology and ABI checks only, never capacity claims. */
#define _GNU_SOURCE
#include <time.h>
#include <stdarg.h>
#define main topology_cases
#include "cpu-topology-host.c"
#undef main
#define sem_init probe_sem_init
#define sem_wait probe_sem_wait
#ifndef PROBE_SOURCE
#define PROBE_SOURCE "migration_probe.c"
#endif
#include PROBE_SOURCE

uint32_t g_cpu_count;
typedef struct {
    pthread_t thread;
    task_handle_t handle;
    task_affinity_t policy;
    void (*fn)(void *);
    void *arg;
    unsigned done, slot, wake;
    uintptr_t waiting;
    uint64_t generation;
} HostTask;
static HostTask tasks[16];
static _Thread_local HostTask *current;
static _Thread_local unsigned depth;
static _Thread_local bool enabled = true;
static unsigned count, released, clocks;
static uint64_t origin;
static const char *scenario;
#define IS(s) (!strcmp(scenario,s))
#define CHECK(x, reason) do { if (!(x)) { fprintf(stderr,"MIGRATION_FAIL %s\n",reason); exit(1); } } while (0)

/* Synthetic CPUID and read-only MSRs. This executable never queries the
 * host processor. Require an acquisition outside every timed activity. */
static _Thread_local unsigned cuts;
static unsigned reads;
static bool ambient(void) { return !strncmp(scenario,"ambient",7); }
static void meter_context(void)
{
    CHECK(enabled && !depth && current && (ambient() || IS("native")),"meter_context");
    CHECK(cuts==1 || cuts==2,"meter_cuts");
    if (current->fn==runner) {
        Run *r = &run[(uintptr_t)current->arg];
        CHECK(cuts==1 ? !LOAD(&r->ready) : LOAD(&r->done) &&
              (!g_migration_probe.group[(uintptr_t)current->arg].busy || LOAD(&r->stopped)),
              "inside_group");
    } else {
        CHECK(current->fn==occupy && (cuts==1 ? !LOAD(&request) :
              LOAD(&halt) && LOAD(&gate_done[0]) && LOAD(&gate_done[1])),"inside_hops");
    }
}

bool cpu_local_arch_id(uint32_t *out)
{
    ++cuts;
    meter_context();
    *out = fixture.ids[current->slot].apic_id + IS("ambient-id");
    return true;
}

bool cpu_get_cpuid_count(uint32_t leaf,uint32_t sub,uint32_t *a,uint32_t *b,uint32_t *c,uint32_t *d)
{
    meter_context();
    CHECK(!sub && a && b && c && d,"cpuid_shape");
    *a=*b=*c=*d=0;
    if (!leaf) { *a=32; *b=0x756e6547; *d=0x49656e69; *c=0x6c65746e; }
    else if (leaf==1) {
        *a=IS("ambient-model") ? 0xb0671 : 0x90672;
        if (IS("ambient-vm")) *c = 1u<<31;
        if (!IS("ambient-no-msr")) *d = 1u<<5;
    } else if (leaf==6) {
        if (!IS("ambient-none")) {
            if (!IS("ambient-frequency")) *a = IS("ambient-core") ? 1 : 65;
            if (!IS("ambient-core")) *c=1;
        }
    } else if (leaf==0x1a) *a=fixture.types[current->slot];
    else if (leaf==0x16) *a=IS("ambient-no-base") ? 0 : 3200;
    else if (leaf>=0x80000002 && leaf<=0x80000004) {
        char brand[48]=" 12th Gen Intel(R) Core(TM) i9-12900K";
        if (IS("ambient-brand")) brand[30]='7';
        uint32_t words[4];
        memcpy(words,brand+16*(leaf-0x80000002u),16);
        *a=words[0]; *b=words[1]; *c=words[2]; *d=words[3];
    } else CHECK(0,"cpuid_leaf");
    return true;
}

bool cpu_read_msr_safe(uint32_t index,uint64_t *out)
{
    meter_context();
    CHECK(!IS("ambient-model") && !IS("ambient-brand") && !IS("ambient-vm") &&
          !IS("ambient-none") && !IS("ambient-id") && !IS("ambient-no-msr"),"unadvertised_msr");
    __atomic_add_fetch(&reads,1,__ATOMIC_RELAXED);
    if (IS("ambient-fault")) return false;
    bool e = current->slot >= 2;
    switch (index) {
    case 0x1a2: CHECK(!IS("ambient-frequency"),"unexpected_target"); *out=100u<<16; break;
    case 0x19c:
    case 0x1b1:
        CHECK(!IS("ambient-frequency") && (index==0x19c || !IS("ambient-core")),"unexpected_dts");
        *out=(IS("ambient-invalid") ? 0u : 1u<<31) |
             ((uint64_t)((index==0x1b1 ? 44 : e ? 50 : 46)-cuts)<<16);
        break;
    case 0xe7:
    case 0xe8:
        CHECK(!IS("ambient-core"),"unexpected_aperf");
        *out=(UINT64_C(1)<<40) + (index==0xe7 && IS("ambient-stalled") ? 0 :
             (uint64_t)cuts * (index==0xe7 ? 320000 : e ? 300000 : 480000));
        break;
    default: CHECK(0,"msr_index");
    }
    return true;
}

uint64_t clock_monotonic_ns(void)
{
    struct timespec now;
    assert(!clock_gettime(CLOCK_MONOTONIC,&now));
    return (uint64_t)now.tv_sec*1000000000u + now.tv_nsec;
}
void timer_sleep(uint64_t ms)
{
    struct timespec dt = {.tv_sec=ms/1000,.tv_nsec=ms%1000*1000000};
    nanosleep(&dt,NULL);
}
void schedule_voluntary(void) { sched_yield(); }
void preempt_disable(void) { CHECK(!depth && enabled,"hold_context"); ++depth; }
void preempt_enable(void)
{
    CHECK(depth==1 && current->fn==occupy,"release");
    --depth;
    __atomic_add_fetch(&released,1,__ATOMIC_RELEASE);
}
uint32_t preempt_count(void) { return depth; }
irq_flags_t irq_save(void)
{
    bool b = enabled;
    enabled = false;
    return b ? 512u : 0;
}
void irq_restore(irq_flags_t f) { enabled = !!(f & 512); }
bool irq_is_enabled(void) { return enabled; }
clocksource_id_t clocksource_current(void) { return IS("native") || ambient() ? CLOCKSOURCE_TSC : CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return IS("epoch") && clocks > 1 ? 3 : (unsigned)clocksource_current(); }
bool timer_clockevent_snapshot(timer_clockevent_snapshot_t *out)
{
    ++clocks;
    *out = (timer_clockevent_snapshot_t){.period_us=IS("period") ? 500 : 1000,
        .source=TIMER_CLOCKEVENT_BSP_LAPIC,.active=1,.configured=1,
        .total_ticks=clock_monotonic_ns()/NS_MS,.timestamp_regressions=IS("regression")};
    return true;
}
cpu_topology_result_t cpu_topology_cpu(uint32_t slot, cpu_topology_cpu_t *out)
{
    cpu_topology_result_t rc = cpu_topology_store_cpu(&store,slot,out);
    if (IS("asymmetry") && !slot) out->domains[CPU_TOPOLOGY_SMT].words[0] &= ~UINT64_C(2);
    return rc;
}
bool scheduler_local_accounting_sample(scheduler_local_accounting_sample_t *t)
{
    CHECK(!enabled && current,"accounting_context");
    if (current->fn == transfer) {
        unsigned entered = LOAD(&occupied);
        while (!LOAD(&error) && LOAD(&released)+1 < entered) sched_yield();
        current->slot = g_migration_probe.endpoint[(entered-1)%2].slot;
    }
    *t = (scheduler_local_accounting_sample_t){.slot=current->slot,.task=current->handle,.last_ns=origin};
    if (IS("lifecycle") && current->fn == runner) t->task.lifecycle_generation ^= UINT64_C(1)<<32;
    if (IS("slot") && current->fn == transfer) ++t->slot;
    return true;
}
static void *launch(void *opaque)
{
    current = opaque;
    /* These two host actors must be able to progress simultaneously even if
     * the default scheduling hint initially colocates them. Never expand the
     * caller's cpuset or change the affinity of unrelated threads. */
    if (current->fn == runner || current->fn == neighbor) {
        cpu_set_t available, target;
        CHECK(!pthread_getaffinity_np(pthread_self(),sizeof(available),&available) &&
              CPU_COUNT(&available)>=2,"host_cpus");
        int cpu = current->fn == runner ? 0 : CPU_SETSIZE-1;
        while (!CPU_ISSET(cpu,&available)) cpu += current->fn == runner ? 1 : -1;
        CPU_ZERO(&target);
        CPU_SET(cpu,&target);
        CHECK(!pthread_setaffinity_np(pthread_self(),sizeof(target),&target),"host_pin");
    }
    current->fn(current->arg);
    CHECK(enabled && depth==0,"exit_context");
    STORE(&current->done,1);
    return NULL;
}
bool thread_create_ex_handle(void (*fn)(void *), void *arg, const task_create_options_t *opt,
                             task_handle_t *handle)
{
    if (IS("create") && fn == runner) return false;
    CHECK(count < 15 && opt->task_class==TASK_CLASS_NORMAL &&
          opt->flags==(TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED) && opt->affinity,"options");
    HostTask *h = &tasks[++count];
    CHECK(task_affinity_copy(&h->policy,opt->affinity,g_cpu_count),"copy");
    unsigned pop = 0;
    for (unsigned i=0; i<g_cpu_count; ++i) {
        if (!task_mask_has(&h->policy.allowed,i)) continue;
        if (!pop) h->slot = i;
        ++pop;
    }
    CHECK(pop == (fn == transfer ? 2u : 1u),"mask");
    h->arg = arg;
    h->fn = fn;
    h->handle = *handle = (task_handle_t){count,UINT64_C(0x100000000)+count};
    return !pthread_create(&h->thread,NULL,launch,h);
}
bool scheduler_snapshot_affinity(task_handle_t key, task_affinity_t *out)
{
    *out = tasks[key.id].policy;
    if (IS("affinity")) out->allowed.words[0] ^= 4;
    return true;
}
bool scheduler_snapshot_task_by_handle(task_handle_t key, task_snapshot_t *t)
{
    HostTask *h = &tasks[key.id];
    CHECK(h->handle.lifecycle_generation==key.lifecycle_generation,"observer_lifecycle");
    if (LOAD(&h->done)) return false;
    uintptr_t sem = LOAD(&h->waiting);
    *t = (task_snapshot_t){.state=sem ? TASK_BLOCKED : TASK_RUNNING, .last_cpu_slot=h->slot,
        .wait_kind=sem ? TASK_WAIT_SEMAPHORE : TASK_WAIT_NONE, .wait_active=!!sem,
        .wait_generation=LOAD(&h->generation), .wait_object_key=sem, .on_cpu=!sem};
    return true;
}
bool scheduler_queue_snapshot(cpu_slot_t slot, scheduler_queue_snapshot_t *out)
{
    static unsigned observed;
    *out = (scheduler_queue_snapshot_t){.slot=slot,.handoffs=count+20};
    if (++observed == 1) out->normal = 1;
    if (observed == 3) ++out->handoffs;
    return true;
}
void sem_init(semaphore_t *s, int initial)
{
    CHECK(!initial && s,"private");
}
task_wait_result_t sem_wait_interruptible(semaphore_t *sem)
{
    CHECK(!LOAD(&current->waiting) && current->fn==runner,"already_parked");
    __atomic_add_fetch(&current->generation,1,__ATOMIC_RELAXED);
    STORE(&current->waiting,(uintptr_t)sem);
    while (!LOAD(&current->wake) && !LOAD(&error)) sched_yield();
    STORE(&current->waiting,0);
    STORE(&current->wake,0);
    return TASK_WAIT_RESULT_OK;
}
sem_signal_result_t sem_signal_detailed(semaphore_t *s)
{
    for (unsigned i=1; i<=count; ++i) {
        if (LOAD(&tasks[i].waiting) != (uintptr_t)s) continue;
        STORE(&tasks[i].wake,1);
        return IS("permit") ? SEM_SIGNAL_ADDED_PERMIT : SEM_SIGNAL_WOKE_WAITER;
    }
    return SEM_SIGNAL_INVALID;
}
bool sem_signal(semaphore_t *s) { return sem_signal_detailed(s)==SEM_SIGNAL_WOKE_WAITER; }
void serial_write_all(const char *s)
{
    CHECK(!strstr(s,"[CPU_ENV]") || (g_migration_probe.sealed && LOAD(&complete)),"early_environment");
    fputs(s,stdout);
}
int ksnprintf(char *dst,size_t len,const char *fmt,...)
{
    va_list args;
    va_start(args,fmt);
    int n = vsnprintf(dst,len,fmt,args);
    va_end(args);
    return n;
}
uint32_t tasktest_transport_crc32(const char *p, uint32_t n)
{
    uint32_t v = UINT32_MAX;
    while (n--) {
        v ^= (uint8_t)*p++;
        for (unsigned j=0; j<8; ++j) v = (v>>1) ^ (0xedb88320u & (0u-(v&1u)));
    }
    return ~v;
}

int main(int argc, char **argv)
{
    CHECK(argc==2,"args");
    scenario = argv[1];
    unsigned n = IS("wide") ? 130 : 6;
    setup(n,1,n > 6 ? 8 : 4);
    if (IS("amd")) fixture.vendor=0;
    if (IS("intel-b")) fixture.zero_1f=1;
    if (n==6) for (unsigned i=0; i<n; ++i) {
        apic(i, i<2 ? i : 8+2*(i-2));
        fixture.hybrid[i]=!IS("homogeneous");
        fixture.types[i]=IS("unknown") ? 0x77000088u : i<2 ? 0x40000011u : 0x20000022u;
        if (i>=2) {
            fixture.levels[i][0].ebx=1;
            fixture.caches[i][2]=cache_row(3,2,8,1024,4);
        }
    }
    collect();
    CHECK(cpu_topology_store_publish(&store)==(IS("amd") ? CPU_TOPOLOGY_FALLBACK:CPU_TOPOLOGY_OK),"cpuid");
    g_cpu_count=n;
    char *args[]={"taskmantest","migration","0","0"};
    CHECK(migration_probe_command(4,args)==64,"same_slot");
    args[3]="0001";
    CHECK(migration_probe_command(4,args)==64,"invalid_slot");
    args[3]="2048";
    CHECK(migration_probe_command(4,args)==64,"slot_bound");
    args[2]=IS("wide") ? "128" : IS("ee") ? "2" : "0";
    args[3]=IS("wide") ? "129" : IS("ee") ? "3" : (IS("pe") || ambient()) ? "2" : "1";
    origin=clock_monotonic_ns();
    int status=migration_probe_command(4,args);
    for (unsigned i=1; i<=count; ++i) CHECK(!pthread_join(tasks[i].thread,NULL),"join");
    CHECK(migration_probe_command(4,args)==1,"second_run");
    unsigned expected = IS("period") || IS("asymmetry") ? 14 : IS("epoch") || IS("regression") ? 15 :
        IS("affinity") || IS("create") ? 4 : IS("permit") ? 7 : IS("slot") || IS("lifecycle") ? 2 : 0;
    CHECK(status==!!expected && error==expected,"verdict");
    if (!status) {
        CHECK(count==10 && g_migration_probe.sealed,"coverage");
        const Sample *first = &g_migration_probe.group[0].sample[0];
        CHECK(first->switches_before == first->switches_after,"idle_handoff");
        CHECK(g_migration_probe.relation==(IS("amd") ? UNKNOWN_RELATION :
            IS("ee") || IS("pe") || ambient() ? OTHER_CORE : SAME_CORE),"relation");
        unsigned kind=IS("unknown") || IS("homogeneous") || IS("amd") || IS("wide") ?
            UNKNOWN : IS("ee") ? EFFICIENCY : PERFORMANCE;
        CHECK(g_migration_probe.endpoint[0].kind==kind,"classification");
        CHECK(g_migration_probe.endpoint[1].kind==(IS("pe") || ambient() ? EFFICIENCY : kind),"peer_type");
        unsigned per_cut = (!ambient() && !IS("native")) || IS("ambient-vm") || IS("ambient-model") ||
            IS("ambient-id") || IS("ambient-brand") || IS("ambient-none") || IS("ambient-no-msr")
            ? 0 : IS("ambient-core") || IS("ambient-frequency") ? 2 : 5;
        CHECK(reads==12*per_cut,"meter_count");
    }
    return 0;
}
