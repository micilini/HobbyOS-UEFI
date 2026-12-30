#include "cpu_request_pair.h"
#include "../kernel/src/smp/cpu_request.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "PAIR_HOST assertion=%s line=%d\n", #x, __LINE__); abort(); } } while (0)

static cpu_request_pair_t pair;
static cpu_request_storage_t service;
static unsigned ready;
static uint32_t epoch;

static uint64_t now(void)
{
    struct timespec ts;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

static bool local(void *context, const cpu_request_spec_t *spec, cpu_request_sample_t *sample)
{
    (void)context;
    CHECK(spec->targets == 3 && sample->slot < 2);
    sample->cr3 = spec->root;
    return true;
}

static void *worker(void *argument)
{
    unsigned member = (unsigned)(uintptr_t)argument;
    CHECK(cpu_request_pair_enter(&pair, epoch, member));
    __atomic_add_fetch(&ready, 1, __ATOMIC_RELEASE);
    uint64_t deadline = now() + CPU_REQUEST_DEADLINE_NS;
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) != 2) CHECK(now() < deadline);
    uint32_t spins = 0;
    while (!cpu_request_admit(&service)) {
        ++spins;
        (void)cpu_request_pair_busy(&pair, epoch, member,
            __atomic_load_n(&service.active, __ATOMIC_ACQUIRE), spins);
        CHECK(now() < deadline);
    }
    cpu_request_spec_t spec = {.root = 0x1000, .targets = 3, .apic = {0, 1},
        .operation = CPU_REQUEST_INVALIDATE};
    CHECK(tlb_interval_normalize(0x1ff000, 4096, &spec.interval));
    CHECK(cpu_request_publish(&service, &spec) == CPU_REQUEST_OK);
    cpu_request_pair_role_t role = cpu_request_pair_acquired(&pair, epoch, member, service.spec.generation);
    CHECK(role != CPU_REQUEST_PAIR_INVALID);
    if (role == CPU_REQUEST_PAIR_OWNER) {
        cpu_request_pair_wait_t state;
        do {
            state = cpu_request_pair_wait(&pair, epoch, member);
            CHECK(state != CPU_REQUEST_PAIR_REFUSED && now() < deadline);
        } while (state == CPU_REQUEST_PAIR_WAIT);
    }
    CHECK(cpu_request_handle(&service, 0, 0, local, NULL));
    CHECK(cpu_request_handle(&service, 1, 1, local, NULL));
    cpu_request_result_t result = {0};
    cpu_request_collect(&service, &result);
    CHECK(result.acknowledged == 3 && !result.missing && !result.failed);
    CHECK(cpu_request_pair_complete(&pair, epoch, member, result.generation, spins, true));
    CHECK(cpu_request_retire(&service, true));
    return NULL;
}

static void state_controls(void)
{
    cpu_request_pair_t subject = {0};
    cpu_request_pair_snapshot_t output, unchanged;
    memset(&output, 0xa5, sizeof(output)); unchanged = output;
    CHECK(!cpu_request_pair_prepare(NULL, 1));
    CHECK(!cpu_request_pair_prepare(&subject, 0));
    CHECK(!cpu_request_pair_enter(&subject, 1, 0));
    CHECK(cpu_request_pair_prepare(&subject, 1));
    CHECK(!cpu_request_pair_prepare(&subject, 2));
    CHECK(!cpu_request_pair_enter(&subject, 1, 2));
    CHECK(!cpu_request_pair_enter(&subject, 2, 0));
    CHECK(cpu_request_pair_enter(&subject, 1, 0));
    CHECK(!cpu_request_pair_enter(&subject, 1, 0));
    CHECK(cpu_request_pair_enter(&subject, 1, 1));
    CHECK(cpu_request_pair_acquired(&subject, 1, 0, 7) == CPU_REQUEST_PAIR_OWNER);
    CHECK(cpu_request_pair_wait(&subject, 1, 0) == CPU_REQUEST_PAIR_WAIT);
    CHECK(!cpu_request_pair_busy(&subject, 1, 1, 8, 1));
    CHECK(!cpu_request_pair_busy(&subject, 1, 1, 7, 0));
    CHECK(!cpu_request_pair_busy(&subject, 1, 0, 7, 1));
    CHECK(!cpu_request_pair_close(&subject, 1, &output));
    CHECK(!memcmp(&output, &unchanged, sizeof(output)));
    CHECK(!cpu_request_pair_complete(&subject, 1, 0, 7, 0, true));
    CHECK(cpu_request_pair_busy(&subject, 1, 1, 7, 3));
    CHECK(cpu_request_pair_wait(&subject, 1, 0) == CPU_REQUEST_PAIR_READY);
    CHECK(!cpu_request_pair_complete(&subject, 1, 0, 8, 0, true));
    CHECK(cpu_request_pair_complete(&subject, 1, 0, 7, 0, true));
    CHECK(!cpu_request_pair_complete(&subject, 1, 0, 7, 0, true));
    CHECK(cpu_request_pair_acquired(&subject, 1, 1, 9) == CPU_REQUEST_PAIR_FOLLOWER);
    CHECK(cpu_request_pair_complete(&subject, 1, 1, 9, 3, true));
    CHECK(cpu_request_pair_close(&subject, 1, &output));
    CHECK(output.epoch == 1 && output.owner == 0 && output.contender == 1 &&
        output.owner_generation == 7 && output.completed_generation[1] == 9 && output.completed_spins[1] == 3);
    CHECK(!cpu_request_pair_close(&subject, 1, &output));
    CHECK(!cpu_request_pair_prepare(&subject, 1));
    CHECK(cpu_request_pair_prepare(&subject, 2));
    CHECK(!cpu_request_pair_enter(&subject, 1, 0));
    CHECK(!cpu_request_pair_busy(&subject, 1, 1, 7, 3));
    CHECK(!cpu_request_pair_complete(&subject, 1, 0, 7, 0, true));
    cpu_request_pair_t last = {0};
    CHECK(cpu_request_pair_prepare(&last, UINT32_MAX));
    CHECK(!cpu_request_pair_prepare(&last, 0));
}

int main(void)
{
    state_controls();
    for (epoch = 1; epoch <= 8; ++epoch) {
        ready = 0;
        CHECK(cpu_request_pair_prepare(&pair, epoch));
        pthread_t tasks[2];
        for (unsigned member = 0; member < 2; ++member)
            CHECK(!pthread_create(&tasks[member], NULL, worker, (void *)(uintptr_t)member));
        for (unsigned member = 0; member < 2; ++member) CHECK(!pthread_join(tasks[member], NULL));
        cpu_request_pair_snapshot_t snapshot;
        CHECK(cpu_request_pair_close(&pair, epoch, &snapshot));
        CHECK(snapshot.completed_spins[snapshot.contender] > 0);
    }
    CHECK(service.next_generation == 16 && !service.owner && !service.active && !service.quarantined);
    puts("PAIR_HOST status=PASS pairs=8 requests=16 oracle=ACTUAL_ADMISSION_STATE integration=KERNEL_SELFTEST");
    return 0;
}
