#include "task_registry.h"
#include "rcu.h"
#include "spinlock.h"
#include "preempt.h"
#include "../smp/cpu_local.h"
#include "../libc/memory.h"

static spinlock_t g_task_registry_lock =
    SPINLOCK_INITIALIZER(LOCK_CLASS_TASK_REGISTRY);
/* Keep the established terminal-readback symbols; ownership is now here. */
static struct list_head g_all_tasks;
static uint32_t g_all_tasks_count;
static uint64_t g_task_registry_generation;
static uint64_t g_registry_observation;
static task_id_t g_next_task_id;
static uint64_t g_next_lifecycle_generation;
static task_registry_stats_t g_registry_stats;
static uint64_t g_registry_lease;
#ifdef HOBBYOS_SELFTEST
uint64_t registry_test_leases[HOBBYOS_MAX_CPUS];
#endif
static uint32_t g_registry_owner = UINT32_MAX;
static uint8_t g_registry_ready;
static task_t *g_staged;
static void commit_tail(void);

#define REGISTRY_BOUND (STACK_TASK_SLOTS + HOBBYOS_MAX_CPUS)
#define EVENT_LIMIT (UINT64_MAX / HOBBYOS_MAX_CPUS)
typedef struct {
    uint64_t acquired, released, lookups, misses, stale, refused;
    uint8_t capturing;
    task_t *page[REGISTRY_BOUND];
} __attribute__((aligned(128))) registry_lane_t;

#if __STDC_HOSTED__
static registry_lane_t lanes[HOBBYOS_MAX_CPUS];
#define REGISTRY_LANES HOBBYOS_MAX_CPUS
#else
#include "../smp/boot_storage.h"
static registry_lane_t *lanes;
#define REGISTRY_LANES g_cpu_count
#endif
static struct {
    uint64_t generation, observation;
    uint32_t count;
    bool changing;
} view;

#define READ_VIEW(field) __atomic_load_n(&view.field,__ATOMIC_SEQ_CST)
#define WRITE_VIEW(field, value) __atomic_store_n(&view.field,(value),__ATOMIC_SEQ_CST)
#define EVENT(field) __atomic_load_n(&(field),__ATOMIC_ACQUIRE)

#ifdef HOBBYOS_REMOTE_WAKE_ADMISSION_TEST
void remote_wake_host_admission(task_t *task, bool single, bool busy);
#define ADMISSION_OBSERVE(task,single,busy) remote_wake_host_admission(task,single,busy)
#else
#define ADMISSION_OBSERVE(task,single,busy) ((void)0)
#endif

/* No waiting for another resource in this leaf. Mask local IRQs before
 * attempting it so an interrupted task can never be its own predecessor. */
static irq_flags_t admission_enter(task_t *task)
{
    irq_flags_t flags=irq_save();
    while (__atomic_test_and_set(&task->registry_busy,__ATOMIC_ACQUIRE)) {
        ADMISSION_OBSERVE(task,false,true);
        spin_cpu_relax();
    }
    ADMISSION_OBSERVE(task,false,false);
    return flags;
}

static void admission_leave(task_t *task, irq_flags_t flags)
{
    __atomic_clear(&task->registry_busy,__ATOMIC_RELEASE);
    irq_restore(flags);
}

static registry_lane_t *events(void)
{
    cpu_slot_t slot;
    if (!cpu_local_current_slot(&slot) || slot>=REGISTRY_LANES)
        kpanic("Registry owner identity");
    return &lanes[slot];
}

static void event_add(uint64_t *counter)
{
    /* Owner writes with IF clear. A migrating put can discharge all CPUs'
     * acquisitions, bounded in sum by HOBBYOS_MAX_CPUS * EVENT_LIMIT. */
    __atomic_store_n(counter,EVENT(*counter)+1,__ATOMIC_RELEASE);
}

static void finish_change(void)
{
    WRITE_VIEW(generation,g_task_registry_generation);
    WRITE_VIEW(count,g_all_tasks_count);
    WRITE_VIEW(observation,g_registry_observation);
    WRITE_VIEW(changing,false);
}

