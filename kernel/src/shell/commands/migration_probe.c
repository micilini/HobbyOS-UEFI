#ifdef HOBBYOS_SCALING_PROBE
#ifndef HOBBYOS_SELFTEST
#error Migration measurement requires SELFTEST
#endif
#include "migration_probe.h"
#include "cmd_tasktest.h"
#include "../../core/clock.h"
#include "../../core/clocksource.h"
#include "../../core/preempt.h"
#include "../../core/scheduler.h"
#include "../../core/semaphore.h"
#include "../../cpu/cpu.h"
#include "../../drivers/serial.h"
#include "../../drivers/timer.h"
#include "../../libc/string.h"
#include "../../libc/memory.h"

/* One pair per boot. All communication and task arguments have boot lifetime,
 * including on timeout. Only the runner and its pinned peer execute the load.
 * A third slot supervises the sleep and verifies the physical off-CPU state. */
enum {
    GROUPS = 4, SAMPLES = 10, HOPS = 8, WARM = 4096, SHORT = 16384, LONG = 524288,
};
enum { UNKNOWN, PERFORMANCE, EFFICIENCY };
enum { UNKNOWN_RELATION, SAME_CORE, OTHER_CORE };
#define NS_MS UINT64_C(1000000)
#define RUN_LIMIT (UINT64_C(30000) * NS_MS)
#define HOLD_LIMIT (UINT64_C(250) * NS_MS)

typedef struct {
    uint64_t slot, apic, source, reason, package, core, thread, shift;
    uint64_t hybrid, known, raw, model, kind;
} Endpoint;

typedef struct {
    task_handle_t task;
    uint64_t slot, ns, cpu;
} Stamp;

typedef struct {
    uint64_t generation, idle_begin, idle_end, switches_before, switches_after;
    uint64_t issue, delivered, rounds, result, peer_before, peer_after;
    Stamp resumed, begin, end;
} Sample;

typedef struct {
    uint64_t slot, busy;
    task_handle_t subject, peer;
    Stamp entered, exited;
    uint64_t batches, checksum;
    Sample sample[SAMPLES];
} Group;

typedef struct {
    Stamp entered, released;
} Occupancy;

typedef struct {
    Stamp before, resumed, finished;
    uint64_t result;
} Hop;

typedef struct {
    uint64_t schema, bytes, cpus, source, epoch, period, ticks0, ticks1;
    uint64_t start, end, observer, relation, short_work, long_work, warm, samples, hops, sealed;
    Endpoint endpoint[2];
    task_handle_t supervisor, subject, gate[2];
    Group group[GROUPS];
    Occupancy occupancy[HOPS+1];
    Hop hop[HOPS];
} Probe;

_Static_assert(sizeof(Sample) == 26*8 && sizeof(Group) == (18+26*SAMPLES)*8 &&
               sizeof(Endpoint) == 13*8 && sizeof(Hop) == 16*8 &&
               sizeof(Probe) == (52+GROUPS*(18+26*SAMPLES)+(HOPS+1)*10+HOPS*16)*8,
               "Migration probe ABI");
static Probe g_migration_probe;
static cpu_topology_cpu_t topology[2];
static unsigned used, error, started, complete;
#define LOAD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)

typedef struct {
    semaphore_t wake;
    unsigned started, ready, measured, done, stopped;
    uint64_t progress;
} Run;
static Run run[GROUPS];
static unsigned request, occupied, halt, gate_done[2], moved;

/* Independent diagnostic channel. Never extend Probe, change its CRC or
 * use a meter to qualify a clock. Each row belongs to a pinned actor and
 * brackets either ten samples or the entire set of bidirectional hops. */
enum { ENV_TARGET, ENV_CORE, ENV_PACKAGE, ENV_APERF, ENV_MPERF, ENV_METERS };
typedef struct {
    uint64_t first, last, raw[ENV_METERS];
    uint32_t signature, apic, reference_mhz, advertised, read;
    const char *reason;
} Environment;
static Environment environment[GROUPS + 2][2];
static unsigned gate_sampled[2];

