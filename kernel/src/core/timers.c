#include "../smp/cpu_local.h"
#include "preempt.h"
#include "timers.h"
#include "timer_test.h"
#include "spinlock.h"
#include "scheduler.h"
#include "irq_bootstrap.h"
#include "../drivers/timer.h"
#include "../memory/heap.h"
#include "../graphics/console.h"
#include "../apic/lapic.h"
#include "../libc/memory.h"
#include "panic.h"

#define TIMER_SERIAL_MAX (UINT64_MAX >> 16)
_Static_assert(HOBBYOS_MAX_CPUS <= UINT16_MAX, "Owner tags must fit two bytes");

typedef struct timer_node {
    timer_handle_t handle;
    uint64_t deadline_ms;
    timer_node_state_t state;
    timer_kind_t kind;
    timer_callback_t callback;
    void *ctx;
    task_id_t task_id;
    uint64_t lifecycle_generation;
    uint64_t wait_generation;
    task_wake_reason_t wake_reason;
    uint8_t task_ref_held;
#ifdef HOBBYOS_SELFTEST
    timer_observation_t *observation;
#endif
    struct list_head node;
} timer_node_t;

typedef struct cpu_timer_state {
    spinlock_t lock;
    cpu_slot_t slot;
    struct list_head pending;
    struct list_head claimed;
    uint64_t next_id;
    uint64_t next_generation;
    timer_handle_t dispatch;
    timer_stats_t stats;
#ifdef HOBBYOS_SELFTEST
    struct list_head held;
    timers_test_order_snapshot_t order;
#endif
} __attribute__((aligned(CPU_LOCAL_ALIGNMENT))) timer_base_t;

static timer_base_t g_timer_bases[HOBBYOS_MAX_CPUS];
/* Failure may precede the assignment of an owner. */
static uint64_t g_timer_alloc_failures;
#ifdef HOBBYOS_SELFTEST
static task_id_t g_hold_target;
static uint64_t g_hold_generation;
static uint64_t g_bsp_pause_until;
#define TIMER_HOLD_ALL UINT64_MAX
#endif

static void stat_inc(uint64_t *value)
{
    __atomic_add_fetch(value, 1, __ATOMIC_RELAXED);
}

static bool timer_handle_equal(timer_handle_t a, timer_handle_t b)
{
    return a.id == b.id && a.generation == b.generation;
}

void timers_init(void)
{
    for (cpu_slot_t slot = 0; slot < HOBBYOS_MAX_CPUS; ++slot) {
        const cpu_local_t *area = cpu_local_remote(slot);
        if (!area) continue;
        if (area->timers) kpanic("TIMER: duplicate CPU association");
        timer_base_t *base = &g_timer_bases[slot];
        *base = (timer_base_t){0};
        spinlock_init_named(&base->lock, LOCK_CLASS_TIMERS);
        base->slot = slot;
        list_init(&base->pending);
        list_init(&base->claimed);
        base->next_id = 1;
        base->next_generation = 1;
#ifdef HOBBYOS_SELFTEST
        list_init(&base->held);
#endif
        if (area->slot != slot || !cpu_local_prepare_timers(slot, base))
            kpanic("TIMER: invalid CPU association");
    }
    console_write_debug("[CORE] Timers subsystem initialized.\n");
    console_write_debug("[SYNC][SELFTEST] WAIT_TIMER_GUARDS_OK\n");
}

/* runtime_ready certifies the local LAPIC probe, clock barrier, scheduler
 * handoff and IRQ preemption gate. Associations are permanent after boot. */
static timer_base_t *timer_storage(cpu_slot_t slot)
{
    if (slot >= HOBBYOS_MAX_CPUS)
        return NULL;
    const cpu_local_t *area = cpu_local_remote(slot);
    timer_base_t *base = &g_timer_bases[slot];
    if (!area || !area->bound || area->slot != slot || area->timers != base ||
        base->slot != slot)
        return NULL;
    return base;
}

static timer_base_t *timer_base_for(cpu_slot_t slot)
{
    if (slot >= HOBBYOS_MAX_CPUS || !irq_bootstrap_cpu_irq_ready(slot))
        return NULL;
    return timer_storage(slot);
}

/* The reaper must sleep before bootstrap idle can resume to complete the
 * voluntary handoff. CLOCKEVENT_ACTIVE certifies the BSP LAPIC and clock
 * probes. Only an admitted blocking transaction can stage work here. */
static timer_base_t *timer_bootstrap_sleep_base(void)
{
    cpu_slot_t slot;
    if (irq_is_enabled() || !cpu_local_current_slot(&slot) ||
        slot != smp_bsp_cpu_slot() || irq_bootstrap_state() != IRQ_BOOTSTRAP_CLOCKEVENT_ACTIVE ||
        scheduler_cpu_bootstrap_handoff_complete(slot)) return NULL;
    timer_base_t *base = timer_storage(slot);
    if (!base || cpu_local_remote(slot)->apic_id != lapic_get_id()) return NULL;
    return base;
}

