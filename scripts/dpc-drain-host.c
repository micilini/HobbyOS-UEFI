/* Hosted producers and worker, real DPC queue, callback ticket and gate.
 * gcc -std=gnu11 -O2 -Wall -Wextra -Werror -DHOBBYOS_MAX_CPUS=2048u \
 *     -pthread -no-pie scripts/dpc-drain-host.c -o /tmp/dpc-drain */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum window { NONE, BEFORE_PIN, ALLOC, PUBLISH, PRE_SIGNAL, POST_SIGNAL, CALLBACK, FREE };
static void point(enum window w);
#define __atomic_fetch_add(p,n,o) (point(BEFORE_PIN), __atomic_fetch_add(p,n,o))
#include "../kernel/src/core/dpc.c"
#undef __atomic_fetch_add

static pthread_mutex_t control = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t queue = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local bool posting;
static enum window blocked;
static bool parked, exiting, can_start, fail_alloc;
static unsigned attempts, allocated, signals, permits, idle, ran, freed, nested;
static void (*worker_entry)(void *);
static uintptr_t seen[32];

static void point(enum window w)
{
    pthread_mutex_lock(&control);
    if (w==blocked) {
        assert(!parked);
        parked = true;
        pthread_cond_broadcast(&changed);
        while (blocked==w) pthread_cond_wait(&changed,&control);
    }
    pthread_mutex_unlock(&control);
}

static void await_pause(void)
{
    pthread_mutex_lock(&control);
    while (!parked) pthread_cond_wait(&changed,&control);
    pthread_mutex_unlock(&control);
}

static void resume(void)
{
    pthread_mutex_lock(&control);
    assert(parked);
    blocked = NONE;
    parked = false;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&control);
}

static void await_idle(unsigned completed)
{
    pthread_mutex_lock(&control);
    while (idle<completed+1) pthread_cond_wait(&changed,&control);
    assert(!permits && idle==completed+1 && signals==completed);
    assert(freed==completed && ran==completed && allocated==completed);
    pthread_mutex_unlock(&control);
}

void spinlock_init(spinlock_t *lock)
{
    assert(lock==&g_dpc_lock);
}

irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(lock==&g_dpc_lock);
    if (posting) point(PUBLISH);
    pthread_mutex_lock(&queue);
    return 71;
}

void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(lock==&g_dpc_lock && flags==71);
    pthread_mutex_unlock(&queue);
}

void sem_init(semaphore_t *s, int n)
{
    assert(s==&g_dpc_sem && n==0);
}

void sem_wait(semaphore_t *s)
{
    assert(s==&g_dpc_sem);
    pthread_mutex_lock(&control);
    ++idle;
    pthread_cond_broadcast(&changed);
    while (!permits && !exiting) pthread_cond_wait(&changed,&control);
    if (exiting) {
        assert(!permits);
        pthread_mutex_unlock(&control);
        pthread_exit(NULL);
    }
    --permits;
    pthread_mutex_unlock(&control);
}

bool sem_signal(semaphore_t *s)
{
    assert(s==&g_dpc_sem);
    point(PRE_SIGNAL);
    pthread_mutex_lock(&control);
    ++permits;
    ++signals;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&control);
    point(POST_SIGNAL);
    return true;
}

bool thread_create_named_with_class_flags(void (*fn)(void *),void *arg,int cls,
                                          const char *name,uint32_t flags)
{
    assert(fn && !arg && cls==TASK_CLASS_INTERACTIVE && !strcmp(name,"dpc-worker"));
    assert(flags==(TASK_FLAG_SYSTEM|TASK_FLAG_KILL_PROTECTED));
    worker_entry=fn;
    return can_start;
}

void console_write_debug(const char *s) { assert(s && *s); }
uint8_t console_is_render_suspended(void) { return 0; }

void *kmalloc(size_t size)
{
    assert(size==sizeof(dpc_job_t));
    point(ALLOC);
    pthread_mutex_lock(&control);
    ++attempts;
    bool fail=fail_alloc;
    if (!fail) ++allocated;
    pthread_mutex_unlock(&control);
    if (fail) return NULL;
    void *p=malloc(size);
    assert(p);
    return p;
}

void kfree(void *p)
{
    assert(p);
    free(p);
    /* Even after the memory has gone, the worker is still in kfree. */
    point(FREE);
    pthread_mutex_lock(&control);
    ++freed;
    pthread_mutex_unlock(&control);
}