static bool guard_valid(const task_registry_guard_t *guard)
{
    cpu_slot_t slot;
    return guard && guard->active && !irq_is_enabled() && preempt_count() &&
        cpu_local_current_slot(&slot) && slot == guard->slot &&
        __atomic_load_n(&g_registry_owner, __ATOMIC_ACQUIRE) == slot &&
        __atomic_load_n(&g_registry_lease, __ATOMIC_ACQUIRE) == guard->lease;
}

bool task_registry_init(void)
{
    if (__atomic_load_n(&g_registry_ready, __ATOMIC_ACQUIRE)) return false;
#if !__STDC_HOSTED__
    lanes=smp_boot_array(sizeof(*lanes));
    if (!lanes) kpanic("Registry: insufficient RAM for active CPUs");
#endif
    spinlock_init_named(&g_task_registry_lock, LOCK_CLASS_TASK_REGISTRY);
    list_init(&g_all_tasks);
    g_all_tasks_count = 0;
    g_task_registry_generation = 0;
    g_registry_observation = 0;
    g_next_task_id = g_next_lifecycle_generation = 1;
    memset(&g_registry_stats, 0, sizeof(g_registry_stats));
    __atomic_store_n(&g_registry_lease, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_registry_owner, UINT32_MAX, __ATOMIC_RELAXED);
    __atomic_store_n(&g_registry_ready, 1, __ATOMIC_RELEASE);
    return true;
}

static task_registry_result_t enter(task_registry_guard_t *out, bool try_only)
{
    if (!out || !__atomic_load_n(&g_registry_ready, __ATOMIC_ACQUIRE))
        return TASK_REGISTRY_INVALID;
    irq_flags_t flags = irq_save();
    cpu_slot_t slot;
    if (!cpu_local_current_slot(&slot) || slot >= HOBBYOS_MAX_CPUS) {
        irq_restore(flags);
        return TASK_REGISTRY_INVALID;
    }
    if (try_only) {
        if (!spin_trylock(&g_task_registry_lock)) {
            irq_restore(flags);
            return TASK_REGISTRY_BUSY;
        }
    } else spin_lock(&g_task_registry_lock);
    uint64_t lease = __atomic_load_n(&g_registry_lease, __ATOMIC_RELAXED);
    if (lease == UINT64_MAX) {
        spin_unlock(&g_task_registry_lock);
        irq_restore(flags);
        return TASK_REGISTRY_OVERFLOW;
    }
    __atomic_store_n(&g_registry_lease, ++lease, __ATOMIC_RELEASE);
#ifdef HOBBYOS_SELFTEST
    /* Per-slot successful R acquisitions. Bounded by the global lease. */
    __atomic_store_n(&registry_test_leases[slot],
        __atomic_load_n(&registry_test_leases[slot],__ATOMIC_RELAXED)+1,__ATOMIC_RELEASE);
#endif
    __atomic_store_n(&g_registry_owner, slot, __ATOMIC_RELEASE);
    *out = (task_registry_guard_t){flags, lease, slot, 1};
    return TASK_REGISTRY_OK;
}

task_registry_result_t task_registry_enter(task_registry_guard_t *out)
{
    return enter(out, false);
}

task_registry_result_t task_registry_try_enter(task_registry_guard_t *out)
{
    return enter(out, true);
}

task_registry_result_t task_registry_leave(task_registry_guard_t *guard)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    commit_tail();
    irq_flags_t flags = guard->irq_flags;
    *guard = (task_registry_guard_t){0};
    __atomic_store_n(&g_registry_owner, UINT32_MAX, __ATOMIC_RELEASE);
    spin_unlock(&g_task_registry_lock);
    irq_restore(flags);
    return TASK_REGISTRY_OK;
}

struct list_head *task_registry_head(const task_registry_guard_t *guard)
{
    return guard_valid(guard) ? &g_all_tasks : NULL;
}