static timer_base_t *timer_current_base(void)
{
    cpu_slot_t slot;
    if (irq_is_enabled() || !cpu_local_current_slot(&slot)) return NULL;
    timer_base_t *base = timer_base_for(slot);
    if (!base || cpu_local_remote(slot)->apic_id != lapic_get_id()) return NULL;
    return base;
}

cpu_slot_t timers_handle_owner(timer_handle_t handle)
{
    uint32_t tag = handle.id & UINT16_MAX;
    if (!tag || tag > HOBBYOS_MAX_CPUS || (handle.generation >> 48) != tag ||
        !(handle.id >> 16) || !(handle.generation & TIMER_SERIAL_MAX))
        return CPU_SLOT_INVALID;
    return tag - 1u;
}

static timer_node_t *timer_node_alloc(bool *injected)
{
    timer_node_t *node = NULL;
    if (injected)
        *injected = true;
    else
        node = kmalloc_shared(sizeof(*node));
    if (!node) {
        stat_inc(&g_timer_alloc_failures);
        return NULL;
    }
    memset(node, 0, sizeof(*node));
    list_init(&node->node);
    return node;
}

static bool timer_assign_locked(timer_base_t *base, timer_node_t *node, uint64_t delay_ms)
{
    uint64_t now = timer_get_uptime_ms();
    if (delay_ms > UINT64_MAX - now ||
        !base->next_id || base->next_id > TIMER_SERIAL_MAX ||
        !base->next_generation || base->next_generation > TIMER_SERIAL_MAX)
        return false;
    uint64_t tag = base->slot + 1u;
    node->handle.id = (base->next_id++ << 16) | tag;
    node->handle.generation = (tag << 48) | base->next_generation++;
    node->deadline_ms = now + delay_ms;
#ifdef HOBBYOS_SELFTEST
    if (node->observation) node->observation->assigned = now;
#endif
    node->state = TIMER_NODE_PENDING;
    return true;
}

static void timer_publish_locked(timer_base_t *base, timer_node_t *node)
{
    struct list_head *pos;
    list_for_each(pos, &base->pending) {
        timer_node_t *next = list_entry(pos, timer_node_t, node);
        if (next->deadline_ms > node->deadline_ms) break;
    }
    list_add_tail(&node->node, pos);
    stat_inc(&base->stats.armed);
#ifdef HOBBYOS_SELFTEST
    timer_observation_t *receipt = node->observation;
    if (receipt) {
        receipt->task = (task_handle_t){node->task_id, node->lifecycle_generation};
        receipt->wait = node->wait_generation;
        receipt->handle = node->handle;
        receipt->owner = base->slot;
        receipt->arm_apic = lapic_get_id();
        if (!cpu_local_current_slot(&receipt->arm)) kpanic("TIMER: arm observation");
        receipt->deadline = node->deadline_ms;
        receipt->armed_ms = timer_get_uptime_ms();
        receipt->pins = node->task_ref_held;
        __atomic_store_n(&receipt->armed, 1, __ATOMIC_RELEASE);
    }
#endif
}

static void timer_release_task_ref_or_panic(timer_base_t *base, timer_node_t *node)
{
    if (node->kind != TIMER_KIND_TASK_WAKE || !node->task_ref_held) {
        stat_inc(&base->stats.task_ref_duplicate_release);
        kpanic("TIMER: duplicate task ref release");
    }
    if (!scheduler_task_timer_ref_release_by_identity(node->task_id,
            node->lifecycle_generation, node->wait_generation)) {
        stat_inc(&base->stats.task_ref_release_failures);
        kpanic("TIMER: task ref release failed");
    }
    node->task_ref_held = 0;
    stat_inc(&base->stats.task_refs_released);
}

/* Private storage remains with the caller on failure. Nothing fallible
 * follows reference acquisition. A published node may be gone at restore. */
static bool timer_arm(timer_node_t *node, uint64_t delay_ms, timer_handle_t *out)
{
    irq_flags_t flags = irq_save();
    timer_base_t *base = timer_current_base();
    if (!base) {
        irq_restore(flags);
        return false;
    }
    spin_lock(&base->lock);
    bool ok = timer_assign_locked(base, node, delay_ms);
    if (ok && node->kind == TIMER_KIND_TASK_WAKE) {
        ok = scheduler_task_timer_ref_acquire_by_identity(node->task_id,
            node->lifecycle_generation, node->wait_generation);
        if (ok) {
            node->task_ref_held = 1;
            stat_inc(&base->stats.task_refs_acquired);
        }
    }
    if (ok) {
        timer_publish_locked(base, node);
        if (out) *out = node->handle;
    }
    spin_unlock(&base->lock);
    irq_restore(flags);
    return ok;
}

