/* Exercise the terminal decision, interrupt journal, HPET low-word reader and
 * CPU request state machine. Only privileged operations, hardware and boot
 * bindings are simulated. Each invocation starts a fresh machine. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>

#include "../kernel/src/power/power_smp.c"
#include "../kernel/src/smp/cpu_request.c"
#include "../kernel/src/timer/hpet.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed: %s\n", #x); exit(97); } } while (0)
enum fault { NORMAL, PROBE_STOPPED, EXPIRE, STALL, BACKWARD, PENDING, PANIC, CANCEL };

static _Thread_local cpu_slot_t here;
static _Thread_local bool enabled;
static _Thread_local bool expect_halt;
static cpu_local_t cpus[HOBBYOS_MAX_CPUS];
static bool boot_ready = true, runtime_ready = true;
static cpu_slot_t missing_irq = CPU_SLOT_INVALID, initiator;
static unsigned restores, halted, resumed, overlap, expected_peers;
static uint32_t registers[64], *const counter = &registers[HPET_REG_MAIN_COUNTER / 4];
static unsigned probe_reads, polls, qualified;
static const uint32_t *scanned;
static uint32_t start_tick;
static uint64_t old_request;
static enum fault injection;
volatile int g_panic_in_progress;

void *kmalloc(size_t n) { return calloc(1, n); }
bool cpu_local_runtime_ready(void) { return runtime_ready; }
bool cpu_local_current_slot(cpu_slot_t *out) { *out = here; return true; }
const cpu_local_t *cpu_local_remote(cpu_slot_t slot) { return &cpus[slot]; }
cpu_local_t *cpu_local_current(void) { return &cpus[here]; }
uint32_t preempt_count(void) { return cpus[here].preempt_count; }
bool irq_bootstrap_services_are_ready(void) { return boot_ready; }
bool irq_bootstrap_cpu_irq_ready(cpu_slot_t slot) { return slot != missing_irq; }
bool irq_is_enabled(void) { return enabled; }
irq_flags_t irq_save(void)
{
    irq_flags_t flags = enabled ? 514u : 2u;
    enabled = false;
    return flags;
}
void irq_restore(irq_flags_t flags)
{
    CHECK(!enabled && flags == 514u);
    if (here == initiator) {
        CHECK(!current_request());
        ++restores;
    }
    enabled = true;
}
void power_smp_host_halt(void)
{
    CHECK(!enabled && here != initiator && expect_halt);
    CHECK((current_request() & 3u) == POWER_COMMIT);
    __atomic_add_fetch(&halted, 1, __ATOMIC_RELAXED);
    pthread_exit(NULL);
}

static void admit_request(void)
{
    CHECK(cpu_request_admit(&g_request));
    CHECK(!cpu_request_quiescent());
    cpu_request_spec_t spec = {.root = 4096, .operation = CPU_REQUEST_INVALIDATE};
    CHECK(tlb_interval_normalize(4096, 4096, &spec.interval));
    for (unsigned i = 0; i < g_cpu_count; ++i) {
        spec.apic[i] = cpus[i].apic_id;
        smp_add(&spec.target_set, i);
    }
    CHECK(cpu_request_publish(&g_request, &spec) == CPU_REQUEST_OK);
}

static bool serviced(void *ctx, const cpu_request_spec_t *spec, cpu_request_sample_t *sample)
{
    CHECK(!current_request() && sample->slot == *(unsigned *)ctx);
    return spec->interval.pages == 1 && spec->root == 4096;
}

static void finish_request(void)
{
    CHECK(enabled && !current_request() && !cpu_request_quiescent());
    for (unsigned i = 0; i < g_cpu_count; ++i)
        CHECK(cpu_request_handle(&g_request, i, cpus[i].apic_id, serviced, &i));
    CHECK(cpu_request_retire(&g_request, true) && cpu_request_quiescent());
}

/* The MMIO accessor calls this before the volatile read, after the owner
 * has scanned the confirmations and before its decision CAS. */