task_registry_result_t task_registry_stats_locked(
    const task_registry_guard_t *guard, task_registry_stats_t *out)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!out) return TASK_REGISTRY_INVALID;
    task_registry_stats_t value = g_registry_stats;
    /* First all releases, then all acquisitions. This bounds the live
     * population from above at the middle and is exact when quiescent. */
    for (uint32_t i=0;i<REGISTRY_LANES;i++)
        value.references_released+=EVENT(lanes[i].released);
    for (uint32_t i=0;i<REGISTRY_LANES;i++) {
        value.references_acquired+=EVENT(lanes[i].acquired);
        value.lookups+=EVENT(lanes[i].lookups);
        value.misses+=EVENT(lanes[i].misses);
        value.stale+=EVENT(lanes[i].stale);
        value.refused_references+=EVENT(lanes[i].refused);
    }
    value.references_current=value.references_acquired-value.references_released;
    value.count = g_all_tasks_count;
    value.generation = g_task_registry_generation;
    *out = value;
    return TASK_REGISTRY_OK;
}

task_registry_result_t task_registry_identify(
    const task_registry_guard_t *guard, task_t *task)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!task || task->id || task->lifecycle_generation ||
        task->registry_registered || task->registry_references || task->reap_claimed)
        return TASK_REGISTRY_INVALID;
    if (!g_next_task_id || !g_next_lifecycle_generation)
        return TASK_REGISTRY_OVERFLOW;
    task->id = g_next_task_id;
    task->lifecycle_generation = g_next_lifecycle_generation;
    g_next_task_id = g_next_task_id == UINT64_MAX ? 0 : g_next_task_id + 1;
    g_next_lifecycle_generation = g_next_lifecycle_generation == UINT64_MAX ?
        0 : g_next_lifecycle_generation + 1;
    return TASK_REGISTRY_OK;
}

static task_t *find_locked(task_id_t id)
{
    struct list_head *node;
    list_for_each(node, &g_all_tasks) {
        task_t *task = list_entry(node, task_t, registry_list);
        if (task->id == id) return task;
    }
    return NULL;
}

task_registry_result_t task_registry_publish(
    const task_registry_guard_t *guard, task_t *task)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!task || !task->id || !task->lifecycle_generation ||
        !__atomic_load_n(&task->state_lock_ready,__ATOMIC_ACQUIRE) ||
        task->state_lock_lifecycle != task->lifecycle_generation ||
        task->registry_registered || task->reap_claimed ||
        task->registry_references || task->registry_ref_acquires ||
        task->registry_ref_releases || task->name[sizeof(task->name)-1] ||
        task->registry_list.next != &task->registry_list ||
        task->registry_list.prev != &task->registry_list || task->registry_busy ||
        (g_staged && g_staged->id==task->id) || find_locked(task->id))
        return TASK_REGISTRY_INVALID;
    if (g_all_tasks_count >= REGISTRY_BOUND) return TASK_REGISTRY_CAPACITY;
    if (g_task_registry_generation == UINT64_MAX || g_registry_observation == UINT64_MAX ||
        g_registry_stats.publications == UINT64_MAX) return TASK_REGISTRY_OVERFLOW;
    commit_tail();
    g_staged=task;
    task->registry_registered = 1;
    ++g_all_tasks_count;
    ++g_task_registry_generation;
    ++g_registry_observation;
    ++g_registry_stats.publications;
    return TASK_REGISTRY_OK;
}

/* The guard can still abort the last private append. No reader ever
 * follows a link into a creation that failed its READY transaction. */
static void commit_tail(void)
{
    if (!g_staged) return;
    struct list_head *node=&g_staged->registry_list;
    struct list_head *tail=g_all_tasks.prev;
    node->prev=tail;
    node->next=&g_all_tasks;
    WRITE_VIEW(changing,true);
    g_all_tasks.prev=node;
    rcu_assign_pointer(tail->next,node);
    g_staged=NULL;
    finish_change();
}

static bool removable(void)
{
    return g_task_registry_generation!=UINT64_MAX && g_registry_observation!=UINT64_MAX &&
        g_registry_stats.removals!=UINT64_MAX;
}

static void withdraw(task_t *task)
{
    task->registry_registered=0;
    --g_all_tasks_count;
    ++g_task_registry_generation;
    ++g_registry_observation;
    ++g_registry_stats.removals;
    finish_change();
}