bool timers_add_callback(uint64_t delay_ms, timer_callback_t cb, void *ctx,
                         timer_handle_t *out)
{
    if (out) *out = (timer_handle_t){0};
    if (!cb) return false;
    timer_node_t *node = timer_node_alloc(NULL);
    if (!node) return false;
    node->kind = TIMER_KIND_CALLBACK;
    node->callback = cb;
    node->ctx = ctx;
    if (timer_arm(node, delay_ms, out)) return true;
    kfree(node);
    return false;
}

int timers_add(uint64_t delay_ms, timer_callback_t cb, void *ctx)
{
    return timers_add_callback(delay_ms, cb, ctx, NULL) ? 0 : -1;
}

struct timer_observation;
static bool timer_arm_identity(uint64_t delay_ms, task_id_t id, uint64_t lifecycle,
                          uint64_t wait_generation, task_wake_reason_t reason,
                          timer_handle_t *out, struct timer_observation *receipt)
{
    if (out) *out = (timer_handle_t){0};
    if (!id || !lifecycle || !wait_generation || reason <= TASK_WAKE_NONE ||
        reason > TASK_WAKE_ERROR) return false;
    timer_node_t *node = timer_node_alloc(NULL);
    if (!node) return false;
#ifdef HOBBYOS_SELFTEST
    node->observation = receipt;
#else
    (void)receipt;
#endif
    node->kind = TIMER_KIND_TASK_WAKE;
    node->task_id = id;
    node->lifecycle_generation = lifecycle;
    node->wait_generation = wait_generation;
    node->wake_reason = reason;
    if (timer_arm(node, delay_ms, out)) return true;
    kfree(node);
    return false;
}

bool timers_arm_task_wake(uint64_t delay_ms, task_id_t id, uint64_t lifecycle,
                          uint64_t wait_generation, task_wake_reason_t reason,
                          timer_handle_t *out)
{
    return timer_arm_identity(delay_ms, id, lifecycle, wait_generation, reason, out, NULL);
}

static timer_node_t *find_handle_locked(struct list_head *head, timer_handle_t handle)
{
    struct list_head *pos;
    list_for_each(pos, head) {
        timer_node_t *node = list_entry(pos, timer_node_t, node);
        if (timer_handle_equal(node->handle, handle)) return node;
    }
    return NULL;
}

static timer_node_t *timer_claimed_locked(timer_base_t *base, timer_handle_t handle)
{
    timer_node_t *node = find_handle_locked(&base->claimed, handle);
#ifdef HOBBYOS_SELFTEST
    if (!node) node = find_handle_locked(&base->held, handle);
#endif
    return node;
}

static bool timer_dispatch_locked(timer_base_t *base, timer_handle_t handle)
{
    return __atomic_load_n(&base->dispatch.id, __ATOMIC_ACQUIRE) == handle.id &&
           base->dispatch.generation == handle.generation;
}

timer_cancel_result_t timers_cancel(timer_handle_t handle)
{
    timer_base_t *base = timer_base_for(timers_handle_owner(handle));
    if (!base) return TIMER_CANCEL_INVALID;
    irq_flags_t flags = spin_lock_irqsave(&base->lock);
    timer_node_t *found = find_handle_locked(&base->pending, handle);
    if (found) {
        found->state = TIMER_NODE_CANCELLED;
        list_del(&found->node);
        stat_inc(&base->stats.cancelled);
        spin_unlock_irqrestore(&base->lock, flags);
        if (found->kind == TIMER_KIND_TASK_WAKE)
            timer_release_task_ref_or_panic(base, found);
        kfree(found);
        return TIMER_CANCELLED;
    }
    bool owned = timer_claimed_locked(base, handle) || timer_dispatch_locked(base, handle);
    stat_inc(&base->stats.duplicate_cancel);
    spin_unlock_irqrestore(&base->lock, flags);
    return owned ? TIMER_CANCEL_ALREADY_CLAIMED : TIMER_CANCEL_NOT_FOUND;
}

#ifdef HOBBYOS_SELFTEST
static void timer_record_order_locked(timer_base_t *base, timer_handle_t handle)
{
    timers_test_order_snapshot_t *order = &base->order;
    if (!order->active) return;
    if (timer_handle_equal(handle, order->old_handle)) {
        if (order->old_selected) order->order_violation = 1;
        order->old_selected = 1;
    } else if (timer_handle_equal(handle, order->new_handle)) {
        if (!order->old_selected || order->new_selected) order->order_violation = 1;
        order->new_selected = 1;
    } else return;
    if (order->remaining) --order->remaining;
}
#endif