void arch_host_mmio_access_point(void)
{
    CHECK(!enabled && here == initiator);
    uint64_t request = current_request();
    if ((request & 3u) != POWER_SMP_GATHER) {
        ++probe_reads;
        if (injection != PROBE_STOPPED) ++*counter;
        return;
    }
    ++polls;
    unsigned n = 0;
    for (unsigned i = 0; i < g_cpu_count; ++i)
        if (__atomic_load_n(&confirmation[i], __ATOMIC_ACQUIRE) == request) ++n;
    if (polls == 1) start_tick = *counter;
    if (n == expected_peers && *scanned == n) {
        ++qualified;
        switch (injection) {
        case EXPIRE: *counter = start_tick + 2500000u; return;
        case STALL: return;
        case BACKWARD: *counter -= 2u; return;
        case PENDING: admit_request(); return;
        case PANIC: __atomic_store_n(&g_panic_in_progress, 1, __ATOMIC_RELEASE); return;
        case CANCEL: (void)decide(request, POWER_CANCEL); return;
        default: break;
        }
    }
    ++*counter;
    sched_yield();
}

static void setup(unsigned n, unsigned owner)
{
    CHECK(n && n <= HOBBYOS_MAX_CPUS && owner < n);
    g_cpu_count = n;
    here = initiator = owner;
    enabled = true;
    for (unsigned i = 0; i < n; ++i) {
        cpus[i] = (cpu_local_t){.self=&cpus[i], .slot=i, .apic_id=0x141u + 16u*i,
                                .bound=1, .preempt_active=1};
        g_cpus[i] = (SmpCpuInfo){.slot=i, .apic_id=cpus[i].apic_id,
                                .is_bsp=i==0, .state=CPU_STATE_ONLINE};
    }
    CHECK(interrupt_context_init(n));
    g_request_initialized = 1;
    g_hpet_base = (uintptr_t)registers;
    g_clk_period_fs = 100000000;
    *counter = UINT32_MAX - 4u;
}

static void tick_enter(uint8_t vector)
{
    enabled = false;
    interrupt_context_enter(vector);
    CHECK(interrupt_context_exit_to_preempt(vector));
}

static void tick_leave(void)
{
    CHECK(!enabled && interrupt_context_consume_preempt_epilogue());
    enabled = true;
}

static void refuse_unsafe_ticks(uint64_t request)
{
    cpu_local_t *cpu = &cpus[here];
    enabled = false;
    power_smp_tick(514);
    interrupt_context_enter(INT_VECTOR_LAPIC_TIMER);
    power_smp_tick(514);
    interrupt_context_exit(INT_VECTOR_LAPIC_TIMER);
    tick_enter(INT_VECTOR_KEYBOARD);
    power_smp_tick(514);
    tick_leave();
    tick_enter(INT_VECTOR_LAPIC_TIMER);
    power_smp_tick(2);
    cpu->preempt_count = 1;
    power_smp_tick(514);
    cpu->preempt_count = 0;
    cpu->exception_depth = 1;
    power_smp_tick(514);
    cpu->exception_depth = 0;
    if (old_request) power_smp_respond(old_request, 514);
    CHECK(__atomic_load_n(&confirmation[here], __ATOMIC_ACQUIRE) != request);
    tick_leave();
}

static void *peer(void *slot)
{
    here = (cpu_slot_t)(uintptr_t)slot;
    enabled = true;
    uint64_t request;
    while (((request = current_request()) & 3u) != POWER_SMP_GATHER) sched_yield();
    CHECK(here != initiator);
    if (overlap) {
        uint32_t online, parked;
        CHECK(!power_smp_ready(&online));
        CHECK(!power_smp_park(&online, &parked) && enabled);
        CHECK(current_request() == request);
    }
    refuse_unsafe_ticks(request);
    expect_halt = injection == NORMAL;
    tick_enter(INT_VECTOR_LAPIC_TIMER);
    power_smp_tick(514);
    CHECK(!expect_halt && current_request() != request);
    tick_leave();
    __atomic_add_fetch(&resumed, 1, __ATOMIC_RELAXED);
    return NULL;
}