task_registry_result_t task_registry_unpublish(
    const task_registry_guard_t *guard, task_t *task)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!task || g_staged!=task) return TASK_REGISTRY_INVALID;
    if (!removable()) return TASK_REGISTRY_OVERFLOW;
    WRITE_VIEW(changing,true);
    g_staged=NULL;
    withdraw(task);
    return TASK_REGISTRY_OK;
}

static bool counts_valid(const task_t *task)
{
    return task->registry_ref_acquires>=task->registry_ref_releases &&
        task->registry_ref_acquires-task->registry_ref_releases==task->registry_references;
}

bool task_registry_counts(task_t *task, uint32_t *refs, uint64_t *gets, uint64_t *puts)
{
    irq_flags_t flags=admission_enter(task);
    bool valid=counts_valid(task);
    if (valid) {
        *refs=task->registry_references;
        if (gets) *gets=task->registry_ref_acquires;
        if (puts) *puts=task->registry_ref_releases;
    }
    admission_leave(task,flags);
    return valid;
}

uint32_t task_registry_reference_count(const task_t *task)
{
    return __atomic_load_n(&task->registry_references,__ATOMIC_ACQUIRE);
}

static void release_pin(task_t *task)
{
    __atomic_sub_fetch(&task->registry_references,1,__ATOMIC_RELAXED);
    ++task->registry_ref_releases;
    event_add(&events()->released);
}

/* R excludes other splices. The object gate excludes late pin admission.
 * Keep node->next unchanged until reclamation, including at the tail. */
static task_registry_result_t close_member(task_t *task, bool owned)
{
    if (!task || !task->registry_registered || task->reap_claimed || !g_all_tasks_count)
        return TASK_REGISTRY_INVALID;
    if (!removable()) return TASK_REGISTRY_OVERFLOW;
    irq_flags_t flags=admission_enter(task);
    task_registry_result_t result=TASK_REGISTRY_OK;
    if (owned && !task->registry_references) result=TASK_REGISTRY_INVALID;
    else if (task->registry_references != (uint32_t)owned) result=TASK_REGISTRY_REFERENCED;
    else if (!counts_valid(task)) result=TASK_REGISTRY_INVALID;
    else {
        struct list_head *node=&task->registry_list;
        WRITE_VIEW(changing,true);
        task->reap_claimed=1;
        if (owned) release_pin(task);
        node->next->prev=node->prev;
        rcu_assign_pointer(node->prev->next,node->next);
        withdraw(task);
    }
    admission_leave(task,flags);
    return result;
}

task_registry_result_t task_registry_claim(
    const task_registry_guard_t *guard, task_t *task)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!task || find_locked(task->id)!=task) return TASK_REGISTRY_INVALID;
    return close_member(task,false);
}

task_registry_result_t task_registry_claim_reference(
    const task_registry_guard_t *guard, task_registry_reference_t *reference)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!reference || !reference->task || !reference->handle.id ||
        !reference->handle.lifecycle_generation) return TASK_REGISTRY_INVALID;
    task_t *task = find_locked(reference->handle.id);
    if (task != reference->task || !task ||
        task->lifecycle_generation != reference->handle.lifecycle_generation)
        return TASK_REGISTRY_STALE;
    task_registry_result_t result=close_member(task,true);
    if (result==TASK_REGISTRY_OK) *reference=(task_registry_reference_t){0};
    return result;
}

task_registry_result_t task_registry_references_locked(
    const task_registry_guard_t *guard, const task_t *task, uint32_t *out)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!task || !out || !task->registry_registered ||
        !task_registry_counts((task_t *)task,out,NULL,NULL)) return TASK_REGISTRY_INVALID;
    return TASK_REGISTRY_OK;
}

#define for_each_member(node) \
    for (struct list_head *(node)=rcu_dereference(g_all_tasks.next); \
         (node)!=&g_all_tasks; (node)=rcu_dereference((node)->next))