timer_poll_result_t timers_poll_at(cpu_slot_t slot, uint64_t now)
{
    timer_base_t *base = timer_current_base();
    if (!base || slot != base->slot) return TIMER_POLL_INVALID;
#ifdef HOBBYOS_SELFTEST
    if (slot == smp_bsp_cpu_slot() &&
        now < __atomic_load_n(&g_bsp_pause_until, __ATOMIC_ACQUIRE))
        return TIMER_POLL_PAUSED;
#endif
    if (!spin_trylock(&base->lock)) return TIMER_POLL_BUSY;
    if (__atomic_load_n(&base->dispatch.id, __ATOMIC_RELAXED))
        kpanic("TIMER: nested local dispatch");
#ifdef HOBBYOS_SELFTEST
    task_id_t target = __atomic_load_n(&g_hold_target, __ATOMIC_ACQUIRE);
#endif
#ifdef HOBBYOS_TIMER_NEGATIVE_NEW_DUE_BYPASS
    timer_node_t *newly_due = NULL;
#endif
    for (unsigned count = 0; count < TIMER_CLAIM_BUDGET; ++count) {
        if (list_empty(&base->pending)) break;
        timer_node_t *node = list_first_entry(&base->pending, timer_node_t, node);
        if (node->deadline_ms > now) break;
        list_del(&node->node);
        node->state = TIMER_NODE_CLAIMED;
        stat_inc(&base->stats.claimed);
#ifdef HOBBYOS_SELFTEST
        if (target && node->kind == TIMER_KIND_TASK_WAKE && node->task_id == target) {
            list_add_tail(&node->node, &base->held);
            continue;
        }
#endif
        list_add_tail(&node->node, &base->claimed);
#ifdef HOBBYOS_TIMER_NEGATIVE_NEW_DUE_BYPASS
        if (!newly_due) newly_due = node;
#endif
    }
    struct list_head *eligible = &base->claimed;
#ifdef HOBBYOS_SELFTEST
    if (!target && !list_empty(&base->held)) eligible = &base->held;
    if (target == TIMER_HOLD_ALL) eligible = NULL;
#endif
    timer_node_t *dispatch = NULL;
    if (eligible && !list_empty(eligible)) {
        dispatch = list_first_entry(eligible, timer_node_t, node);
#ifdef HOBBYOS_TIMER_NEGATIVE_NEW_DUE_BYPASS
        if (newly_due) dispatch = newly_due;
#endif
#ifdef HOBBYOS_SELFTEST
        timer_record_order_locked(base, dispatch->handle);
#endif
        list_del(&dispatch->node);
        base->dispatch.generation = dispatch->handle.generation;
        __atomic_store_n(&base->dispatch.id, dispatch->handle.id, __ATOMIC_RELEASE);
    }
    spin_unlock(&base->lock);
    if (!dispatch) return TIMER_POLL_COMPLETE;
    if (dispatch->kind == TIMER_KIND_CALLBACK) {
        dispatch->callback(dispatch->ctx);
    } else {
#ifdef HOBBYOS_SELFTEST
        timer_observation_t *receipt = dispatch->observation;
        if (receipt) {
            if (!cpu_local_current_slot(&receipt->dispatch)) kpanic("TIMER: dispatch observation");
            receipt->dispatch_apic = lapic_get_id();
            receipt->dispatched_ms = now;
        }
#endif
        scheduler_wake_status_t wake = scheduler_wake_task_by_identity(dispatch->task_id,
            dispatch->lifecycle_generation, dispatch->wait_generation, dispatch->wake_reason);
        if (wake==SCHED_WAKE_REFUSED || wake==SCHED_WAKE_FATAL)
            kpanic("TIMER: task wake context refused");
        if (wake != SCHED_WAKE_WON) stat_inc(&base->stats.stale_task_wakes);
        timer_release_task_ref_or_panic(base, dispatch);
#ifdef HOBBYOS_SELFTEST
        if (receipt) {
            receipt->status = wake;
            __atomic_store_n(&receipt->released, 1, __ATOMIC_RELEASE);
        }
#endif
    }
    kfree(dispatch);
    stat_inc(&base->stats.dispatched);
    __atomic_store_n(&base->dispatch.id, 0, __ATOMIC_RELEASE);
    return TIMER_POLL_COMPLETE;
}

#ifdef HOBBYOS_SELFTEST
/* Serialize changes to the test configuration only. Each local poll samples
 * the target without acquiring a remote lock. */
static bool timer_set_hold(task_id_t id)
{
    timer_base_t *control = timer_base_for(smp_bsp_cpu_slot());
    if (!control) return false;
    irq_flags_t flags = spin_lock_irqsave(&control->lock);
    task_id_t old = __atomic_load_n(&g_hold_target, __ATOMIC_RELAXED);
    bool ok = !id || !old || old == id;
    if (ok) {
        __atomic_store_n(&g_hold_target, id, __ATOMIC_RELEASE);
        ++g_hold_generation;
    }
    spin_unlock_irqrestore(&control->lock, flags);
    return ok;
}

void timers_test_hold_claimed(bool hold)
{
    if (!timer_set_hold(hold ? TIMER_HOLD_ALL : TASK_ID_INVALID))
        kpanic("TIMER: conflicting claim hold");
}

void timers_test_hold_claimed_task(task_id_t id, bool hold)
{
    (void)timers_test_set_claim_hold(id, hold);
}

