/* Exercise the actual allocator fixture's startup wait with real host threads.
 * Only the semaphore backend, clock and scheduler entry points are substituted.
 * This proves wait semantics, not freestanding scheduling or timing. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include "../kernel/src/memory/heap.h"
#include "../kernel/src/memory/pmem.h"
#ifndef ALLOCATOR_FIXTURE_PATH
#define ALLOCATOR_FIXTURE_PATH "../kernel/src/shell/commands/allocator_test.h"
#endif
#include ALLOCATOR_FIXTURE_PATH

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static unsigned permits, entered, sleeping, returned, consumed;
static atomic_uint_fast64_t now;
static _Thread_local unsigned *poll_word;
static _Thread_local unsigned sleeps, yields;
static bool results[129];
static struct timespec until;

uint64_t clock_monotonic_ns(void) { return atomic_load(&now); }

void sem_wait(semaphore_t *sem)
{
    assert(sem == &g_allocator_test.start);
    assert(!pthread_mutex_lock(&mutex));
    ++entered;
    while (!permits) {
        ++sleeping;
        assert(!pthread_cond_broadcast(&changed));
        int rc = pthread_cond_timedwait(&changed, &mutex, &until);
        --sleeping;
        assert(rc == 0);
    }
    --permits;
    ++consumed;
    assert(!pthread_mutex_unlock(&mutex));
}

bool sem_signal(semaphore_t *sem)
{
    assert(sem == &g_allocator_test.start);
    assert(!pthread_mutex_lock(&mutex));
    ++permits;
    assert(!pthread_cond_broadcast(&changed));
    assert(!pthread_mutex_unlock(&mutex));
    return true;
}

void timer_sleep(uint64_t ms)
{
    assert(ms == 1 && poll_word == &g_allocator_test.ready);
    ++sleeps;
    __atomic_store_n(poll_word, 1, __ATOMIC_RELEASE);
}

void schedule_voluntary(void)
{
    assert(poll_word && poll_word != &g_allocator_test.released);
    ++yields;
    __atomic_store_n(poll_word, 1, __ATOMIC_RELEASE);
}

static void *worker(void *context)
{
    unsigned slot = (uintptr_t)context;
    bool result = allocator_wait(&g_allocator_test.released, 1);
    assert(!pthread_mutex_lock(&mutex));
    results[slot] = result;
    ++returned;
    assert(!pthread_cond_broadcast(&changed));
    assert(!pthread_mutex_unlock(&mutex));
    return NULL;
}

static void await_count(const unsigned *count, unsigned target)
{
    while (*count != target)
        assert(!pthread_cond_timedwait(&changed, &mutex, &until));
}

static void reset(void)
{
    memset(&g_allocator_test, 0, sizeof(g_allocator_test));
    memset(results, 0, sizeof(results));
    permits = entered = sleeping = returned = consumed = 0;
    atomic_store(&now, 1000000);
    g_allocator_test.deadline = clock_monotonic_ns() + UINT64_C(10000000000);
    assert(!clock_gettime(CLOCK_REALTIME, &until));
    until.tv_sec += 10; /* Host deadlock guard, separate from the kernel clock. */
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    const char *mode = argv[1];
    unsigned n = (unsigned)strtoul(argv[2], NULL, 10);
    assert(n >= 1 && n <= 129);
    reset();
    uint64_t deadline = g_allocator_test.deadline;
    if (!strncmp(mode, "prepare-", 8)) {
        uint64_t run = UINT64_C(1000000000), elapsed = UINT64_C(1000000);
        bool ready = true, valid = true;
        if (!strcmp(mode, "prepare-wide")) elapsed = UINT64_C(16944439590);
        else if (!strcmp(mode, "prepare-edge")) elapsed = UINT64_C(29999999999);
        else if (!strcmp(mode, "prepare-late")) { elapsed = UINT64_C(30000000000); valid = false; }
        else if (!strcmp(mode, "prepare-overdue")) { elapsed = UINT64_C(30000000001); valid = false; }
        else if (!strcmp(mode, "prepare-clockback")) { elapsed = 0; valid = false; }
        else if (!strcmp(mode, "prepare-abort")) { g_allocator_test.abort = 1; valid = false; }
        else if (!strcmp(mode, "prepare-failed")) { ready = false; valid = false; }
        else if (!strcmp(mode, "prepare-overflow")) {
            run = UINT64_MAX - UINT64_C(31000000000);
            elapsed = UINT64_C(22000000000); valid = false;
        } else assert(!strcmp(mode, "prepare-fast"));
        deadline = run + UINT64_C(30000000000);
        g_allocator_test.deadline = deadline;
        uint64_t end = !strcmp(mode, "prepare-clockback") ? run - 1 : run + elapsed;
        atomic_store(&now, end);
        assert(allocator_open_window(run, ready) == valid);
        assert(g_allocator_test.prepare_end == end);
        assert((bool)g_allocator_test.abort == !valid);
        if (valid) {
            assert(g_allocator_test.barrier_begin == end);
            assert(g_allocator_test.deadline == end + UINT64_C(10000000000));
            deadline = g_allocator_test.deadline;
        } else assert(!g_allocator_test.barrier_begin);
    } else if (!strcmp(mode, "polling")) {
        unsigned *words[] = {&g_allocator_test.ready, &g_allocator_test.published,
            &g_allocator_test.exchanged, &g_allocator_test.go, &g_allocator_test.warmed,
            &g_allocator_test.sampled};
        for (unsigned i = 0; i < sizeof(words)/sizeof(words[0]); ++i) {
            poll_word = words[i];
            assert(allocator_wait(poll_word, 1));
        }
        assert(sleeps == 1 && yields == 5 && !entered && !consumed);
        poll_word = &g_allocator_test.ready;
        *poll_word = 0;
        atomic_store(&now, deadline);
        assert(!allocator_wait(poll_word, 1) && g_allocator_test.abort);
    } else {
        bool preposted = !strcmp(mode, "preposted");
        bool aborted = !strcmp(mode, "abort");
        bool expired = !strcmp(mode, "expired");
        bool edge = !strcmp(mode, "edge");
        assert(preposted || aborted || expired || edge || !strcmp(mode, "blocked"));
        pthread_t threads[129];
        if (preposted) {
            __atomic_store_n(&g_allocator_test.released, 1, __ATOMIC_RELEASE);
            for (unsigned i = 0; i < n; ++i) assert(sem_signal(&g_allocator_test.start));
        }
        for (unsigned i = 0; i < n; ++i)
            assert(!pthread_create(&threads[i], NULL, worker, (void *)(uintptr_t)i));
        if (!preposted) {
            assert(!pthread_mutex_lock(&mutex));
            await_count(&sleeping, n);
            assert(entered == n && !returned && !consumed && !permits);
            if (aborted) __atomic_store_n(&g_allocator_test.abort, 1, __ATOMIC_RELEASE);
            if (expired || edge) atomic_store(&now, deadline - (unsigned)edge);
            __atomic_store_n(&g_allocator_test.released, 1, __ATOMIC_RELEASE);
            /* Publication alone must not let a waiter bypass its permit. */
            assert(sleeping == n && !returned && !consumed);
            assert(!pthread_mutex_unlock(&mutex));
            assert(sem_signal(&g_allocator_test.start));
            assert(!pthread_mutex_lock(&mutex));
            await_count(&returned, 1);
            assert(consumed == 1 && permits == 0);
            assert(!pthread_mutex_unlock(&mutex));
            for (unsigned i = 1; i < n; ++i) assert(sem_signal(&g_allocator_test.start));
        }
        for (unsigned i = 0; i < n; ++i) assert(!pthread_join(threads[i], NULL));
        assert(entered == n && consumed == n && returned == n && !sleeping && !permits);
        for (unsigned i = 0; i < n; ++i) assert(results[i] == !(aborted || expired));
        assert((bool)g_allocator_test.abort == (aborted || expired));
    }
    assert(g_allocator_test.deadline == deadline);
    printf("ALLOCATOR_STARTUP_HOST PASS mode=%s workers=%u deadline_ns=10000000000 scheduler=SUBSTITUTED\n", mode, n);
    return 0;
}