static task_t *lookup(task_id_t id)
{
    for_each_member(node) {
        task_t *task=list_entry(node,task_t,registry_list);
        if (task->id==id) return task;
    }
    return NULL;
}

static void end_read(void)
{
    if (!rcu_read_unlock()) kpanic("Registry read imbalance");
}

/* Lookup is still in RCU here. Gate acquisition and revalidation precede
 * any pin. No pointer or CPU lane is used after the final read unlock. */
static task_registry_result_t pin(task_t *task, task_handle_t handle, bool exact)
{
    if (!task) return TASK_REGISTRY_NOT_FOUND;
    irq_flags_t flags=admission_enter(task);
    registry_lane_t *lane=events();
    task_registry_result_t result=TASK_REGISTRY_OK;
    if (task->reap_claimed || !task->registry_registered || task->id!=handle.id)
        result=TASK_REGISTRY_NOT_FOUND;
    else if (exact && task->lifecycle_generation != handle.lifecycle_generation)
        result=TASK_REGISTRY_STALE;
    else if (task->registry_references==UINT32_MAX || task->registry_ref_acquires==UINT64_MAX ||
             EVENT(lane->acquired)==EVENT_LIMIT) {
        if (EVENT(lane->refused)<EVENT_LIMIT) event_add(&lane->refused);
        result=TASK_REGISTRY_OVERFLOW;
    } else if (!counts_valid(task)) result=TASK_REGISTRY_INVALID;
    else {
        __atomic_add_fetch(&task->registry_references,1,__ATOMIC_RELAXED);
        ++task->registry_ref_acquires;
        event_add(&lane->acquired);
    }
    admission_leave(task,flags);
    return result;
}

static task_registry_reference_t reference_to(task_t *task)
{
    return (task_registry_reference_t){task,{task->id,task->lifecycle_generation}};
}

static task_registry_result_t get(task_handle_t handle, bool exact,
                                 task_registry_reference_t *out)
{
    if (!out || !handle.id || (exact && !handle.lifecycle_generation) ||
        !rcu_read_lock()) return TASK_REGISTRY_INVALID;
    task_t *task=lookup(handle.id);
    irq_flags_t flags=irq_save();
    registry_lane_t *lane=events();
    task_registry_result_t result=TASK_REGISTRY_OVERFLOW;
    if (EVENT(lane->lookups)<EVENT_LIMIT) {
        event_add(&lane->lookups);
        result=pin(task,handle,exact);
        if (result==TASK_REGISTRY_NOT_FOUND) event_add(&lane->misses);
        if (result==TASK_REGISTRY_STALE) event_add(&lane->stale);
        if (result==TASK_REGISTRY_OK) *out=reference_to(task);
    }
    irq_restore(flags);
    end_read();
    return result;
}

task_registry_result_t task_registry_get(task_handle_t handle,
                                        task_registry_reference_t *out)
{
    return get(handle,true,out);
}

task_registry_result_t task_registry_get_id(task_id_t id,
                                           task_registry_reference_t *out)
{
    return get((task_handle_t){id,0},false,out);
}

task_registry_result_t task_registry_put(task_registry_reference_t *reference)
{
    if (!reference || !reference->task || !reference->handle.id ||
        !reference->handle.lifecycle_generation) return TASK_REGISTRY_INVALID;
    task_t *task=reference->task;
    irq_flags_t flags=admission_enter(task);
    task_registry_result_t result=TASK_REGISTRY_OK;
    if (task->id!=reference->handle.id ||
        task->lifecycle_generation!=reference->handle.lifecycle_generation)
        result=TASK_REGISTRY_STALE;
    else if (!task->registry_registered || task->reap_claimed ||
             !task->registry_references || !counts_valid(task))
        result=TASK_REGISTRY_INVALID;
    else {
        release_pin(task);
        *reference=(task_registry_reference_t){0};
    }
    admission_leave(task,flags);
    return result;
}

task_registry_result_t task_registry_put_locked(const task_registry_guard_t *guard,
                                                task_registry_reference_t *reference)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    return task_registry_put(reference);
}