bool timers_test_set_claim_hold(task_id_t id, bool hold)
{
    if (hold && (!id || id == TIMER_HOLD_ALL)) return false;
    return timer_set_hold(hold ? id : TASK_ID_INVALID);
}

void timers_test_claim_hold_snapshot(timers_test_claim_hold_snapshot_t *out)
{
    timer_base_t *control = timer_base_for(smp_bsp_cpu_slot());
    if (!out || !control) return;
    irq_flags_t flags = spin_lock_irqsave(&control->lock);
    task_id_t id = __atomic_load_n(&g_hold_target, __ATOMIC_RELAXED);
    *out = (timers_test_claim_hold_snapshot_t){
        .active = id != TASK_ID_INVALID,
        .task_id = id == TIMER_HOLD_ALL ? TASK_ID_INVALID : id,
        .generation = g_hold_generation
    };
    spin_unlock_irqrestore(&control->lock, flags);
}

struct timer_node *timers_test_reserve(void)
{
    return timer_node_alloc(NULL);
}

void timers_test_discard(struct timer_node *node)
{
    if (node) kfree(node);
}

bool timers_test_publish_reserved(struct timer_node **reserved, timer_callback_t cb,
                                  void *ctx, timer_handle_t *out)
{
    if (out) *out = (timer_handle_t){0};
    if (!reserved || !*reserved || !cb) return false;
    timer_node_t *node = *reserved;
    node->kind = TIMER_KIND_CALLBACK;
    node->callback = cb;
    node->ctx = ctx;
    if (!timer_arm(node, 0, out)) return false;
    *reserved = NULL;
    return true;
}

bool timers_test_arm_order_pair(timer_callback_t callback, void *old_ctx,
                                void *new_ctx, uint64_t *out_generation)
{
    if (!callback || !out_generation) return false;
    *out_generation = 0;
    timer_node_t *older = timer_node_alloc(NULL);
    timer_node_t *newer = timer_node_alloc(NULL);
    bool ok = false;
    if (older && newer) {
        older->callback = newer->callback = callback;
        older->kind = newer->kind = TIMER_KIND_CALLBACK;
        older->ctx = old_ctx;
        newer->ctx = new_ctx;
        irq_flags_t flags = irq_save();
        timer_base_t *base = timer_current_base();
        if (base) {
            spin_lock(&base->lock);
            if (!base->order.active && timer_assign_locked(base, older, 0) &&
                timer_assign_locked(base, newer, 0)) {
                older->state = TIMER_NODE_CLAIMED;
                list_add_tail(&older->node, &base->claimed);
                stat_inc(&base->stats.armed);
                stat_inc(&base->stats.claimed);
                timer_publish_locked(base, newer);
                base->order = (timers_test_order_snapshot_t){
                    .active = 1, .remaining = 2,
                    .generation = older->handle.id,
                    .old_handle = older->handle, .new_handle = newer->handle
                };
                *out_generation = base->order.generation;
                ok = true;
            }
            spin_unlock(&base->lock);
        }
        irq_restore(flags);
    }
    if (!ok) {
        timers_test_discard(older);
        timers_test_discard(newer);
    }
    return ok;
}

static timer_node_t *timer_test_detach_locked(timer_base_t *base, timer_handle_t handle)
{
    timer_node_t *node = find_handle_locked(&base->pending, handle);
    if (!node) node = timer_claimed_locked(base, handle);
    if (node) {
        node->state = TIMER_NODE_CANCELLED;
        list_del(&node->node);
        stat_inc(&base->stats.cancelled);
    }
    return node;
}

bool timers_test_order_finish(uint64_t generation, timers_test_order_snapshot_t *out)
{
    timer_base_t *base = timer_base_for((generation & UINT16_MAX) - 1u);
    if (!out || !base) return false;
    irq_flags_t flags = spin_lock_irqsave(&base->lock);
    if (!base->order.active || base->order.generation != generation) {
        spin_unlock_irqrestore(&base->lock, flags);
        return false;
    }
    *out = base->order;
    timer_node_t *older = timer_test_detach_locked(base, out->old_handle);
    timer_node_t *newer = timer_test_detach_locked(base, out->new_handle);
    out->residual = !!older + !!newer;
    base->order = (timers_test_order_snapshot_t){0};
    spin_unlock_irqrestore(&base->lock, flags);
    timers_test_discard(older);
    timers_test_discard(newer);
    return true;
}

static bool timer_copy_claims(struct list_head *head, cpu_slot_t slot,
                              timer_handle_t *out, uint32_t capacity, uint32_t *count)
{
    bool valid = true;
    uint32_t used = *count;
    struct list_head *pos;
    list_for_each(pos, head) {
        timer_node_t *node = list_entry(pos, timer_node_t, node);
        if (used == capacity || node->state != TIMER_NODE_CLAIMED ||
            timers_handle_owner(node->handle) != slot) {
            valid = false;
            break;
        }
        out[used++] = node->handle;
    }
    *count = used;
    return valid;
}

