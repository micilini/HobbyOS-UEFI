/* Run the actual scaling command, worker loops and acceptance predicate.
 * A deterministic platform grants one gate at a time. It exercises high
 * slot/mask indices without creating host threads or measuring host speed. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define HOBBYOS_SCALING_PROBE 1
#define HOBBYOS_SELFTEST 1
#define HOBBYOS_LOCK_VALIDATOR 1
#ifndef SCALING_PROBE_UNIT
#define SCALING_PROBE_UNIT "../kernel/src/shell/commands/scaling_probe.c"
#endif
#include SCALING_PROBE_UNIT
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"REFUSED %s\n", #x); exit(41); } } while (0)

_Static_assert(HOBBYOS_MAX_CPUS == 2048 && sizeof(data) == 3*1024*1024, "production capacity");
uint32_t g_cpu_count;
enum Fault {
    VALID, CLOCK_WIDTH, CLOCK_MODE, TIMING_ENABLED, CREATE_FAILURE, NEVER_PARKED, EARLY_SLOT,
    LATE_PREPARE, QUEUE_FAILURE, NOTICE_FAILURE, LOCK_FAILURE, WAKE_FAILURE, LOST_DISPATCH,
    BAD_START, BAD_END, STALE_TASK, CHANGED_SOURCE, CHANGED_EPOCH, CHANGED_TIMING, CORRUPT,
    NOTICE_ERROR, LATE_FINISH
};
static struct {
    enum Fault fault;
    uint64_t now, posted, slept, notices, scans, releases;
    unsigned made, parked, running, current, samples, cuts, aborts, lines;
    bool masked, held, waited;
    struct {
        void (*fn)(void *);
        void *ctx;
        task_handle_t handle;
        unsigned slot;
    } jobs[WORKERS];
    lock_statistics_t stats;
} host;

static unsigned slot_for(unsigned i)
{
    const ScaleReport *p = &g_scaling_probe;
    if (p->workers == 1) return 0;
    if (p->workers > p->cpus) return i%p->cpus;
    /* Derive each evenly spaced destination by accumulated remainder. */
    unsigned slot = 0, remainder = 0;
    for (unsigned k = 0; k < i; ++k) {
        remainder += p->cpus-1;
        while (remainder >= p->workers-1) {
            remainder -= p->workers-1;
            ++slot;
        }
    }
    return slot;
}

uint64_t clock_monotonic_ns(void) { return host.now += 17; }
clocksource_id_t clocksource_current(void)
{ return host.fault == CHANGED_SOURCE && host.cuts == 2 ? CLOCKSOURCE_HPET : CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void)
{ return 2 + (host.fault == CHANGED_EPOCH && host.cuts == 2); }
void hpet_counter_stats_snapshot(hpet_counter_stats_t *out)
{
    *out = (hpet_counter_stats_t){.counter_width_bits=host.fault == CLOCK_WIDTH ? 32 : 64,
        .read_mode=host.fault == CLOCK_MODE ? HPET_COUNTER_READ_EXTENDED32 : HPET_COUNTER_READ_SPLIT64_STABLE};
}
lock_timing_state_t lock_validator_timing_state(void)
{
    return (lock_timing_state_t){.generation=7+(host.fault == CHANGED_TIMING && host.cuts == 2),
                                 .enabled=host.fault == TIMING_ENABLED};
}
irq_flags_t irq_save(void)
{
    CHECK(!host.masked);
    host.masked = true;
    return 0x202;
}
void irq_restore(irq_flags_t flags)
{
    CHECK(host.masked && !host.held && flags == 0x202);
    host.masked = false;
}
void spin_lock(spinlock_t *lock)
{
    CHECK(host.masked && !host.held && lock == &result_lock &&
          lock->validator_class == LOCK_CLASS_LOCK_TEST && host.running);
    host.held = true;
    ++host.stats.attempts;
    ++host.stats.acquired;
    ++host.stats.wait_unavailable;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    CHECK(host.masked && host.held && lock == &result_lock);
    host.held = false;
    ++host.stats.released;
    ++host.stats.hold_unavailable;
    ++host.releases;
    irq_restore(flags);
}
lock_error_t lock_validator_snapshot(lock_statistics_t *rows, uint64_t *sequence,
                                      uint64_t *pending, uint64_t *owned)
{
    CHECK(!host.masked && !host.held && host.scans == host.notices &&
          host.scans == (host.cuts+1u)*g_cpu_count);
    if (host.fault == LOCK_FAILURE) return LOCK_BAD_SAMPLE;
    rows[LOCK_CLASS_LOCK_TEST] = host.stats;
    *sequence = (++host.cuts)*2;
    *pending = *owned = 0;
    return LOCK_OK;
}
bool scheduler_queue_snapshot(cpu_slot_t slot, scheduler_queue_snapshot_t *out)
{
    CHECK(slot == host.scans % g_cpu_count && !host.masked);
    ++host.scans;
    uint64_t n = 4+slot+host.cuts;
    *out = (scheduler_queue_snapshot_t){.slot=slot,.apic=32+2*slot,.generation=9,
        .enqueued=n,.dequeued=n,.handoffs=n};
    return host.fault != QUEUE_FAILURE;
}
bool scheduler_notice_counters(cpu_slot_t slot, scheduler_notice_counters_t *out)
{
    CHECK(slot == host.notices % g_cpu_count && !host.masked);
    ++host.notices;
    *out = (scheduler_notice_counters_t){.published=slot+host.cuts,
        .local=slot+host.cuts, .send_failed=host.fault == NOTICE_ERROR && host.cuts != 0};
    return host.fault != NOTICE_FAILURE;
}