task_registry_result_t task_registry_delivery_try(const task_registry_guard_t *guard,
    task_registry_reference_t *pin, task_registry_delivery_t *out)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    if (!pin || !pin->task || !out) return TASK_REGISTRY_INVALID;
    task_t *task=pin->task;
    bool busy=__atomic_test_and_set(&task->registry_busy,__ATOMIC_ACQUIRE);
    ADMISSION_OBSERVE(task,true,busy);
    if (busy) return TASK_REGISTRY_BUSY;
    if (task->id!=pin->handle.id || task->lifecycle_generation!=pin->handle.lifecycle_generation ||
        !task->registry_registered || task->reap_claimed ||
        !task->registry_references || !counts_valid(task)) {
        __atomic_clear(&task->registry_busy,__ATOMIC_RELEASE);
        return TASK_REGISTRY_INVALID;
    }
    *out=(task_registry_delivery_t){task,guard->lease};
    *pin=(task_registry_reference_t){0};
    return TASK_REGISTRY_OK;
}

void task_registry_delivery_put(const task_registry_guard_t *guard, task_registry_delivery_t *held)
{
    if (!guard_valid(guard) || !held || !held->task || held->lease!=guard->lease)
        kpanic("Registry delivery reservation lost");
    task_t *task=held->task;
    release_pin(task);
    *held=(task_registry_delivery_t){0};
    __atomic_clear(&task->registry_busy,__ATOMIC_RELEASE);
}

void task_registry_copy_name(task_t *task, char out[32])
{
    irq_flags_t flags=admission_enter(task);
    memcpy(out,task->name,sizeof(task->name));
    admission_leave(task,flags);
}

task_registry_result_t task_registry_identity(task_id_t id,
                                             task_identity_snapshot_t *out)
{
    if (!id || !out || !rcu_read_lock()) return TASK_REGISTRY_INVALID;
    task_t *task=lookup(id);
    task_registry_result_t result=TASK_REGISTRY_NOT_FOUND;
    if (task) {
        irq_flags_t flags=admission_enter(task);
        if (task->registry_registered && !task->reap_claimed) {
            task_identity_snapshot_t value={.handle={task->id,task->lifecycle_generation},
                                            .flags=task->flags};
            memcpy(value.name,task->name,sizeof(value.name));
            *out=value;
            result=TASK_REGISTRY_OK;
        }
        admission_leave(task,flags);
    }
    end_read();
    return result;
}

task_registry_result_t task_registry_rename(task_id_t id, const char *name)
{
    if (!id || !name || !name[0]) return TASK_REGISTRY_INVALID;
    char copy[32]={0};
    for (uint32_t i=0;i<sizeof(copy)-1 && name[i];i++) copy[i]=name[i];
    task_registry_guard_t guard;
    task_registry_result_t result=task_registry_enter(&guard);
    if (result!=TASK_REGISTRY_OK) return result;
    task_t *task=find_locked(id);
    if (!task || task->reap_claimed) result=TASK_REGISTRY_NOT_FOUND;
    else if (g_registry_observation==UINT64_MAX) result=TASK_REGISTRY_OVERFLOW;
    else {
        irq_flags_t flags=admission_enter(task);
        WRITE_VIEW(changing,true);
        memcpy(task->name, copy, sizeof(task->name));
        ++g_registry_observation;
        finish_change();
        admission_leave(task,flags);
    }
    task_registry_result_t release=task_registry_leave(&guard);
    return release==TASK_REGISTRY_OK ? result : release;
}

uint32_t task_registry_population(task_id_t *ceiling)
{
    if (!rcu_read_lock()) kpanic("Registry scan context");
    uint32_t count=0;
    *ceiling=0;
    for_each_member(node) {
        task_t *task=list_entry(node,task_t,registry_list);
        if (task->id>*ceiling) *ceiling=task->id;
        ++count;
    }
    end_read();
    return count;
}