bool timers_test_claimed_handles(timer_handle_t *out, uint32_t capacity, uint32_t *count)
{
    if (!out || !count || !capacity) return false;
    *count = 0;
    uint32_t used = 0;
    for (cpu_slot_t slot = 0; slot < HOBBYOS_MAX_CPUS; ++slot) {
        timer_base_t *base = timer_base_for(slot);
        if (!base) continue;
        irq_flags_t flags = spin_lock_irqsave(&base->lock);
        bool ok = timer_copy_claims(&base->claimed, slot, out, capacity, &used) &&
                  timer_copy_claims(&base->held, slot, out, capacity, &used);
        spin_unlock_irqrestore(&base->lock, flags);
        if (!ok) return false;
    }
    *count = used;
    return true;
}

bool timers_test_handle_present(timer_handle_t handle, timer_node_state_t *state)
{
    timer_base_t *base = timer_base_for(timers_handle_owner(handle));
    if (!base) return false;
    irq_flags_t flags = spin_lock_irqsave(&base->lock);
    timer_node_t *node = find_handle_locked(&base->pending, handle);
    if (!node) node = timer_claimed_locked(base, handle);
    bool found = node != NULL;
    if (found && state) *state = node->state;
    spin_unlock_irqrestore(&base->lock, flags);
    return found;
}

bool timers_test_dispatch_active(timer_handle_t handle)
{
    timer_base_t *base = timer_base_for(timers_handle_owner(handle));
    if (!base) return false;
    irq_flags_t flags = spin_lock_irqsave(&base->lock);
    bool active = timer_dispatch_locked(base, handle);
    spin_unlock_irqrestore(&base->lock, flags);
    return active;
}

bool timers_test_backlog_drained(timer_stats_t *out)
{
    timers_get_stats(out);
    return !out->claimed_now && !out->dispatching_now;
}

bool timers_test_find_claimed_task_wake(task_id_t id, timer_handle_t *out,
                                        uint64_t *lifecycle, uint64_t *wait_generation)
{
    for (cpu_slot_t slot = 0; slot < HOBBYOS_MAX_CPUS; ++slot) {
        timer_base_t *base = timer_base_for(slot);
        if (!base) continue;
        irq_flags_t flags = spin_lock_irqsave(&base->lock);
        struct list_head *heads[] = {&base->claimed, &base->held};
        for (unsigned i = 0; i < 2; ++i) {
            struct list_head *pos;
            list_for_each(pos, heads[i]) {
                timer_node_t *node = list_entry(pos, timer_node_t, node);
                if (node->kind != TIMER_KIND_TASK_WAKE || node->task_id != id ||
                    !node->task_ref_held) continue;
                if (out) *out = node->handle;
                if (lifecycle) *lifecycle = node->lifecycle_generation;
                if (wait_generation) *wait_generation = node->wait_generation;
                spin_unlock_irqrestore(&base->lock, flags);
                return true;
            }
        }
        spin_unlock_irqrestore(&base->lock, flags);
    }
    return false;
}

bool timers_test_task_wake_snapshot(task_handle_t target, timers_test_task_wake_snapshot_t *out)
{
    if (!out || !target.id) return false;
    *out = (timers_test_task_wake_snapshot_t){.target = target};
    for (cpu_slot_t slot = 0; slot < HOBBYOS_MAX_CPUS; ++slot) {
        timer_base_t *base = timer_base_for(slot);
        if (!base) continue;
        irq_flags_t flags = spin_lock_irqsave(&base->lock);
        struct list_head *heads[] = {&base->pending, &base->claimed, &base->held};
        for (unsigned i = 0; i < 3; ++i) {
            struct list_head *pos;
            list_for_each(pos, heads[i]) {
                timer_node_t *node = list_entry(pos, timer_node_t, node);
                if (node->kind != TIMER_KIND_TASK_WAKE || node->task_id != target.id) continue;
                if (node->lifecycle_generation != target.lifecycle_generation) {
                    out->found_wrong_lifecycle = 1;
                    continue;
                }
                if (i == 0) {
                    ++out->pending_nodes;
                    if (!out->first_pending.id) out->first_pending = node->handle;
                } else {
                    ++out->claimed_nodes;
                    if (!out->first_claimed.id) out->first_claimed = node->handle;
                }
                if (node->task_ref_held) ++out->refs_held;
                out->wait_generation = node->wait_generation;
            }
        }
        spin_unlock_irqrestore(&base->lock, flags);
    }
    return true;
}

int timers_test_dispatch_task_wake(task_id_t id, uint64_t lifecycle, uint64_t wait_generation)
{
    return scheduler_wake_task_by_identity(id, lifecycle, wait_generation, TASK_WAKE_TIMEOUT);
}
#endif