static bool environment_candidate(void)
{
    const Probe *p = &g_migration_probe;
    return p->source != CLOCKSOURCE_KVM && p->endpoint[0].kind && p->endpoint[1].kind;
}

static bool environment_brand(void)
{
    static const char model[] = "12th Gen Intel(R) Core(TM) i9-12900K";
    uint32_t words[12];
    for (unsigned i=0; i<3; ++i) {
        uint32_t *w = words + 4*i;
        if (!cpu_get_cpuid_count(0x80000002u+i,0,w,w+1,w+2,w+3)) return false;
    }
    const char *brand = (const char *)words;
    unsigned first=0, end=sizeof(words);
    while (first<end && brand[first]==' ') ++first;
    while (first<end && (!brand[end-1] || brand[end-1]==' ')) --end;
    return end-first == sizeof(model)-1 && !memcmp(brand+first,model,sizeof(model)-1);
}

static const char *environment_read(Environment *s, const Endpoint *endpoint)
{
    uint32_t a,b,c,d;
    if (!cpu_local_arch_id(&s->apic) || s->apic != endpoint->apic) return "identity";
    if (!cpu_get_cpuid_count(0,0,&a,&b,&c,&d) || b != 0x756e6547u ||
        d != 0x49656e69u || c != 0x6c65746eu) return "vendor";
    if (!cpu_get_cpuid_count(1,0,&s->signature,&b,&c,&d)) return "leaf1";
    if (c & (1u<<31)) return "hypervisor";
    if (!(d & (1u<<5))) return "no_msr";
    if ((s->signature & 0xfffffff0u) != 0x00090670u || !environment_brand()) return "model";
    if (!cpu_get_cpuid_count(0x1au,0,&a,&b,&c,&d) ||
        a != ((endpoint->raw<<24) | endpoint->model)) return "core_type";
    if (!cpu_get_cpuid_count(6,0,&a,&b,&c,&d)) return "leaf6";

    /* The thermal target is model-specific. Never read it without a
     * corresponding sensor. The register values and read status travel
     * separately, so a fault or invalid sensor cannot masquerade as 0 C. */
    if (a & 1u) s->advertised |= (1u<<ENV_CORE) | (1u<<ENV_TARGET);
    if (a & (1u<<6)) s->advertised |= (1u<<ENV_PACKAGE) | (1u<<ENV_TARGET);
    if (c & 1u) {
        s->advertised |= (1u<<ENV_APERF) | (1u<<ENV_MPERF);
        if (cpu_get_cpuid_count(0x16u,0,&a,&b,&c,&d)) s->reference_mhz = a & 0xffffu;
    }
    if (!s->advertised) return "no_meters";
    static const uint32_t index[ENV_METERS] = {0x1a2,0x19c,0x1b1,0xe8,0xe7};
    for (unsigned i=0; i<ENV_METERS; ++i)
        if ((s->advertised & (1u<<i)) && cpu_read_msr_safe(index[i],&s->raw[i]))
            s->read |= 1u<<i;
    return s->read == s->advertised ? "observed" : "msr_unavailable";
}

static void environment_sample(unsigned window, unsigned closing)
{
    Environment *s = &environment[window][closing];
    if (!environment_candidate()) {
        s->reason = g_migration_probe.source == CLOCKSOURCE_KVM ? "virtual" : "unclassified";
        return;
    }
    unsigned side = window < GROUPS ? window/2 : window-GROUPS;
    s->first = clock_monotonic_ns();
    s->reason = environment_read(s,&g_migration_probe.endpoint[side]);
    s->last = clock_monotonic_ns();
}