static void attempt(enum fault fault, unsigned absent)
{
    pthread_t workers[16];
    CHECK(g_cpu_count <= 16 && enabled);
    uint32_t online = 0, parked = UINT32_MAX;
    injection = fault;
    expected_peers = g_cpu_count - 1u - (absent < g_cpu_count);
    halted = resumed = polls = qualified = 0;
    unsigned before = restores;
    CHECK(power_smp_ready(&online) && online == g_cpu_count && enabled);
    CHECK(!power_smp_committed_on_bsp());
    CHECK(!current_request() && restores == before + 1);
    scanned = &parked;
    for (unsigned i = 0; i < g_cpu_count; ++i)
        if (i != here && i != absent) CHECK(!pthread_create(&workers[i], NULL, peer, (void *)(uintptr_t)i));
    bool ok = power_smp_park(&online, &parked);
    scanned = NULL;
    CHECK(ok == (fault == NORMAL));
    CHECK(online == g_cpu_count && parked == expected_peers);
    CHECK(enabled == !ok && restores == before + 2u - ok);
    for (unsigned i = 0; i < g_cpu_count; ++i)
        if (i != here && i != absent) CHECK(!pthread_join(workers[i], NULL));
    if (ok) {
        CHECK(halted == parked && !resumed && !enabled);
        CHECK((current_request() & 3u) == POWER_COMMIT);
        CHECK(((uint32_t)current_request() >> 2) == initiator);
        CHECK(power_smp_committed_on_bsp() == (initiator == 0));
        if (initiator == 0) {
            uint64_t saved = current_request();
            enabled = true;
            CHECK(!power_smp_committed_on_bsp());
            enabled = false;
            g_power_smp_request = POWER_COMMIT;
            CHECK(!power_smp_committed_on_bsp());
            g_power_smp_request = saved ^ 4u;
            CHECK(!power_smp_committed_on_bsp());
            g_power_smp_request = (saved & ~UINT64_C(3)) | POWER_SMP_GATHER;
            CHECK(!power_smp_committed_on_bsp());
            g_power_smp_request = saved;
            CHECK(power_smp_committed_on_bsp());
        }
    } else {
        CHECK(!halted && resumed == parked && !current_request());
        CHECK(qualified && polls <= POLL_LIMIT);
        if (fault == STALL) CHECK(qualified == STALLED_LIMIT);
        if (fault == PENDING) finish_request();
        if (fault == PANIC) g_panic_in_progress = 0;
        old_request = ((uint64_t)last_generation << 32) | ((uint64_t)initiator << 2) | 1u;
    }
}

static void refused(void)
{
    uint32_t online = 99, parked = 99;
    bool before = enabled;
    CHECK(!power_smp_ready(&online));
    CHECK(!power_smp_park(&online, &parked));
    CHECK(before == enabled && !parked && !current_request() && !last_generation);
}

static void preflight(void)
{
    setup(3, 2);
    uint32_t online;
    CHECK(!power_smp_ready(NULL) && !power_smp_park(NULL, &online));
    CHECK(!power_smp_park(&online, NULL) && !power_smp_park(&online, &online));
    CHECK(!hpet_counter_low32(NULL));
    power_smp_tick(514);
    CHECK(!probe_reads && !restores);
    enabled = false; refused(); enabled = true;
    cpus[here].preempt_count = 1; refused(); cpus[here].preempt_count = 0;
    cpus[here].exception_depth = 1; refused(); cpus[here].exception_depth = 0;
    interrupt_context_enter(INT_VECTOR_KEYBOARD); refused();
    CHECK(interrupt_context_exit_to_preempt(INT_VECTOR_KEYBOARD)); refused();
    CHECK(interrupt_context_consume_preempt_epilogue());
    runtime_ready = false; refused(); runtime_ready = true;
    boot_ready = false; refused(); boot_ready = true;
    g_panic_in_progress = 1; refused(); g_panic_in_progress = 0;
    g_cpu_count = 0; refused(); g_cpu_count = HOBBYOS_MAX_CPUS + 1; refused(); g_cpu_count = 3;
    g_cpus[1].state = CPU_STATE_FAILED; refused(); g_cpus[1].state = CPU_STATE_ONLINE;
    cpus[0].bound = 0; refused(); cpus[0].bound = 1;
    cpus[0].preempt_active = 0; refused(); cpus[0].preempt_active = 1;
    ++cpus[0].apic_id; refused(); --cpus[0].apic_id;
    missing_irq = 1; refused(); missing_irq = CPU_SLOT_INVALID;
    g_request_initialized = 0; refused(); g_request_initialized = 1;
    g_request.active = 1; refused(); g_request.active = 0;
    CHECK(cpu_request_admit(&g_request)); refused(); g_request.owner = 0;
    admit_request(); refused(); finish_request();
    g_hpet_base = 0; refused(); g_hpet_base = (uintptr_t)registers;
    g_clk_period_fs = 0; refused();
    g_clk_period_fs = 1; refused(); g_clk_period_fs = 100000000;
    injection = PROBE_STOPPED; probe_reads = 0; refused();
    CHECK(probe_reads == 2u * (PROBE_LIMIT + 1u));
    injection = NORMAL;
    CHECK(power_smp_ready(&online) && online == 3);
    last_generation = UINT32_MAX;
    uint32_t parked;
    CHECK(!power_smp_ready(&online) && !power_smp_park(&online, &parked));
    CHECK(last_generation == UINT32_MAX && enabled && !current_request());
}