bool task_registry_after(task_id_t *cursor, task_id_t ceiling, task_handle_t *out)
{
    if (!rcu_read_lock()) kpanic("Registry cursor context");
    task_handle_t next=TASK_HANDLE_INVALID;
    for_each_member(node) {
        task_t *task=list_entry(node,task_t,registry_list);
        if (task->id>*cursor && task->id<=ceiling && (!next.id || task->id<next.id))
            next=(task_handle_t){task->id,task->lifecycle_generation};
    }
    end_read();
    if (!next.id) return false;
    *cursor=next.id;
    *out=next;
    return true;
}

task_registry_result_t task_registry_validate(const task_registry_capture_t *capture)
{
    if (!capture || capture->count>REGISTRY_BOUND ||
        capture->count>(capture->offset<capture->total ? capture->total-capture->offset : 0))
        return TASK_REGISTRY_INVALID;
    return READ_VIEW(generation)==capture->generation && READ_VIEW(count)==capture->total &&
        !READ_VIEW(changing) && READ_VIEW(observation)==capture->observation ?
        TASK_REGISTRY_OK : TASK_REGISTRY_STALE;
}

task_registry_result_t task_registry_capture(task_registry_reference_t *references,
    uint32_t capacity, uint32_t offset, task_registry_capture_t *out)
{
    if (!out || (capacity && !references) || !rcu_read_lock()) return TASK_REGISTRY_INVALID;
    registry_lane_t *lane=events();
    if (__atomic_test_and_set(&lane->capturing,__ATOMIC_ACQUIRE)) {
        end_read();
        return TASK_REGISTRY_BUSY;
    }
    task_registry_capture_t page={.offset=offset};
    page.observation=READ_VIEW(observation);
    task_registry_result_t result=READ_VIEW(changing) ? TASK_REGISTRY_STALE : TASK_REGISTRY_OK;
    page.generation=READ_VIEW(generation);
    page.total=READ_VIEW(count);
    page.count=offset<page.total ? page.total-offset : 0;
    if (page.count>capacity) page.count=capacity;
    if (page.count>REGISTRY_BOUND) result=TASK_REGISTRY_CAPACITY;
    uint32_t index=0,held=0;
    if (result==TASK_REGISTRY_OK && page.count) {
        for_each_member(node) {
            if (index++<offset) continue;
            task_t *task=list_entry(node,task_t,registry_list);
            result=pin(task,(task_handle_t){task->id,task->lifecycle_generation},true);
            if (result==TASK_REGISTRY_NOT_FOUND) result=TASK_REGISTRY_STALE;
            if (result!=TASK_REGISTRY_OK) break;
            lane->page[held++]=task;
            if (held==page.count) break;
        }
    }
    if (result==TASK_REGISTRY_OK)
        result=held==page.count ? task_registry_validate(&page) : TASK_REGISTRY_STALE;
    for (uint32_t i=0;i<held;i++) {
        task_registry_reference_t ref=reference_to(lane->page[i]);
        lane->page[i]=NULL;
        if (result==TASK_REGISTRY_OK) references[i]=ref;
        else if (task_registry_put(&ref)!=TASK_REGISTRY_OK) kpanic("Registry capture unwind");
    }
    if (result==TASK_REGISTRY_OK) *out=page;
    __atomic_clear(&lane->capturing,__ATOMIC_RELEASE);
    end_read();
    return result;
}

task_registry_result_t task_registry_capture_locked(const task_registry_guard_t *guard,
    task_registry_reference_t *references, uint32_t capacity, uint32_t offset,
    task_registry_capture_t *out)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    return task_registry_capture(references,capacity,offset,out);
}

task_registry_result_t task_registry_capture_validate(const task_registry_guard_t *guard,
    const task_registry_capture_t *capture)
{
    if (!guard_valid(guard)) return TASK_REGISTRY_NOT_HELD;
    return task_registry_validate(capture);
}

task_registry_result_t task_registry_stats(task_registry_stats_t *out)
{
    if (!out) return TASK_REGISTRY_INVALID;
    task_registry_guard_t guard;
    task_registry_result_t result=task_registry_enter(&guard);
    if (result!=TASK_REGISTRY_OK) return result;
    result=task_registry_stats_locked(&guard,out);
    task_registry_result_t release=task_registry_leave(&guard);
    return release==TASK_REGISTRY_OK ? result : release;
}