void sem_init(semaphore_t *gate, int count)
{ CHECK(!count && gate == &gates[host.made]); }
void sem_wait(semaphore_t *gate)
{
    CHECK(host.running && !host.waited && gate == &gates[host.current]);
    host.waited = true;
}
bool thread_create_ex_handle(void (*fn)(void *), void *arg, const task_create_options_t *opt,
                             task_handle_t *out)
{
    unsigned i = host.made;
    CHECK(i < WORKERS && opt->affinity && !strcmp(opt->name,"scale-job") && !host.cuts);
    if (host.fault == CREATE_FAILURE && i == 2) return false;
    unsigned target = slot_for(i);
    for (unsigned word = 0; word < sizeof(opt->affinity->words)/8; ++word) {
        uint64_t wanted = word == target/64 ? UINT64_C(1) << (target%64) : 0;
        CHECK(opt->affinity->words[word] == wanted);
    }
    CHECK(arg == &g_scaling_probe.jobs[i] && fn == worker);
    *out = (task_handle_t){i+5,UINT64_C(0x100000000)+i};
    host.jobs[i].fn = fn;
    host.jobs[i].ctx = arg;
    host.jobs[i].slot = target;
    host.jobs[i].handle = *out;
    ++host.made;
    if (host.fault == LATE_PREPARE && !i) host.now += LIMIT_NS;
    return true;
}
bool scheduler_snapshot_task_by_handle(task_handle_t h, task_snapshot_t *r)
{
    CHECK(host.parked < host.made && host.made == g_scaling_probe.workers);
    unsigned i = host.parked++;
    CHECK(h.id == host.jobs[i].handle.id && h.lifecycle_generation == host.jobs[i].handle.lifecycle_generation);
    *r = (task_snapshot_t){.state=TASK_BLOCKED,.wait_kind=TASK_WAIT_SEMAPHORE,
        .allowed_count=1,.first_allowed_cpu=host.jobs[i].slot,.last_run_slot=host.jobs[i].slot,
        .on_cpu=host.fault == NEVER_PARKED};
    if (host.fault == EARLY_SLOT) ++r->first_allowed_cpu;
    return true;
}
bool scheduler_local_accounting_sample(scheduler_local_accounting_sample_t *out)
{
    CHECK(host.running && host.waited && host.masked && !host.held);
    unsigned i = host.current;
    *out = (scheduler_local_accounting_sample_t){.slot=host.jobs[i].slot, .task=host.jobs[i].handle};
    if ((host.fault == BAD_START && !host.samples) || (host.fault == BAD_END && host.samples)) ++out->slot;
    if (host.fault == STALE_TASK && host.samples) ++out->task.lifecycle_generation;
    ++host.samples;
    return true;
}
void timer_sleep(uint64_t ms)
{
    CHECK(ms == 1 && !host.masked && !host.held);
    if (host.running) {
        CHECK(host.waited && host.samples == 1 && host.releases == (host.slept+1)*GROUP);
        ++host.slept;
        host.now += host.fault == LATE_FINISH && host.slept == 1 ? LIMIT_NS : UINT64_C(1000000);
    } else {
        CHECK(host.fault == NEVER_PARKED || host.fault == EARLY_SLOT || host.fault == LOST_DISPATCH);
        host.now += LIMIT_NS;
    }
}