static void watchdog(void)
{
    setup(2, 1);
    uint64_t request = (UINT64_C(1) << 32) | (1u << 2) | POWER_SMP_GATHER;
    __atomic_store_n(&g_power_smp_request, request, __ATOMIC_RELEASE);
    tick_enter(INT_VECTOR_LAPIC_TIMER);
    power_smp_tick(514);
    tick_leave();
    CHECK(current_request() == request && !confirmation[here]);
    here = 0;
    CHECK(cpu_request_admit(&g_request));
    tick_enter(INT_VECTOR_LAPIC_TIMER);
    power_smp_tick(514);
    tick_leave();
    CHECK(current_request() == request - 1 && !confirmation[here]);
    g_request.owner = 0;
    request += UINT64_C(1) << 32;
    __atomic_store_n(&g_power_smp_request, request, __ATOMIC_RELEASE);
    tick_enter(INT_VECTOR_LAPIC_TIMER);
    power_smp_tick(514);
    tick_leave();
    CHECK(current_request() == request - 1 && confirmation[here] == request);
    CHECK(decide(request, POWER_COMMIT) == request - 1);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *test = argv[1];
    if (!strcmp(test, "preflight")) preflight();
    else if (!strcmp(test, "single")) {
        setup(1, 0);
        attempt(EXPIRE, CPU_SLOT_INVALID);
        attempt(CANCEL, CPU_SLOT_INVALID);
        attempt(PENDING, CPU_SLOT_INVALID);
        attempt(NORMAL, CPU_SLOT_INVALID);
    } else if (!strcmp(test, "bsp")) {
        setup(4, 0);
        attempt(NORMAL, CPU_SLOT_INVALID);
    } else if (!strcmp(test, "ap")) {
        setup(8, 6);
        g_hpet_counter_is_64bit = 1;
        overlap = 1;
        attempt(NORMAL, CPU_SLOT_INVALID);
    } else if (!strcmp(test, "capacity")) {
        setup(HOBBYOS_MAX_CPUS, HOBBYOS_MAX_CPUS - 1u);
        uint32_t online;
        CHECK(power_smp_ready(&online) && online == HOBBYOS_MAX_CPUS);
        missing_irq = HOBBYOS_MAX_CPUS - 2u;
        refused();
    } else if (!strcmp(test, "retry")) {
        setup(3, 1);
        attempt(EXPIRE, 2);
        attempt(EXPIRE, 0);
        attempt(NORMAL, CPU_SLOT_INVALID);
        CHECK(last_generation == 3);
    } else if (!strcmp(test, "stale")) {
        setup(2, 1);
        attempt(EXPIRE, CPU_SLOT_INVALID);
        attempt(EXPIRE, 0);
        attempt(NORMAL, CPU_SLOT_INVALID);
    } else if (!strcmp(test, "request")) {
        setup(3, 2);
        attempt(PENDING, 1);
        attempt(PENDING, CPU_SLOT_INVALID);
        attempt(NORMAL, CPU_SLOT_INVALID);
    } else if (!strcmp(test, "faults")) {
        setup(4, 3);
        attempt(STALL, 0);
        attempt(BACKWARD, 1);
        attempt(PANIC, 2);
        attempt(CANCEL, CPU_SLOT_INVALID);
        attempt(EXPIRE, CPU_SLOT_INVALID);
        attempt(NORMAL, CPU_SLOT_INVALID);
    } else if (!strcmp(test, "watchdog")) watchdog();
    else CHECK(false);
    printf("POWER_SMP_HOST %s status=PASS\n", test);
    return 0;
}