static void *worker(void *arg)
{
    worker_entry(arg);
    abort();
}

static void callback(void *ticket)
{
    point(CALLBACK);
    uintptr_t value=(uintptr_t)ticket;
    if (value==101) {
        assert(!dpc_drained() && dpc_enqueue(callback,ticket)==-1);
        ++nested;
    }
    assert(ran<sizeof(seen)/sizeof(*seen));
    seen[ran++]=value;
}

struct submission { uintptr_t ticket; int result; };
static void *produce(void *arg)
{
    struct submission *s=arg;
    posting=true;
    s->result=dpc_enqueue(callback,(void *)s->ticket);
    posting=false;
    return NULL;
}

static void reject(void)
{
    pthread_mutex_lock(&control);
    unsigned old=attempts;
    pthread_mutex_unlock(&control);
    assert(dpc_enqueue(callback,(void *)999)==-1);
    pthread_mutex_lock(&control);
    assert(attempts==old);
    pthread_mutex_unlock(&control);
}

static pthread_t pause_at(enum window w, struct submission *s)
{
    dpc_reopen();
    dpc_reopen();
    assert(!dpc_drained());
    pthread_mutex_lock(&control);
    blocked=w;
    pthread_mutex_unlock(&control);
    pthread_t producer;
    assert(!pthread_create(&producer,NULL,produce,s));
    await_pause();
    dpc_close_admission();
    dpc_close_admission();
    assert(dpc_drained()==(w==BEFORE_PIN));
    reject();
    return producer;
}

int main(void)
{
    alarm(20);
    dpc_runtime_snapshot_t snap;
    dpc_init();
    dpc_reopen();
    reject();
    assert(dpc_runtime_snapshot(&snap) && !snap.initialized && !snap.worker_started);
    can_start=true;
    dpc_init();
    pthread_t thread;
    assert(!pthread_create(&thread,NULL,worker,NULL));
    await_idle(0);
    assert(dpc_runtime_snapshot(&snap) && snap.initialized && snap.worker_started);
    assert(dpc_enqueue(NULL,NULL)==-1 && !dpc_drained());
    dpc_close_admission();
    assert(dpc_drained());
    unsigned done=0;
    for (enum window w=BEFORE_PIN; w<=FREE; ++w) {
        struct submission s={.ticket=0x100000000ull+w,.result=99};
        pthread_t producer=pause_at(w,&s);
        if (w==POST_SIGNAL) {
            /* The job and memory are retired before the sender returns. */
            await_idle(done+1);
            assert(!dpc_drained());
        }
        if (w==CALLBACK || w==FREE) {
            assert(!pthread_join(producer,NULL));
            assert(!dpc_drained());
        }
        resume();
        if (w!=CALLBACK && w!=FREE) assert(!pthread_join(producer,NULL));
        assert(s.result==(w==BEFORE_PIN ? -1 : 0));
        if (w!=BEFORE_PIN) {
            await_idle(++done);
            assert(seen[done-1]==s.ticket);
        }
        assert(dpc_drained());
    }
    fail_alloc=true;
    struct submission failed={.ticket=100};
    pthread_t producer=pause_at(ALLOC,&failed);
    resume();
    assert(!pthread_join(producer,NULL));
    assert(failed.result==-1 && dpc_drained());
    fail_alloc=false;
    /* Abort a close while a ticket is executing, then queue two new jobs.
     * Closing again must cover all three without reposting the first. */
    struct submission pending={.ticket=101};
    producer=pause_at(CALLBACK,&pending);
    assert(!pthread_join(producer,NULL) && pending.result==0);
    dpc_reopen();
    dpc_reopen();
    assert(!dpc_drained());
    assert(!dpc_enqueue(callback,(void *)102));
    assert(!dpc_enqueue(callback,(void *)103));
    dpc_close_admission();
    assert(!dpc_drained());
    reject();
    resume();
    await_idle(done+3);
    for (unsigned i=0;i<3;++i) assert(seen[done+i]==101+i);
    assert(nested==1 && dpc_drained() && attempts==done+4 && queue_empty(&g_dpc_queue));
    pthread_mutex_lock(&control);
    exiting=true;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&control);
    assert(!pthread_join(thread,NULL));
    puts("PASS DPC windows=7 completed=9 allocated=9 freed=9 signals=9 allocation_failure=1 nested_refusal=1");
    return 0;
}
