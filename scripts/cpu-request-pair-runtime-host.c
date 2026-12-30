/* Staged actual request wrapper, retaining the native POSIX delivery boundary.
 * These threads model privileged delivery; they are not guest CPU evidence. */
#include "cpu_request.h"
#define main retained_runtime_main
#define clock_monotonic_ns retained_clock_ns
#define clock_monotonic_read_ns retained_clock_read
#include "tlb-runtime-host.c"
#undef clock_monotonic_read_ns
#undef clock_monotonic_ns
#undef main

enum { CLOCK_REAL, CLOCK_DEADLINE, CLOCK_STALLED, CLOCK_REGRESSION,
    CLOCK_UNAVAILABLE, CLOCK_OVERFLOW };
static unsigned clock_case, peer_reads[2];
static _Thread_local unsigned clock_reads, peer_identity = UINT32_MAX;
static cpu_request_pair_t pair;
static cpu_request_result_t results[2], unrelated_result;
static cpu_request_sample_t outputs[2][HOBBYOS_MAX_CPUS];

uint64_t clock_monotonic_ns(void) { return retained_clock_ns(); }

bool clock_monotonic_read_ns(uint64_t *out)
{
    CHECK(out && irq_is_enabled());
    ++clock_reads;
    if (peer_identity < 2)
        __atomic_add_fetch(&peer_reads[peer_identity], 1, __ATOMIC_RELEASE);
    if (clock_case == CLOCK_REAL) {
        *out = retained_clock_ns(); return *out != 0 && *out != UINT64_MAX;
    }
    if (clock_case == CLOCK_STALLED) {
        CHECK(clock_reads <= 1000003u);
        *out = 1000000; return true;
    }
    CHECK(clock_reads <= 12u);
    if (clock_case == CLOCK_OVERFLOW) {
        *out = UINT64_MAX - CPU_REQUEST_DEADLINE_NS / 2; return true;
    }
    if (clock_reads == 2 && clock_case == CLOCK_REGRESSION) {
        *out = 999999; return true;
    }
    if (clock_reads == 2 && clock_case == CLOCK_UNAVAILABLE) {
        *out = 0; return false;
    }
    *out = UINT64_C(1000000) + (clock_reads - 1) * UINT64_C(200000000);
    return true;
}

static cpu_request_result_t paired(unsigned member, uint32_t epoch)
{
    tlb_interval_t interval;
    CHECK(tlb_interval_normalize(0x1ff000, 4096, &interval));
    return cpu_request_run_observed_pair(CPU_REQUEST_INVALIDATE, &interval,
        outputs[member], HOBBYOS_MAX_CPUS, &pair, epoch, member);
}

static void *caller(void *argument)
{
    unsigned member = (unsigned)(uintptr_t)argument;
    current_slot = member; flags = 514; peer_identity = member;
    results[member] = paired(member, 1);
    CHECK(irq_is_enabled());
    return NULL;
}

static void *unrelated(void *unused)
{
    (void)unused; current_slot = 0; flags = 514;
    unrelated_result = request(1); return NULL;
}

static void wait_for(unsigned *value, unsigned minimum)
{
    uint64_t deadline = retained_clock_ns() + UINT64_C(30000000000);
    while (__atomic_load_n(value, __ATOMIC_ACQUIRE) < minimum) {
        CHECK(retained_clock_ns() < deadline);
        __asm__ volatile("pause");
    }
}

static void successful_pair(bool migrating, bool outside)
{
    migrate = migrating;
    pthread_t other, callers[2];
    if (outside) {
        late = 1;
        CHECK(!pthread_create(&other, NULL, unrelated, NULL));
        wait_for(&late_entered, 1);
    }
    CHECK(cpu_request_pair_prepare(&pair, 1));
    for (unsigned member = 0; member < 2; ++member)
        CHECK(!pthread_create(&callers[member], NULL, caller, (void *)(uintptr_t)member));
    if (outside) {
        wait_for(&peer_reads[0], 2); wait_for(&peer_reads[1], 2);
        CHECK(cpu_request_pair_wait(&pair, 1, 0) == CPU_REQUEST_PAIR_REFUSED);
        __atomic_store_n(&late_release, 1, __ATOMIC_RELEASE);
        CHECK(!pthread_join(other, NULL));
        CHECK(unrelated_result.status == CPU_REQUEST_OK);
    }
    for (unsigned member = 0; member < 2; ++member)
        CHECK(!pthread_join(callers[member], NULL));
    cpu_request_pair_snapshot_t snapshot;
    CHECK(cpu_request_pair_close(&pair, 1, &snapshot));
    CHECK(snapshot.owner_generation == (outside ? 2u : 1u));
    CHECK(snapshot.completed_generation[snapshot.contender] == snapshot.owner_generation + 1);
    CHECK(results[snapshot.contender].admission_spins > 0);
    for (unsigned member = 0; member < 2; ++member) {
        CHECK(results[member].status == CPU_REQUEST_OK && results[member].acknowledged == 15);
        CHECK(!results[member].missing && !results[member].failed);
        CHECK(snapshot.completed_generation[member] == results[member].generation);
        CHECK(snapshot.completed_spins[member] == results[member].admission_spins);
        for (unsigned slot = 0; slot < 4; ++slot)
            CHECK(outputs[member][slot].success && outputs[member][slot].slot == slot);
    }
    CHECK(cpu_request_pair_prepare(&pair, 2));
    CHECK(!cpu_request_pair_enter(&pair, 1, 0));
    uint64_t admitted, completed;
    CHECK(cpu_request_audit_snapshot(&admitted, &completed));
    CHECK(admitted == completed && completed == (outside ? 3u : 2u));
}