static void dispatch(unsigned i)
{
    CHECK(!host.running && i < host.made);
    host.current = i;
    host.waited = false;
    host.samples = 0;
    host.running = 1;
    host.jobs[i].fn(host.jobs[i].ctx);
    CHECK(host.waited && !host.masked && !host.held);
    host.running = 0;
}
sem_signal_result_t sem_signal_detailed(semaphore_t *gate)
{
    CHECK(host.cuts == 1 && !abort_work && host.made == host.parked &&
          host.posted < host.made && gate == &gates[host.posted]);
    if (host.fault == WAKE_FAILURE && host.posted == 2) return SEM_SIGNAL_INVALID;
    if (host.fault == CORRUPT) data[0][0] ^= 1;
    unsigned i = host.posted++;
    if (!(host.fault == LOST_DISPATCH && !i)) dispatch(i);
    return SEM_SIGNAL_WOKE_WAITER;
}
bool sem_signal(semaphore_t *gate)
{
    CHECK(abort_work && gate == &gates[host.posted+host.aborts]);
    dispatch(host.posted+host.aborts++);
    CHECK(!host.samples);
    return true;
}

int ksnprintf(char *out, size_t cap, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(out,cap,fmt,ap);
    va_end(ap);
    return n;
}
void serial_write_all(const char *line)
{
    char expected[128];
    snprintf(expected, sizeof(expected), "[SCALING] %s cpus=%u workers=%u reason=%u\n",
             host.fault == VALID ? "PASS" : "FAIL", g_cpu_count,
             (unsigned)g_scaling_probe.workers,(unsigned)g_scaling_probe.error);
    CHECK(!strcmp(expected,line));
    ++host.lines;
}