void timers_get_stats(timer_stats_t *out)
{
    if (!out) return;
    *out = (timer_stats_t){
        .alloc_failures = __atomic_load_n(&g_timer_alloc_failures, __ATOMIC_RELAXED)
    };
    for (cpu_slot_t slot = 0; slot < HOBBYOS_MAX_CPUS; ++slot) {
        timer_base_t *base = timer_base_for(slot);
        if (!base) continue;
        irq_flags_t flags = spin_lock_irqsave(&base->lock);
#define SUM_FIELD(field) out->field += __atomic_load_n(&base->stats.field, __ATOMIC_RELAXED)
        SUM_FIELD(armed);
        SUM_FIELD(cancelled);
        SUM_FIELD(claimed);
        SUM_FIELD(dispatched);
        SUM_FIELD(stale_task_wakes);
        SUM_FIELD(duplicate_cancel);
        SUM_FIELD(task_refs_acquired);
        SUM_FIELD(task_refs_released);
        SUM_FIELD(task_ref_release_failures);
        SUM_FIELD(task_ref_duplicate_release);
#undef SUM_FIELD
        struct list_head *pos;
        list_for_each(pos, &base->pending) ++out->pending;
        list_for_each(pos, &base->claimed) ++out->claimed_now;
#ifdef HOBBYOS_SELFTEST
        list_for_each(pos, &base->held) ++out->claimed_now;
        if (__atomic_load_n(&base->dispatch.id, __ATOMIC_ACQUIRE))
            ++out->dispatching_now;
#endif
        spin_unlock_irqrestore(&base->lock, flags);
    }
}

static bool timer_list_valid(timer_base_t *base, struct list_head *head, timer_node_state_t state)
{
    uint64_t deadline = 0, previous = 0;
    struct list_head *pos;
    list_for_each(pos, head) {
        timer_node_t *node = list_entry(pos, timer_node_t, node);
        if (node->state != state || timers_handle_owner(node->handle) != base->slot ||
            timer_dispatch_locked(base, node->handle) ||
            (node->kind == TIMER_KIND_CALLBACK ? !node->callback :
             node->kind != TIMER_KIND_TASK_WAKE || !node->task_ref_held))
            return false;
        if (state == TIMER_NODE_PENDING &&
            (node->deadline_ms < deadline ||
             (node->deadline_ms == deadline && node->handle.id <= previous) ||
             timer_claimed_locked(base, node->handle))) return false;
        if (find_handle_locked(head, node->handle) != node) return false;
        deadline = node->deadline_ms;
        previous = node->handle.id;
    }
    return true;
}

bool timers_validate(void)
{
#ifdef HOBBYOS_SELFTEST
    if (__atomic_load_n(&g_hold_target, __ATOMIC_ACQUIRE)) return false;
#endif
    for (cpu_slot_t slot = 0; slot < HOBBYOS_MAX_CPUS; ++slot) {
        timer_base_t *base = timer_base_for(slot);
        if (!base) {
            if (irq_bootstrap_cpu_irq_ready(slot)) return false;
            continue;
        }
        irq_flags_t flags = spin_lock_irqsave(&base->lock);
        bool ok = timer_list_valid(base, &base->pending, TIMER_NODE_PENDING) &&
                  timer_list_valid(base, &base->claimed, TIMER_NODE_CLAIMED);
#ifdef HOBBYOS_SELFTEST
        ok = ok && !base->order.active && timer_list_valid(base, &base->held, TIMER_NODE_CLAIMED);
#endif
        spin_unlock_irqrestore(&base->lock, flags);
        if (!ok) return false;
    }
    return true;
}
static task_wait_result_t timer_delay_fallback(uint64_t ms, bool interrupts_enabled)
{
    uint64_t start = timer_get_uptime_ms();
    if (ms > UINT64_MAX - start) return TASK_WAIT_RESULT_ERROR;
    if (!interrupts_enabled) {
        uint64_t capped_ms = ms > 10000u ? 10000u : ms;
        volatile uint64_t spins = capped_ms * 10000u + 1u;
        while (spins--) spin_cpu_relax();
        return TASK_WAIT_RESULT_OK;
    }
    while (timer_get_uptime_ms() < start + ms) __asm__ volatile("hlt");
    return TASK_WAIT_RESULT_OK;
}

#ifdef HOBBYOS_SELFTEST
task_wait_result_t timers_test_fallback_delay(uint64_t ms, bool interrupts_enabled)
{
    return timer_delay_fallback(ms, interrupts_enabled);
}
#endif