static void rejected_pair(unsigned fault)
{
    clock_case = fault;
    CHECK(cpu_request_pair_prepare(&pair, 1));
    cpu_request_sample_t before[HOBBYOS_MAX_CPUS];
    memset(before, 0xa5, sizeof(before)); memcpy(outputs[0], before, sizeof(before));
    cpu_request_result_t result = paired(0, 1);
    CHECK(result.status == (fault == CLOCK_OVERFLOW ? CPU_REQUEST_UNAVAILABLE : CPU_REQUEST_TIMEOUT));
    CHECK(!memcmp(outputs[0], before, sizeof(before)) && !sends && irq_is_enabled());
    CHECK(clock_reads == (fault == CLOCK_OVERFLOW ? 1u : fault == CLOCK_STALLED ? 1000002u :
          fault == CLOCK_REGRESSION || fault == CLOCK_UNAVAILABLE ? 3u : 7u));
    cpu_request_pair_snapshot_t snapshot, intact;
    memset(&snapshot, 0xa5, sizeof(snapshot)); intact = snapshot;
    CHECK(!cpu_request_pair_close(&pair, 1, &snapshot));
    CHECK(!memcmp(&snapshot, &intact, sizeof(snapshot)));
    if (fault != CLOCK_OVERFLOW) {
        CHECK(result.generation == 1 && result.missing == 15 && !result.acknowledged);
        CHECK(!cpu_request_pair_prepare(&pair, 2));
        clock_case = CLOCK_REAL;
        CHECK(request(1).status == CPU_REQUEST_QUARANTINED);
        uint64_t admitted, completed;
        CHECK(cpu_request_audit_snapshot(&admitted, &completed));
        CHECK(admitted == 1 && completed == 1);
        cpu_request_audit_t audit;
        CHECK(cpu_request_audit_copy(1, &audit) && audit.result.status == CPU_REQUEST_TIMEOUT);
    }
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "unarmed")) {
        int result = retained_runtime_main();
        if (!result) puts("PAIR_RUNTIME_HOST status=PASS case=unarmed privileged_delivery=SUBSTITUTED");
        return result;
    }
    initialize(4);
    if (!strcmp(argv[1], "pair")) successful_pair(false, false);
    else if (!strcmp(argv[1], "migration")) successful_pair(true, false);
    else if (!strcmp(argv[1], "unrelated-owner")) successful_pair(false, true);
    else if (!strcmp(argv[1], "missing-peer")) rejected_pair(CLOCK_DEADLINE);
    else if (!strcmp(argv[1], "stalled-clock")) rejected_pair(CLOCK_STALLED);
    else if (!strcmp(argv[1], "regressed-clock")) rejected_pair(CLOCK_REGRESSION);
    else if (!strcmp(argv[1], "unavailable-clock")) rejected_pair(CLOCK_UNAVAILABLE);
    else if (!strcmp(argv[1], "overflow-clock")) rejected_pair(CLOCK_OVERFLOW);
    else if (!strcmp(argv[1], "stale-epoch")) {
        CHECK(cpu_request_pair_prepare(&pair, 1));
        CHECK(paired(0, 2).status == CPU_REQUEST_INVALID && !sends);
        CHECK(cpu_request_pair_enter(&pair, 1, 0));
    } else if (!strcmp(argv[1], "invalid-inputs")) {
        tlb_interval_t interval; CHECK(tlb_interval_normalize(0x1ff000, 4096, &interval));
        CHECK(cpu_request_run_observed_pair(CPU_REQUEST_INVALIDATE, &interval, NULL, 0,
            NULL, 1, 0).status == CPU_REQUEST_INVALID);
        CHECK(cpu_request_pair_prepare(&pair, 1));
        CHECK(cpu_request_run_observed_pair(CPU_REQUEST_INVALIDATE, &interval, outputs[0], 1,
            &pair, 1, 0).status == CPU_REQUEST_INVALID);
        CHECK(cpu_request_run_observed_pair(CPU_REQUEST_SAMPLE, &interval, NULL, 0,
            &pair, 1, 0).status == CPU_REQUEST_INVALID);
        CHECK(cpu_request_run_observed_pair(CPU_REQUEST_INVALIDATE, &interval, NULL, 0,
            &pair, 1, 2).status == CPU_REQUEST_INVALID);
        CHECK(cpu_request_pair_enter(&pair, 1, 0) && !sends);
    } else CHECK(false);
    stop();
    printf("PAIR_RUNTIME_HOST status=PASS case=%s privileged_delivery=SUBSTITUTED\n", argv[1]);
    return 0;
}