static unsigned malformed(ScaleReport *p)
{
    unsigned refused = 0;
#define INVALID(member, replacement) do { \
    uint64_t saved = (member); \
    (member) = (replacement); \
    if (correct(p)) { fprintf(stderr,"REFUSED %s\n", #member); exit(41); } \
    (member) = saved; \
    ++refused; \
} while (0)
    INVALID(p->workers, 0);
    INVALID(p->workers, 7);
    INVALID(p->cpus, 0);
    INVALID(p->cpus, HOBBYOS_MAX_CPUS+1);
    INVALID(p->prepare, 0);
    INVALID(p->ready, p->prepare);
    INVALID(p->before.begin, p->ready-1);
    INVALID(p->before.end, p->before.begin-1);
    INVALID(p->after.end, p->after.begin-1);
    INVALID(p->digest, p->digest^1);
    INVALID(p->commits, 767);
    INVALID(p->finish, p->start);
    INVALID(p->start, p->before.end-1);
    INVALID(p->after.begin, p->finish-1);
    /* Isolate the deadline from both end-census timestamps. */
    uint64_t end = p->finish, a = p->after.begin, b = p->after.end;
    p->finish = p->start+LIMIT_NS;
    p->after.begin = p->finish+17;
    p->after.end = p->finish+34;
    CHECK(correct(p));
    INVALID(p->finish, p->start+LIMIT_NS+1);
    p->finish = end;
    p->after.begin = a;
    p->after.end = b;
    Work *w = &p->jobs[p->workers-1];
    INVALID(w->finished, 2);
    INVALID(w->items, w->items-1);
    INVALID(w->sleeps, w->sleeps+1);
    INVALID(w->target, w->target+1);
    INVALID(w->first, w->first+1);
    INVALID(w->last, w->last+1);
    INVALID(w->task.id, 0);
    INVALID(w->task.lifecycle_generation, 0);
    INVALID(w->observed.id, 0);
    INVALID(w->observed.lifecycle_generation, 1);
    INVALID(w->posted, p->start-1);
    INVALID(w->posted, w->start+1);
    INVALID(w->end, w->start);
    INVALID(w->end, p->finish+1);
    INVALID(w->digest, w->digest^1);
    CpuRow *cpu = &p->after.cpu[p->cpus-1];
    INVALID(cpu->slot, p->cpus);
    INVALID(cpu->apic, cpu->apic+1);
    INVALID(cpu->notice.pre_timeout, 1);
    INVALID(cpu->notice.send_failed, 1);
    INVALID(cpu->notice.indeterminate, 1);
    INVALID(cpu->queued, 0);
    INVALID(cpu->dequeued, 0);
    INVALID(cpu->switched, 0);
    INVALID(p->locks[767].order, 0);
    INVALID(p->locks[767].order, 769);
    INVALID(p->locks[767].order, p->locks[0].order);
    INVALID(p->locks[767].begin, w->start-1);
    INVALID(p->locks[767].acquired, p->locks[767].begin-1);
    INVALID(p->locks[767].leaving, p->locks[767].acquired-1);
    INVALID(p->locks[767].leaving, w->end+1);
    lock_statistics_t *s = &p->after.locks[LOCK_CLASS_LOCK_TEST];
    INVALID(s->attempts, s->attempts-1);
    INVALID(s->acquired, s->acquired+1);
    INVALID(s->released, s->released-1);
    INVALID(s->wait_unavailable, s->wait_unavailable-1);
    INVALID(s->hold_unavailable, s->hold_unavailable-1);
#undef INVALID
    CHECK(correct(p));
    return refused;
}

static void execute(unsigned cpus, unsigned count, enum Fault fault, unsigned error)
{
    ScaleReport *p = &g_scaling_probe;
    memset(p, 0, sizeof(*p));
    memset(&host, 0, sizeof(host));
    abort_work = 0;
    host.fault = fault;
    /* Nonzero preexisting values catch accidental absolute checks. */
    host.stats = (lock_statistics_t){.attempts=10,.acquired=10,.released=10,
        .wait_unavailable=10,.hold_unavailable=10};
    char workers[12];
    snprintf(workers,sizeof(workers),"%u",count);
    char *args[] = {"taskmantest","scale",workers};
    char *bad[] = {"taskmantest","scale","2"};
    g_cpu_count = 0;
    CHECK(scaling_probe_command(3,args) == 1);
    g_cpu_count = HOBBYOS_MAX_CPUS+1;
    CHECK(scaling_probe_command(3,args) == 1);
    g_cpu_count = cpus;
    CHECK(scaling_probe_command(2,args) == 1 && scaling_probe_command(3,bad) == 1);
    CHECK(!p->state && !host.lines);
    int rc = scaling_probe_command(3,args);
    CHECK(rc == !!error && p->error == error && p->state == (error ? REFUSED : COMPLETE));
    CHECK(scaling_probe_command(3,args) == 1 && host.lines == 1);
    CHECK(!host.masked && !host.held && host.made == host.posted+host.aborts && abort_work == !!error);
    if (error) return;
    CHECK(correct(p) && p->version == 2 && p->cpus == cpus && p->workers == count &&
          p->items == 768 && p->words == 512 && p->group == 8 && p->epoch == 2 && p->source == 2 &&
          p->classes == LOCK_CLASS_COUNT && p->generation == 7);
    CHECK(host.releases == 768 && host.slept == 96 && host.cuts == 2 && host.scans == 2*cpus &&
          host.posted == count && host.made == count);
    for (unsigned i = 0; i < ITEMS; ++i) {
        const Work *w = &p->jobs[i%count];
        uint64_t expected = 1 + (i%count)*(ITEMS/count) + i/count;
        CHECK(p->locks[i].order == expected && p->locks[i].begin >= w->start &&
              p->locks[i].acquired-p->locks[i].begin == 17 &&
              p->locks[i].leaving-p->locks[i].acquired == 17 && p->locks[i].leaving <= w->end);
    }
    unsigned refusals = malformed(p);
    printf("{\"cpus\":%u,\"workers\":%u,\"refused\":%u,\"acquisitions\":%llu,\"sleeps\":%llu,"
           "\"bytes\":%zu,\"digest\":%llu,\"jobs\":[",cpus,count,refusals,
           (unsigned long long)host.releases,(unsigned long long)host.slept,sizeof(data),
           (unsigned long long)p->digest);
    for (unsigned i = 0; i < count; ++i) {
        const Work *w = &p->jobs[i];
        CHECK(w->target == slot_for(i) && w->observed.id == i+5 &&
              w->observed.lifecycle_generation == UINT64_C(0x100000000)+i);
        printf("%s[%u,%u,%u,%llu]", i ? "," : "", (unsigned)w->target, (unsigned)w->items,
               (unsigned)w->sleeps, (unsigned long long)w->digest);
    }
    puts("]}");
}

int main(void)
{
    static const unsigned cpus[] = {1,4,24,33,65,129,2048};
    static const unsigned workers[] = {1,4,24,48};
    for (unsigned i = 0; i < sizeof(cpus)/sizeof(*cpus); ++i)
        for (unsigned j = 0; j < sizeof(workers)/sizeof(*workers); ++j)
            execute(cpus[i],workers[j],VALID,0);
    static const unsigned errors[] = {
        [CLOCK_WIDTH]=1, [CLOCK_MODE]=1, [TIMING_ENABLED]=1, [CREATE_FAILURE]=2,
        [NEVER_PARKED]=3, [EARLY_SLOT]=3, [LATE_PREPARE]=3, [QUEUE_FAILURE]=4,
        [NOTICE_FAILURE]=4, [LOCK_FAILURE]=4, [WAKE_FAILURE]=5, [LOST_DISPATCH]=6,
        [BAD_START]=7, [BAD_END]=7, [STALE_TASK]=7, [CHANGED_SOURCE]=7,
        [CHANGED_EPOCH]=7, [CHANGED_TIMING]=7, [CORRUPT]=7, [NOTICE_ERROR]=7, [LATE_FINISH]=7
    };
    for (unsigned f = 1; f <= LATE_FINISH; ++f) execute(4,4,f,errors[f]);
    printf("PASS_SCALING_HOST cases=28 refused=%u\n",LATE_FINISH);
    return 0;
}