static task_wait_result_t timer_sleep_request(uint64_t ms, bool *injected,
                                              struct timer_observation *receipt)
{
    if (preempt_count()) return TASK_WAIT_RESULT_ERROR;
    if (!ms) {
        if (scheduler_current_context_can_block()) schedule_voluntary();
        return TASK_WAIT_RESULT_OK;
    }
    if (!scheduler_current_context_can_block())
        return timer_delay_fallback(ms, irq_is_enabled());
    scheduler_wait_admission_t admission;
    if (!scheduler_wait_admit(&admission, 1)) return TASK_WAIT_RESULT_ERROR;
    timer_node_t *node = timer_node_alloc(injected);
    if (!node) return TASK_WAIT_RESULT_ERROR;
#ifdef HOBBYOS_SELFTEST
    node->observation = receipt;
#else
    (void)receipt;
#endif
    irq_flags_t flags = irq_save();
    timer_base_t *base = timer_current_base();
    if (!base) base = timer_bootstrap_sleep_base();
    if (!base) {
        irq_restore(flags);
        kfree(node);
        return TASK_WAIT_RESULT_ERROR;
    }
    spin_lock(&base->lock);
    task_block_token_t token;
    scheduler_block_prepare_result_t prepared = scheduler_prepare_block_interruptible(
        NULL, TASK_SLEEPING, TASK_WAIT_TIMER_SLEEP, 0, &token, &admission);
    if (prepared != SCHED_BLOCK_PREPARED) {
        spin_unlock(&base->lock);
        irq_restore(flags);
        kfree(node);
        return prepared == SCHED_BLOCK_CANCELLED ? TASK_WAIT_RESULT_CANCELLED : TASK_WAIT_RESULT_ERROR;
    }
    node->kind = TIMER_KIND_TASK_WAKE;
    node->task_id = token.task->id;
    node->lifecycle_generation = token.lifecycle_generation;
    node->wait_generation = token.wait_generation;
    node->wake_reason = TASK_WAKE_TIMEOUT;
    if (!timer_assign_locked(base, node, ms) ||
        !scheduler_task_timer_ref_acquire_locked(token.task, node->lifecycle_generation,
                                                 node->wait_generation)) {
        scheduler_abort_block(&token, TASK_WAKE_ERROR);
        spin_unlock(&base->lock);
        irq_restore(flags);
        kfree(node);
        return TASK_WAIT_RESULT_ERROR;
    }
    node->task_ref_held = 1;
    stat_inc(&base->stats.task_refs_acquired);
    timer_publish_locked(base, node);
    timer_handle_t handle = node->handle;
    spin_unlock(&base->lock);
    task_wait_result_t result = scheduler_commit_block(&token);
#ifdef HOBBYOS_SELFTEST
    if (receipt) {
        if (!cpu_local_current_slot(&receipt->resume)) kpanic("TIMER: resume observation");
        receipt->resume_apic = lapic_get_id();
        receipt->resumed_ms = timer_get_uptime_ms();
    }
#endif
    irq_restore(flags);
    if (result != TASK_WAIT_RESULT_TIMEOUT) (void)timers_cancel(handle);
    return result;
}

task_wait_result_t timer_sleep_interruptible(uint64_t ms)
{
    return timer_sleep_request(ms, NULL, NULL);
}

#ifdef HOBBYOS_SELFTEST
task_wait_result_t timers_test_sleep_oom(uint64_t ms, bool *injected)
{
    if (!injected) return TASK_WAIT_RESULT_ERROR;
    *injected = false;
    return timer_sleep_request(ms, injected, NULL);
}
#endif

#ifdef HOBBYOS_SELFTEST
task_wait_result_t timers_test_sleep(uint64_t delay, timer_observation_t *receipt)
{
    return timer_sleep_request(delay, NULL, receipt);
}

bool timers_test_remote_arm(task_handle_t task, uint64_t wait, uint64_t delay,
                            timer_observation_t *receipt)
{
    return receipt && timer_arm_identity(delay, task.id, task.lifecycle_generation,
                                         wait, TASK_WAKE_TIMEOUT, NULL, receipt);
}

bool timers_test_pause_bsp(uint64_t until)
{
    timer_base_t *base = timer_current_base();
    if (!base || base->slot != smp_bsp_cpu_slot()) return false;
    uint64_t now = timer_get_uptime_ms();
    if (until <= now || until - now > 4000u) return false;
    __atomic_store_n(&g_bsp_pause_until, until, __ATOMIC_RELEASE);
    return true;
}

bool timers_test_hold_local(timer_lock_trial_t *trial)
{
    irq_flags_t flags = irq_save();
    timer_base_t *base = timer_current_base();
    if (!base || !__atomic_load_n(&trial->waiting, __ATOMIC_ACQUIRE)) {
        irq_restore(flags);
        return false;
    }
    spin_lock(&base->lock);
    trial->begin = timer_get_uptime_ms();
    __atomic_store_n(&trial->held, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&trial->linked, __ATOMIC_ACQUIRE) &&
           timer_get_uptime_ms() - trial->begin < 2000u) spin_cpu_relax();
    bool linked = __atomic_load_n(&trial->linked, __ATOMIC_ACQUIRE);
    trial->end = timer_get_uptime_ms();
    spin_unlock(&base->lock);
    __atomic_store_n(&trial->unlocked, 1, __ATOMIC_RELEASE);
    irq_restore(flags);
    return linked && trial->end - trial->begin < 2000u;
}
#endif
