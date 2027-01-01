#include "dpc.h"
#include "queue.h"
#include "../core/spinlock.h"
#include "../memory/heap.h"
#include "../graphics/console.h"
#include "semaphore.h"
#include "scheduler.h"
#include "task.h"

typedef struct dpc_job
{
    struct list_head node;
    dpc_callback_t func;
    void *ctx;
} dpc_job_t;

static queue_head_t g_dpc_queue;
static spinlock_t g_dpc_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_DPC);
static semaphore_t g_dpc_sem;
static volatile uint8_t g_dpc_initialized;
static volatile uint8_t g_dpc_worker_started;

/* A worker can consume the job before its producer returns from sem_signal.
 * Reserve both lifetimes in a single operation before allocation. The count
 * is bounded by active calls and heap-backed jobs, well below bit 63. */
#define DPC_CLOSED (UINT64_C(1) << 63)
static uint64_t g_dpc_activity = DPC_CLOSED;
_Static_assert(__atomic_always_lock_free(sizeof(g_dpc_activity), 0), "DPC admission must be atomic");

void dpc_close_admission(void)
{
    __atomic_fetch_or(&g_dpc_activity, DPC_CLOSED, __ATOMIC_ACQ_REL);
}

bool dpc_drained(void)
{
    return __atomic_load_n(&g_dpc_activity, __ATOMIC_ACQUIRE) == DPC_CLOSED;
}

void dpc_reopen(void)
{
    if (__atomic_load_n(&g_dpc_initialized, __ATOMIC_ACQUIRE))
        __atomic_fetch_and(&g_dpc_activity, ~DPC_CLOSED, __ATOMIC_ACQ_REL);
}

static void dpc_retire(unsigned references)
{
    __atomic_fetch_sub(&g_dpc_activity, references, __ATOMIC_RELEASE);
}

static void dpc_worker_thread(void *arg)
{
    (void)arg;

    __atomic_store_n(&g_dpc_worker_started, 1, __ATOMIC_RELEASE);

    int printed_banner = 0;

    while (1)
    {

        if (!printed_banner && !console_is_render_suspended())
        {
            console_write_debug("[DPC] Worker thread started.\n");
            printed_banner = 1;
        }

        sem_wait(&g_dpc_sem);

        dpc_job_t *job = NULL;

        irq_flags_t flags = spin_lock_irqsave(&g_dpc_lock);
        if (!queue_empty(&g_dpc_queue))
        {
            struct list_head *node = queue_pop(&g_dpc_queue);
            job = list_entry(node, dpc_job_t, node);
        }
        spin_unlock_irqrestore(&g_dpc_lock, flags);

        if (job)
        {
            if (job->func)
            {
                job->func(job->ctx);
            }
            kfree(job);
            dpc_retire(1);
        }
    }
}

void dpc_init(void)
{
    __atomic_store_n(&g_dpc_initialized, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_dpc_worker_started, 0, __ATOMIC_RELEASE);
    spinlock_init_named(&g_dpc_lock, LOCK_CLASS_DPC);
    queue_init(&g_dpc_queue);

    sem_init(&g_dpc_sem, 0);

    bool created = thread_create_named_with_class_flags(dpc_worker_thread, NULL, TASK_CLASS_INTERACTIVE, "dpc-worker", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED);

    __atomic_store_n(&g_dpc_initialized, created ? 1u : 0u,
                     __ATOMIC_RELEASE);
    dpc_reopen();

    console_write_debug("[CORE] DPC subsystem initialized (Worker Mode).\n");
}

bool dpc_runtime_snapshot(dpc_runtime_snapshot_t *out)
{
    if (!out) return false;
    out->initialized = __atomic_load_n(&g_dpc_initialized, __ATOMIC_ACQUIRE);
    out->worker_started = __atomic_load_n(&g_dpc_worker_started,
                                          __ATOMIC_ACQUIRE);
    return true;
}

int dpc_enqueue(dpc_callback_t func, void *ctx)
{
    if (!func || (__atomic_load_n(&g_dpc_activity, __ATOMIC_ACQUIRE) & DPC_CLOSED))
        return -1;

    if (__atomic_fetch_add(&g_dpc_activity, 2, __ATOMIC_ACQ_REL) & DPC_CLOSED)
    {
        dpc_retire(2);
        return -1;
    }

    dpc_job_t *job = (dpc_job_t *)kmalloc_shared(sizeof(dpc_job_t));
    if (!job)
    {
        dpc_retire(2);
        return -1;
    }

    job->func = func;
    job->ctx = ctx;
    list_init(&job->node);

    irq_flags_t flags = spin_lock_irqsave(&g_dpc_lock);
    queue_push(&g_dpc_queue, &job->node);
    spin_unlock_irqrestore(&g_dpc_lock, flags);

    sem_signal(&g_dpc_sem);
    dpc_retire(1);

    return 0;
}