static bool refuse(unsigned code)
{
    unsigned expected = 0;
    __atomic_compare_exchange_n(&error, &expected, code, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return false;
}

static bool active(void)
{
    return !LOAD(&error) &&
        (clock_monotonic_ns() - g_migration_probe.start < RUN_LIMIT || refuse(1));
}

static unsigned classify(const cpu_topology_cpu_t *cpu)
{
    if (!cpu->source || !cpu->hybrid || !cpu->core_type_known) return UNKNOWN;
    if (cpu->core_type_raw == 0x40) return PERFORMANCE;
    if (cpu->core_type_raw == 0x20) return EFFICIENCY;
    return UNKNOWN;
}

static bool describe_pair(unsigned a, unsigned b)
{
    Probe *p = &g_migration_probe;
    for (unsigned i=0; i<2; ++i) {
        unsigned slot = i ? b : a;
        cpu_topology_cpu_t *t = &topology[i];
        cpu_topology_result_t rc = cpu_topology_cpu(slot, t);
        if ((rc != CPU_TOPOLOGY_OK && rc != CPU_TOPOLOGY_FALLBACK) ||
            t->slot != slot || !t->generation || !task_mask_has(&t->domains[CPU_TOPOLOGY_SMT], slot) ||
            (rc == CPU_TOPOLOGY_OK) != !!t->source) return false;
        p->endpoint[i] = (Endpoint){slot,t->apic_id,t->source,t->reason,t->package_key,t->core_key,
            t->thread_id,t->smt_shift,t->hybrid,t->core_type_known,t->core_type_raw,
            t->native_model_id,classify(t)};
    }
    if (topology[0].apic_id == topology[1].apic_id ||
        topology[0].generation != topology[1].generation) return false;
    bool sibling = task_mask_has(&topology[0].domains[CPU_TOPOLOGY_SMT], b);
    if (sibling != task_mask_has(&topology[1].domains[CPU_TOPOLOGY_SMT], a)) return false;
    if (topology[0].source && topology[1].source) {
        if (sibling != (topology[0].core_key == topology[1].core_key)) return false;
        p->relation = sibling ? SAME_CORE : OTHER_CORE;
    } else p->relation = UNKNOWN_RELATION;
    for (unsigned i=0; i<g_cpu_count; ++i)
        if (i != a && i != b) { p->observer = i; return true; }
    return false;
}

static bool same(task_handle_t a, task_handle_t b)
{
    return a.id && a.id == b.id && a.lifecycle_generation &&
           a.lifecycle_generation == b.lifecycle_generation;
}

/* As in the display cost probe, charge only this task's run time, including
 * its current partial interval up to the wall timestamp. */
static bool stamp(Stamp *s, task_handle_t expected, unsigned slot)
{
    scheduler_local_accounting_sample_t t;
    irq_flags_t f = irq_save();
    bool ok = scheduler_local_accounting_sample(&t);
    uint64_t now = clock_monotonic_ns();
    irq_restore(f);
    if (!ok || !same(t.task, expected) || t.slot != slot || now < t.last_ns ||
        now-t.last_ns > UINT64_MAX-t.runtime_ns) return refuse(2);
    *s = (Stamp){t.task, t.slot, now, t.runtime_ns + (now-t.last_ns)};
    return true;
}

static bool spawn(task_handle_t *h, const char *name, void (*fn)(void *), unsigned arg,
                  unsigned a, unsigned b)
{
    cpu_topology_mask_t mask = {0};
    if (!task_mask_add(&mask,a) || !task_mask_add(&mask,b)) return refuse(3);
    task_create_options_t opt = {.name=name, .task_class=TASK_CLASS_NORMAL,
        .flags=TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED, .affinity=&mask};
    task_affinity_t policy;
    return (thread_create_ex_handle(fn, (void *)(uintptr_t)arg, &opt, h) &&
        scheduler_snapshot_affinity(*h, &policy) && policy.restricted &&
        !memcmp(&mask, &policy.allowed, sizeof(mask))) || refuse(4);
}

static bool retired(task_handle_t handle)
{
    task_snapshot_t state;
    while (active() && scheduler_snapshot_task_by_handle(handle, &state)) timer_sleep(1);
    return active();
}

static uint64_t work(uint64_t value, unsigned rounds)
{
    for (unsigned i=0; i<rounds; ++i) {
        value = value * UINT64_C(1664525) + UINT64_C(1013904223);
        __asm__ volatile("" : "+r"(value));
    }
    return value;
}

static void neighbor(void *opaque)
{
    unsigned g = (uintptr_t)opaque;
    Group *group = &g_migration_probe.group[g];
    unsigned peer = g_migration_probe.endpoint[1-g/2].slot;
    Run *r = &run[g];
    while (active() && !LOAD(&r->started)) timer_sleep(1);
    /* The first ready publication follows the opening observation. */
    if (environment_candidate())
        while (active() && !LOAD(&r->ready)) timer_sleep(1);
    if (!active() || !stamp(&group->entered,group->peer,peer)) return;
    uint64_t batches = 0, x = 1;
    while (!LOAD(&r->done)) {
        x = work(x, 256);
        STORE(&r->progress, ++batches);
        if (!(batches & 255) && !active()) return;
    }
    group->batches = batches;
    group->checksum = x;
    if (stamp(&group->exited,group->peer,peer)) STORE(&r->stopped, 1);
}

static void runner(void *opaque)
{
    unsigned g = (uintptr_t)opaque;
    Group *group = &g_migration_probe.group[g];
    Run *r = &run[g];
    while (active() && !LOAD(&r->started)) timer_sleep(1);
    if (!active()) return;
    environment_sample(g,0);
    for (unsigned i=0; i<SAMPLES && active(); ++i) {
        Sample *s = &group->sample[i];
        s->rounds = ((i ^ g) & 1u) ? LONG : SHORT;
        STORE(&r->ready, i+1);
        if (sem_wait_interruptible(&r->wake) != TASK_WAIT_RESULT_OK) { refuse(5); return; }
        if (!stamp(&s->resumed,group->subject,group->slot) || !active()) return;
        /* Observe a fresh heartbeat before warmup. Keep this synchronization
         * outside the timed work and count progress strictly inside it. */
        if (group->busy) {
            uint64_t beat = LOAD(&r->progress);
            while (LOAD(&r->progress) == beat) {
                if (!active()) return;
                spin_cpu_relax();
            }
        }
        uint64_t x = work(1, WARM);
        if (!stamp(&s->begin,group->subject,group->slot)) return;
        s->peer_before = LOAD(&r->progress);
        s->result = work(x, s->rounds);
        s->peer_after = LOAD(&r->progress);
        if (!stamp(&s->end,group->subject,group->slot)) return;
        if (s->end.ns <= s->begin.ns || s->end.cpu <= s->begin.cpu ||
            s->end.cpu-s->begin.cpu > s->end.ns-s->begin.ns ||
            s->peer_before > s->peer_after || group->busy != !!s->peer_before) {
            refuse(6);
            return;
        }
        STORE(&r->measured, i+1);
    }
    STORE(&r->done, 1);
    if (environment_candidate() && group->busy)
        while (active() && !LOAD(&r->stopped)) timer_sleep(1);
    if (active()) environment_sample(g,1);
}

static bool idle(unsigned slot, uint64_t *switches)
{
    scheduler_queue_snapshot_t q;
    if (!scheduler_queue_snapshot(slot,&q) || q.slot != slot ||
        q.current.id != q.idle.id || q.current.lifecycle_generation != q.idle.lifecycle_generation ||
        q.interactive || q.normal || q.reserved) return false;
    *switches = q.handoffs;
    return true;
}

/* Two stable idle cuts with no intervening handoff show scheduler idleness.
 * This does not identify a hardware C-state. The signal can return after
 * the target has already resumed; the recorded lower bound is its issue. */
static bool wake(unsigned g, unsigned i)
{
    Group *group = &g_migration_probe.group[g];
    Sample *s = &group->sample[i];
    Run *r = &run[g];
    task_snapshot_t task;
    while (active()) {
        if (LOAD(&r->ready) == i+1 && (!group->busy || LOAD(&r->progress)) &&
            scheduler_snapshot_task_by_handle(group->subject, &task) &&
            task.state == TASK_BLOCKED && !task.on_cpu && task.wait_active &&
            task.wait_kind == TASK_WAIT_SEMAPHORE && task.wait_object_key == (uintptr_t)&r->wake &&
            task.last_cpu_slot == group->slot && task.wait_generation &&
            idle(group->slot, &s->switches_before)) {
            s->generation = task.wait_generation;
            s->idle_begin = clock_monotonic_ns();
            timer_sleep(3);
            s->idle_end = clock_monotonic_ns();
            if (s->idle_end-s->idle_begin >= NS_MS && idle(group->slot,&s->switches_after) &&
                s->switches_before == s->switches_after) {
                s->issue = clock_monotonic_ns();
                if (sem_signal_detailed(&r->wake) != SEM_SIGNAL_WOKE_WAITER) return refuse(7);
                s->delivered = clock_monotonic_ns();
                while (active() && LOAD(&r->measured) != i+1) timer_sleep(1);
                return active() && (s->resumed.ns >= s->issue || refuse(8));
            }
        }
        timer_sleep(1);
    }
    return false;
}

static bool capacity(unsigned g)
{
    Probe *p = &g_migration_probe;
    Group *group = &p->group[g];
    unsigned target = p->endpoint[g/2].slot, peer = p->endpoint[1-g/2].slot;
    group->slot = target;
    group->busy = g & 1u;
    Run *r = &run[g];
    sem_init(&r->wake, 0);
    if ((group->busy && !spawn(&group->peer,"probe-neighbor",neighbor,g,peer,peer)) ||
        !spawn(&group->subject,"probe-runner",runner,g,target,target)) return false;
    STORE(&r->started, 1);
    unsigned overlap = 0;
    for (unsigned i=0; i<SAMPLES; ++i) {
        if (!wake(g,i)) {
            (void)sem_signal(&r->wake);
            return false;
        }
        Sample *s = &group->sample[i];
        if (s->peer_after > s->peer_before) overlap |= s->rounds == LONG ? 2u : 1u;
    }
    while (active() && (!LOAD(&r->done) || (group->busy && !LOAD(&r->stopped)))) timer_sleep(1);
    if (overlap != (group->busy ? 3u : 0u)) return refuse(9);
    return retired(group->subject) && (!group->busy || retired(group->peer));
}

/* The two pinned occupants alternate. Once the source occupant has entered,
 * the previous destination occupant can yield. No queue or scheduler lock is
 * held across the wait. Interrupts and the periodic timer keep running. */
static void occupy(void *opaque)
{
    unsigned side = (uintptr_t)opaque;
    Probe *p = &g_migration_probe;
    environment_sample(GROUPS+side,0);
    STORE(&gate_sampled[side],1);
    for (unsigned i=1-side; i<=HOPS && active(); i+=2) {
        while (active() && LOAD(&request) != i+1) timer_sleep(1);
        if (!active()) return;
        Occupancy *o = &p->occupancy[i];
        unsigned slot = p->endpoint[side].slot;
        preempt_disable();
        if (!irq_is_enabled() || preempt_count() != 1 || !stamp(&o->entered,p->gate[side],slot)) {
            refuse(10);
        } else {
            STORE(&occupied, i+1);
            while (!LOAD(&halt) && !LOAD(&error) && LOAD(&occupied) == i+1) {
                if (clock_monotonic_ns()-o->entered.ns >= HOLD_LIMIT) { refuse(11); break; }
                spin_cpu_relax();
            }
            if (!stamp(&o->released,p->gate[side],slot) ||
                o->released.ns-o->entered.ns >= HOLD_LIMIT) refuse(12);
        }
        preempt_enable();
    }
    STORE(&gate_done[side], 1);
    if (environment_candidate())
        while (active() && (!LOAD(&halt) || !LOAD(&gate_done[1-side]))) timer_sleep(1);
    if (active()) environment_sample(GROUPS+side,1);
}

static void transfer(void *opaque)
{
    (void)opaque;
    Probe *p = &g_migration_probe;
    while (active() && !LOAD(&occupied)) schedule_voluntary();
    for (unsigned i=0; i<HOPS && active(); ++i) {
        Hop *h = &p->hop[i];
        unsigned from = p->endpoint[i%2].slot, to = p->endpoint[1-i%2].slot;
        uint64_t x = work(1, WARM);
        if (!stamp(&h->before,p->subject,from)) return;
        STORE(&request, i+2);
        do { schedule_voluntary(); } while (active() && LOAD(&occupied) != i+2);
        if (!active() || !stamp(&h->resumed,p->subject,to)) return;
        h->result = work(x, SHORT);
        if (!stamp(&h->finished,p->subject,to)) return;
    }
    STORE(&halt, 1);
    STORE(&moved, 1);
}

static bool mobility(void)
{
    Probe *p = &g_migration_probe;
    for (unsigned i=0; i<2; ++i) {
        unsigned slot = p->endpoint[i].slot;
        if (!spawn(&p->gate[i],"probe-occupant",occupy,i,slot,slot)) return false;
    }
    if (environment_candidate()) {
        while (active() && (!LOAD(&gate_sampled[0]) || !LOAD(&gate_sampled[1]))) timer_sleep(1);
        if (!active()) return false;
    }
    if (!spawn(&p->subject,"probe-migrant",transfer,0,p->endpoint[0].slot,p->endpoint[1].slot))
        return false;
    STORE(&request, 1);
    while (active() && (!LOAD(&gate_done[0]) || !LOAD(&gate_done[1]) || !LOAD(&moved)))
        timer_sleep(1);
    if (!active()) return false;
    for (unsigned i=0; i<HOPS; ++i) {
        Hop *h = &p->hop[i];
        Occupancy *o = &p->occupancy[i];
        if (o->entered.ns > h->before.ns || h->before.ns > o[1].entered.ns ||
            o[1].entered.ns > o->released.ns || o->released.ns > h->resumed.ns ||
            h->resumed.ns >= h->finished.ns || h->finished.ns > o[1].released.ns)
            return refuse(13);
    }
    return retired(p->subject) && retired(p->gate[0]) && retired(p->gate[1]);
}

static void supervise(void *opaque)
{
    (void)opaque;
    Probe *p = &g_migration_probe;
    while (active() && !LOAD(&started)) timer_sleep(1);
    Stamp s;
    if (!active() || !stamp(&s,p->supervisor,p->observer)) return;
    for (unsigned g=0; g<GROUPS; ++g) if (!capacity(g)) return;
    if (mobility()) STORE(&complete, 1);
}

static bool parse_slot(const char *s, unsigned *value)
{
    if (!s || !*s || (*s == '0' && s[1])) return false;
    unsigned n = 0;
    do {
        if (*s < '0' || *s > '9') return false;
        n = n*10 + *s-'0';
        if (n >= g_cpu_count || n >= HOBBYOS_MAX_CPUS) return false;
    } while (*++s);
    *value = n;
    return true;
}

/* Separate framing is intentional. The legacy reader sees exactly the
 * original MIGRATION stream. Both channels share the sealed Probe CRC. */
static bool publish_environment(const Probe *p)
{
    char line[512];
    uint32_t crc = tasktest_transport_crc32((const char *)p,sizeof(*p));
    for (unsigned w=0; w<GROUPS+2; ++w) {
        unsigned side = w < GROUPS ? w/2 : w-GROUPS;
        for (unsigned j=0; j<2; ++j) {
            const Environment *s = &environment[w][j];
            if (!s->reason) return false;
            int n = ksnprintf(line,sizeof(line),
                "[CPU_ENV] v=1 probe=%x window=%u end=%u slot=%u apic=%u reason=%s "
                "sig=%x base=%u advertised=%x read=%x first=%llu last=%llu "
                "target=%llx core=%llx package=%llx aperf=%llx mperf=%llx",
                crc,w,j,(unsigned)p->endpoint[side].slot,s->apic,s->reason,
                s->signature,s->reference_mhz,s->advertised,s->read,
                (unsigned long long)s->first,(unsigned long long)s->last,
                (unsigned long long)s->raw[ENV_TARGET],(unsigned long long)s->raw[ENV_CORE],
                (unsigned long long)s->raw[ENV_PACKAGE],(unsigned long long)s->raw[ENV_APERF],
                (unsigned long long)s->raw[ENV_MPERF]);
            if (n <= 0 || (unsigned)n >= sizeof(line)) return false;
            int tail = ksnprintf(line+n,sizeof(line)-n," crc=%x\n",tasktest_transport_crc32(line,n));
            if (tail <= 0 || (unsigned)tail >= sizeof(line)-n) return false;
            serial_write_all(line);
        }
    }
    return true;
}

/* Export the exact sealed bytes, independently readable over TX-only UART.
 * No per-sample printing inside the acquisition. */
static bool publish(const Probe *p)
{
    static const char hex[] = "0123456789abcdef";
    const uint8_t *data = (const uint8_t *)p;
    char line[192];
    for (unsigned off=0; off<sizeof(*p); off+=64) {
        int n = ksnprintf(line,sizeof(line),"[MIGRATION][RAW] offset=%u data=",off);
        if (n <= 0 || (unsigned)n+130 > sizeof(line)) return false;
        for (unsigned j=off; j<sizeof(*p) && j<off+64; ++j) {
            line[n++] = hex[data[j] >> 4];
            line[n++] = hex[data[j] & 15];
        }
        line[n++] = '\n';
        line[n] = 0;
        serial_write_all(line);
    }
    int n = ksnprintf(line,sizeof(line),"[MIGRATION] COMPLETE bytes=%u crc=%x\n",
            (unsigned)sizeof(*p),tasktest_transport_crc32((const char *)p,sizeof(*p)));
    if (n <= 0 || (unsigned)n >= sizeof(line)) return false;
    serial_write_all(line);
    return true;
}

int migration_probe_command(int argc, char **argv)
{
    unsigned a, b, expected = 0;
    if (argc != 4 || !argv || !parse_slot(argv[2],&a) || !parse_slot(argv[3],&b) ||
        a == b || g_cpu_count < 3 || g_cpu_count > HOBBYOS_MAX_CPUS) return 64;
    if (!__atomic_compare_exchange_n(&used,&expected,1,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
        return 1;
    Probe *p = &g_migration_probe;
    timer_clockevent_snapshot_t timer;
    p->schema = 1;
    p->bytes = sizeof(*p);
    p->cpus = g_cpu_count;
    p->source = clocksource_current();
    p->epoch = clocksource_epoch();
    p->short_work = SHORT;
    p->long_work = LONG;
    p->warm = WARM;
    p->samples = SAMPLES;
    p->hops = HOPS;
    if (!irq_is_enabled() || !p->epoch ||
        (p->source != CLOCKSOURCE_KVM && p->source != CLOCKSOURCE_TSC && p->source != CLOCKSOURCE_HPET) ||
        !timer_clockevent_snapshot(&timer) || !timer.active ||
        timer.source != TIMER_CLOCKEVENT_BSP_LAPIC || timer.period_us != 1000 ||
        !describe_pair(a,b)) { refuse(14); goto failed; }
    p->period = timer.period_us;
    p->ticks0 = timer.total_ticks;
    serial_write_all("[MIGRATION] BEGIN\n");
    p->start = clock_monotonic_ns();
    if (!spawn(&p->supervisor,"probe-supervisor",supervise,0,p->observer,p->observer))
        goto failed;
    STORE(&started, 1);
    while (active() && !LOAD(&complete)) timer_sleep(10);
    if (!active() || !retired(p->supervisor)) goto failed;
    p->end = clock_monotonic_ns();
    if (!timer_clockevent_snapshot(&timer) || !timer.active ||
        timer.source != TIMER_CLOCKEVENT_BSP_LAPIC || timer.period_us != p->period ||
        timer.total_ticks <= p->ticks0 || timer.identity_failures || timer.timestamp_regressions ||
        clocksource_current() != p->source || clocksource_epoch() != p->epoch) {
        refuse(15);
        goto failed;
    }
    p->ticks1 = timer.total_ticks;
    p->sealed = 1;
    if (publish_environment(p) && publish(p)) return 0;
    refuse(16);
failed:
    {
        char line[96];
        ksnprintf(line,sizeof(line),"[MIGRATION] REFUSED reason=%u\n",LOAD(&error));
        serial_write_all(line);
        return 1;
    }
}
#endif
