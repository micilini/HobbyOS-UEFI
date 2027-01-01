/* Exercise the real observer and completion writer. Pause the reader after
 * one load. Let the writer reach its statistics lock on a second thread. */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "modal_ui.h"
#include "semaphore.h"
#include "clock.h"
#include "task_lifecycle.h"

static void after_read(const volatile void *address);
#define __atomic_load_n(p, order) ({ __auto_type v_ = __atomic_load_n(p, order); \
                                      after_read(p); v_; })
#include "modal_ui.c"
#undef __atomic_load_n

static modal_ui_context_t ctx;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t release_writer, writer_ready;
static _Thread_local int writing;
static unsigned interleave, delivered, session_reads;
static modal_session_snapshot_t route;
static int change_owner, unavailable;

static void rendezvous(pthread_barrier_t *gate)
{
    int result = pthread_barrier_wait(gate);
    assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
}

irq_flags_t spin_lock_irqsave(spinlock_t *target)
{
    assert(target == &g_ui.lock);
    if (writing) rendezvous(&writer_ready);
    assert(!pthread_mutex_lock(&lock));
    return 0;
}
void spin_unlock_irqrestore(spinlock_t *target, irq_flags_t flags)
{
    assert(target == &g_ui.lock && !flags);
    assert(!pthread_mutex_unlock(&lock));
}
bool sem_signal(semaphore_t *target)
{
    assert(target == &ctx.completion);
    ++delivered;
    return true;
}
static void after_read(const volatile void *address)
{
#ifdef OBSERVE_SPLIT_FLAGS
    const volatile void *probe = &ctx.completion_claimed;
#else
    const volatile void *probe = &ctx.completion_state;
#endif
    if (address != probe || writing || !interleave) return;
    --interleave;
    rendezvous(&release_writer);
    rendezvous(&writer_ready);
}
static void *finish(void *unused)
{
    (void)unused;
    writing = 1;
    rendezvous(&release_writer);
    assert(complete_once(&ctx, MODAL_UI_RUN_OK, 17));
    return NULL;
}
bool modal_session_snapshot(modal_session_snapshot_t *out)
{
    ++session_reads;
    if (unavailable) return false;
    if (change_owner) {
        ++ctx.worker.lifecycle_generation;
        ++route.active_generation;
        route.owner = ctx.worker;
        change_owner = 0;
    }
    *out = route;
    return true;
}
int main(void)
{
    modal_ui_runtime_snapshot_t screen;
    ctx.canary_begin = ctx.canary_end = MODAL_UI_CANARY;
    ctx.caller = (task_handle_t){.id=1,.lifecycle_generation=20};
    ctx.worker.id = 9;
    ctx.context_state = MODAL_UI_CONTEXT_RESERVED;
    g_ui.active_context = &ctx;
    g_ui.stats.contexts_live = 1;
    assert(modal_ui_runtime_snapshot(&screen) && screen.active);
    assert(!screen.completion_signaled && !screen.completion_claimed);
#ifdef OBSERVE_SPLIT_FLAGS
    assert(screen.worker.id == 9 && !screen.worker.lifecycle_generation);
#else
    assert(!screen.worker.id && !screen.worker.lifecycle_generation);
#endif
    ctx.worker.lifecycle_generation = UINT64_C(0x10000000a);
    ctx.context_state = MODAL_UI_CONTEXT_WORKER_CREATED;
    __atomic_store_n(&ctx.worker_published,1,__ATOMIC_RELEASE);
    assert(modal_ui_runtime_snapshot(&screen) && handle_eq(screen.worker, ctx.worker));
    assert(!pthread_barrier_init(&release_writer,NULL,2));
    assert(!pthread_barrier_init(&writer_ready,NULL,2));
    ctx.context_state = MODAL_UI_CONTEXT_COMPLETING;
    ctx.cleanup_completed = 1;
    pthread_t thread;
    interleave = 1;
    assert(!pthread_create(&thread,NULL,finish,NULL));
    assert(modal_ui_runtime_snapshot(&screen));
    assert(!interleave && !pthread_join(thread,NULL));
    assert(!screen.completion_claimed);
#ifdef OBSERVE_SPLIT_FLAGS
    assert(screen.completion_signaled);
#else
    assert(!screen.completion_signaled);
#endif
    assert(modal_ui_runtime_snapshot(&screen));
    assert(screen.completion_claimed && screen.completion_signaled);
    assert(delivered == 1 && ctx.entry_result == 17);
    assert(!complete_once(&ctx, MODAL_UI_RUN_ENTRY_ERROR, 5));
    assert(delivered == 1 && ctx.entry_result == 17);
    assert(g_ui.stats.completion_signals == 1 && g_ui.stats.completion_duplicates == 1);
    assert(!pthread_barrier_destroy(&release_writer));
    assert(!pthread_barrier_destroy(&writer_ready));
    route.state = MODAL_SESSION_ACTIVE;
    route.owner = ctx.worker;
    change_owner = 1;
    uint64_t failures = 0;
#ifdef OBSERVE_SPLIT_FLAGS
    assert(!modal_ui_validate(&failures) && failures == 1);
    puts("REPRODUCED partial-worker split-completion replaced-owner");
#else
    assert(modal_ui_validate(&failures) && !failures && session_reads == 2);
    ++route.owner.lifecycle_generation;
    assert(!modal_ui_validate(&failures) && failures == 1 && session_reads == 4);
    unavailable = 1;
    assert(!modal_ui_validate(&failures) && failures == 1);
    unavailable = 0;
    ctx.completion_state = MODAL_COMPLETION_CLAIMED;
    assert(modal_ui_runtime_snapshot(&screen));
    assert(!screen.completion_signaled && screen.completion_claimed);
    ctx.completion_state = UINT8_MAX;
    assert(!modal_ui_runtime_snapshot(&screen));
    assert(!modal_ui_validate(&failures) && failures == 1);
    ctx.completion_state = MODAL_COMPLETION_SIGNALED;
    ctx.canary_end = 0;
    assert(!modal_ui_validate(&failures) && failures == 1);
    puts("PASS publication completion replacement mismatch unavailable corruption");
#endif
    return 0;
}
