#include "lock_graph.h"
#include "lock_classes.h"

static void enter(lock_graph_t *g)
{
    while (__atomic_exchange_n(&g->gate, 1u, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&g->gate, __ATOMIC_RELAXED))
            __asm__ volatile("pause" ::: "memory");
}

static void leave(lock_graph_t *g)
{
    __atomic_store_n(&g->gate, 0u, __ATOMIC_RELEASE);
}

static lock_error_t fail(lock_graph_t *g, lock_error_t error,
                         const lock_context_t *c, uint32_t from, uint32_t to,
                         uintptr_t address, uint64_t generation, uintptr_t origin)
{
    if (!g->failure.error) {
        g->failure.from = from;
        g->failure.to = to;
        g->failure.address = address;
        g->failure.generation = generation;
        g->failure.origin = origin;
        g->failure.sequence = g->sequence;
        if (c) {
            g->failure.context = *c;
            g->failure.cpu = c->cpu;
            if (c->cpu < LOCK_GRAPH_CONTEXTS) {
                g->failure.held_count = g->count[c->cpu];
                for (uint32_t i = 0; i < g->count[c->cpu]; ++i)
                    g->failure.held[i] = (*lock_graph_held(g,c->cpu,i));
            }
        }
        __atomic_store_n(&g->failure.error, error, __ATOMIC_RELEASE);
    }
    return g->failure.error;
}

static bool context_valid(const lock_context_t *c)
{
    return c && c->cpu < LOCK_GRAPH_CONTEXTS && c->depth < 17u &&
        c->irq == (c->depth != 0) && (!c->irq || c->interrupt != 0);
}

static bool same_context(const lock_context_t *a, const lock_context_t *b)
{
    return a->cpu == b->cpu && a->apic == b->apic && a->task == b->task &&
        a->lifecycle == b->lifecycle && a->irq == b->irq &&
        a->depth == b->depth && a->vector == b->vector && a->interrupt == b->interrupt;
}

static uint32_t instance_hash(uintptr_t address)
{
    return (uint32_t)((address >> 3) ^ (address >> 17));
}

static uint32_t find_instance(lock_graph_t *g, uintptr_t address, bool empty)
{
    uint32_t first = LOCK_GRAPH_INSTANCES;
    uint32_t hash = instance_hash(address);
    for (uint32_t n = 0; n < LOCK_GRAPH_INSTANCES; ++n) {
        uint32_t i = (hash + n) % LOCK_GRAPH_INSTANCES;
        lock_instance_t *p = &g->instances[i];
        if (p->address == address) return i;
        if ((p->retired || !p->address) && first == LOCK_GRAPH_INSTANCES) first = i;
        if (!p->address) break;
    }
    return empty ? first : LOCK_GRAPH_INSTANCES;
}

static bool live(lock_graph_t *g, uint32_t index, uint64_t generation)
{
    return index < LOCK_GRAPH_INSTANCES && !g->instances[index].retired &&
        g->instances[index].generation == generation;
}

static bool instance_precedes(const lock_instance_t *a, const lock_instance_t *b)
{
    if (a->class_id == LOCK_CLASS_RUNQUEUE)
        return a->order_id && b->order_id && a->order_id < b->order_id;
    if (a->class_id != LOCK_CLASS_TASK_STATE) return a->address < b->address;
    return a->order_id && b->order_id && a->order_lifecycle && b->order_lifecycle &&
        (a->order_id < b->order_id || (a->order_id == b->order_id &&
                                     a->order_lifecycle < b->order_lifecycle));
}

static bool increment(uint64_t *v)
{
    if (*v == UINT64_MAX) return false;
    ++*v;
    return true;
}

static bool irq_compatible(lock_graph_t *g)
{
    if (g->irq_classes & g->enabled_classes) return false;
    for (uint32_t a = 0; a < LOCK_GRAPH_CLASSES; ++a)
        if ((g->irq_classes & (UINT64_C(1) << a)) &&
            (g->reachable[a] & g->enabled_classes)) return false;
    return true;
}

static lock_error_t usage(lock_graph_t *g, uint32_t cls, const lock_context_t *c, bool blocking,
                          uintptr_t address, uint64_t generation, uintptr_t origin)
{
    uint64_t bit = UINT64_C(1) << cls;
    bool change = (c->irq && blocking && !(g->irq_classes & bit)) ||
                  (c->enabled && !(g->enabled_classes & bit));
    if (c->irq && blocking) g->irq_classes |= bit;
    if (c->enabled) g->enabled_classes |= bit;
    if (change && !irq_compatible(g))
        return fail(g, LOCK_IRQ_CONFLICT, c, cls, cls, address, generation, origin);
    return LOCK_OK;
}

static lock_error_t edge(lock_graph_t *g, uint32_t from, uint32_t to,
                         const lock_context_t *c, uintptr_t address, uint64_t generation, uintptr_t origin)
{
    uint64_t a = UINT64_C(1) << from, b = UINT64_C(1) << to;
    if (g->edges[from] & b) return LOCK_OK;
    if (from == to || (g->reachable[to] & a))
        return fail(g, LOCK_CYCLE, c, from, to, address, generation, origin);
    /* All ancestors gain all descendants in this one serialized publication. */
    uint64_t descendants = g->reachable[to] | b;
    for (uint32_t n = 0; n < LOCK_GRAPH_CLASSES; ++n)
        if (n == from || (g->reachable[n] & a)) g->reachable[n] |= descendants;
    g->edges[from] |= b;
    if (!irq_compatible(g)) return fail(g, LOCK_IRQ_CONFLICT, c, from, to, address, generation, origin);
    return LOCK_OK;
}

lock_error_t lock_graph_class(lock_graph_t *g, uint32_t cls)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && cls >= LOCK_GRAPH_CLASSES) e = fail(g, LOCK_CLASS_CAPACITY, 0, 0, cls, 0, 0, 0);
    if (!e) g->classes |= UINT64_C(1) << cls;
    leave(g);
    return e;
}

lock_error_t lock_graph_register_context(lock_graph_t *g, uintptr_t address,
                                 uint32_t cls, uint64_t *generation,
                                 const lock_context_t *context, uintptr_t origin)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && (!address || !generation || cls >= LOCK_GRAPH_CLASSES ||
               !(g->classes & (UINT64_C(1) << cls))))
        e = fail(g, LOCK_BAD_CLASS, context, 0, cls, address, 0, origin);
    uint32_t index = find_instance(g, address, true);
    if (!e && index == LOCK_GRAPH_INSTANCES)
        e = fail(g, LOCK_INSTANCE_CAPACITY, context, 0, cls, address, 0, origin);
    if (!e) {
        lock_instance_t *p = &g->instances[index];
        if (p->pending || p->owned) e = fail(g, LOCK_LIVE_INSTANCE, context, 0, cls, address, p->generation, origin);
        else if (!increment(&g->generation)) e = fail(g, LOCK_COUNTER_OVERFLOW, context, 0, cls, address, 0, origin);
        else {
            *p = (lock_instance_t){.address = address, .class_id = cls, .generation = g->generation};
            *generation = p->generation;
        }
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_register(lock_graph_t *g, uintptr_t address,
                                 uint32_t cls, uint64_t *generation)
{
    return lock_graph_register_context(g, address, cls, generation, 0, 0);
}

lock_error_t lock_graph_retire(lock_graph_t *g, uintptr_t address, uint64_t generation)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t i = find_instance(g, address, false);
    if (!e && !live(g, i, generation)) e = fail(g, LOCK_STALE, 0, 0, 0, address, generation, 0);
    if (!e && (g->instances[i].owned || g->instances[i].pending))
        e = fail(g, LOCK_LIVE_INSTANCE, 0, 0, 0, address, generation, 0);
    if (!e) g->instances[i].retired = true;
    leave(g);
    return e;
}

lock_error_t lock_graph_task_identity(lock_graph_t *g, uintptr_t address,
    uint64_t generation, uint64_t task, uint64_t lifecycle)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t index = find_instance(g, address, false);
    if (!e && (!task || !lifecycle || !live(g, index, generation) ||
               g->instances[index].class_id != LOCK_CLASS_TASK_STATE))
        e = fail(g, LOCK_STALE, 0, 0, LOCK_CLASS_TASK_STATE, address, generation, 0);
    if (!e && (g->instances[index].pending || g->instances[index].owned ||
               g->instances[index].order_id || g->instances[index].order_lifecycle))
        e = fail(g, LOCK_LIVE_INSTANCE, 0, 0, LOCK_CLASS_TASK_STATE, address, generation, 0);
    for (uint32_t i = 0; !e && i < LOCK_GRAPH_INSTANCES; ++i) {
        const lock_instance_t *p = &g->instances[i];
        if (!p->retired && p->class_id == LOCK_CLASS_TASK_STATE &&
            p->order_id == task && p->order_lifecycle == lifecycle)
            e = fail(g, LOCK_INSTANCE_ORDER, 0, LOCK_CLASS_TASK_STATE,
                     LOCK_CLASS_TASK_STATE, address, generation, 0);
    }
    if (!e) {
        g->instances[index].order_id = task;
        g->instances[index].order_lifecycle = lifecycle;
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_runqueue_identity(lock_graph_t *g, uintptr_t address,
    uint64_t generation, uint32_t slot)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t index = find_instance(g, address, false);
    if (!e && (slot >= HOBBYOS_MAX_CPUS || !live(g, index, generation) ||
               g->instances[index].class_id != LOCK_CLASS_RUNQUEUE))
        e = fail(g, LOCK_STALE, 0, 0, LOCK_CLASS_RUNQUEUE, address, generation, 0);
    if (!e && (g->instances[index].pending || g->instances[index].owned ||
               g->instances[index].order_id || g->instances[index].order_lifecycle))
        e = fail(g, LOCK_LIVE_INSTANCE, 0, 0, LOCK_CLASS_RUNQUEUE, address, generation, 0);
    for (uint32_t i = 0; !e && i < LOCK_GRAPH_INSTANCES; ++i) {
        const lock_instance_t *p = &g->instances[i];
        if (!p->retired && p->class_id == LOCK_CLASS_RUNQUEUE &&
            p->order_id == (uint64_t)slot + 1u)
            e = fail(g, LOCK_INSTANCE_ORDER, 0, LOCK_CLASS_RUNQUEUE,
                     LOCK_CLASS_RUNQUEUE, address, generation, 0);
    }
    if (!e) g->instances[index].order_id = (uint64_t)slot + 1u;
    leave(g);
    return e;
}

lock_error_t lock_graph_ensure(lock_graph_t *g, uintptr_t address, uint32_t cls, uint64_t *generation)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t i = find_instance(g,address,true);
    if (!e && (!address || !generation || cls >= LOCK_GRAPH_CLASSES ||
               !(g->classes & (UINT64_C(1) << cls))))
        e = fail(g,LOCK_BAD_CLASS,0,0,cls,address,0,0);
    if (!e && i == LOCK_GRAPH_INSTANCES) e = fail(g,LOCK_INSTANCE_CAPACITY,0,0,cls,address,0,0);
    if (!e) {
        lock_instance_t *p = &g->instances[i];
        if (p->address == address && !p->retired) {
            if (p->class_id != cls) e = fail(g,LOCK_STALE,0,0,cls,address,p->generation,0);
        } else if (!increment(&g->generation)) e = fail(g,LOCK_COUNTER_OVERFLOW,0,0,cls,address,0,0);
        else *p = (lock_instance_t){.address=address,.class_id=cls,.generation=g->generation};
        if (!e) *generation=p->generation;
    }
    leave(g);
    return e;
}

/* Short heap frees usually contain no locks. Every address in an aligned
 * eight-byte group has the same probe sequence. Retirement leaves the key
 * in place, so only a never-used bucket ends a search. Keep the gate held
 * and fall back to both original passes on a hit or exhausted probe budget. */
static bool range_has_no_instances(const lock_graph_t *g, uintptr_t first, uintptr_t end)
{
    if (!first || end - first > 1024) return false;
    unsigned budget = 256;
    for (uintptr_t group = first >> 3; group <= (end - 1) >> 3; ++group) {
        uint32_t hash = instance_hash(group << 3);
        for (uint32_t n = 0; ; ++n) {
            if (!budget) return false;
            --budget;
            uintptr_t key = g->instances[(hash + n) % LOCK_GRAPH_INSTANCES].address;
            if (!key) break;
            if (key >= first && key < end) return false;
        }
    }
    return true;
}

lock_error_t lock_graph_retire_range(lock_graph_t *g, uintptr_t address, size_t bytes)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && (!bytes || bytes > UINTPTR_MAX - address))
        e = fail(g, LOCK_STALE, 0, 0, 0, address, 0, 0);
    if (!e && range_has_no_instances(g, address, address + bytes)) {
        leave(g);
        return LOCK_OK;
    }
    for (uint32_t i = 0; !e && i < LOCK_GRAPH_INSTANCES; ++i) {
        lock_instance_t *p = &g->instances[i];
        if (!p->retired && p->address >= address && p->address < address + bytes &&
            (p->pending || p->owned)) e = fail(g, LOCK_LIVE_INSTANCE, 0, 0, p->class_id, p->address, p->generation, 0);
    }
    for (uint32_t i = 0; !e && i < LOCK_GRAPH_INSTANCES; ++i) {
        lock_instance_t *p = &g->instances[i];
        if (p->address >= address && p->address < address + bytes) p->retired = true;
    }
    leave(g);
    return e;
}

static bool try_queue_matches(const lock_task_try_window_t *window,
    const lock_instance_t *queue)
{
    if (!window->active) return false;
    if (!window->per_cpu)
        return queue->class_id == LOCK_CLASS_SCHEDULER &&
            queue->address == window->scheduler &&
            queue->generation == window->scheduler_generation;
    for (uint32_t i = 0; i < window->queue_count; ++i)
        if (queue->class_id == LOCK_CLASS_RUNQUEUE &&
            queue->address == window->queues[i].address &&
            queue->generation == window->queues[i].generation &&
            queue->order_id == (uint64_t)window->queues[i].slot + 1u) return true;
    return false;
}

lock_error_t lock_graph_begin(lock_graph_t *g, uintptr_t address, uint64_t generation, uint32_t expected_class,
    const lock_context_t *c, uintptr_t origin, bool try_only, lock_attempt_t *out)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t index = find_instance(g, address, false);
    if (!e && (!context_valid(c) || !out)) e = fail(g, LOCK_BAD_CONTEXT, c, 0, 0, address, generation, origin);
    if (!e && (!live(g, index, generation) || g->instances[index].class_id != expected_class))
        e = fail(g, LOCK_STALE, c, 0, expected_class, address, generation, origin);
    if (!e && expected_class == LOCK_CLASS_TASK_STATE &&
        (!g->instances[index].order_id || !g->instances[index].order_lifecycle))
        e = fail(g, LOCK_STALE, c, 0, expected_class, address, generation, origin);
    if (!e && expected_class == LOCK_CLASS_RUNQUEUE &&
        (!g->instances[index].order_id ||
         g->instances[index].order_id > HOBBYOS_MAX_CPUS))
        e = fail(g, LOCK_STALE, c, 0, expected_class, address, generation, origin);
    if (!e && g->count[c->cpu] >= LOCK_GRAPH_DEPTH) {
        /* The cut reads time before releasing its queues. The 32-bit HPET
         * extension takes a blocking lock. A clock anomaly can instead try
         * the event ring. Both go through normal dependency and owner checks.
         * Requiring only queues below the leaf prevents further nesting. */
        bool clock_leaf = !c->irq && c->cpu < HOBBYOS_MAX_CPUS &&
            (try_only ? expected_class == LOCK_CLASS_CLOCK_EVENT :
                        expected_class == LOCK_CLASS_HPET);
        bool queue = !try_only && expected_class == LOCK_CLASS_RUNQUEUE &&
            g->count[c->cpu] < HOBBYOS_MAX_CPUS;
        bool marker = (queue || clock_leaf) && !c->enabled &&
            g->count[c->cpu] < LOCK_GRAPH_MARKER_DEPTH &&
            (!g->marker_owner || g->marker_owner == c->cpu+1);
        for (uint32_t n=0; marker && n<g->count[c->cpu]; ++n) {
            const lock_held_t *h=lock_graph_held(g,c->cpu,n);
            marker=h->state==LOCK_HELD && same_context(&h->context,c) &&
                (!clock_leaf || (!h->try_only && !h->context.enabled)) &&
                g->instances[h->instance].class_id==LOCK_CLASS_RUNQUEUE;
        }
        if (!marker) e=fail(g,LOCK_DEPTH_CAPACITY,c,0,0,address,generation,origin);
        else g->marker_owner=c->cpu+1;
    }
    if (!e) {
        lock_instance_t *p = &g->instances[index];
        lock_task_try_window_t *window = &g->task_try[c->cpu];
        if (window->active && (!try_only || p->class_id != LOCK_CLASS_TASK_STATE ||
            !same_context(&window->context, c) ||
            !((address == window->first && generation == window->first_generation) ||
              (address == window->second && generation == window->second_generation))))
            e = fail(g, LOCK_BAD_TRANSFER, c, 0, p->class_id, address, generation, origin);
        if (!e && !try_only) e = usage(g, p->class_id, c, true, address, generation, origin);
        for (uint32_t n = 0; !e && n < g->count[c->cpu]; ++n) {
            lock_held_t *h = lock_graph_held(g,c->cpu,n);
            lock_instance_t *old = &g->instances[h->instance];
            if (!try_only && old->address == address)
                e = fail(g, LOCK_RECURSIVE, c, old->class_id, p->class_id, address, generation, origin);
            if (!e && p->class_id == LOCK_CLASS_TASK_STATE &&
                same_context(&h->context, c) && h->state == LOCK_HELD &&
                (old->class_id == LOCK_CLASS_TASK_REGISTRY ||
                 ((old->class_id == LOCK_CLASS_RUNQUEUE ||
                   old->class_id == LOCK_CLASS_SCHEDULER) &&
                  (!try_only || !try_queue_matches(window, old)))))
                e = fail(g, LOCK_CYCLE, c, old->class_id, p->class_id,
                         address, generation, origin);
            if (!e && p->class_id == LOCK_CLASS_RUNQUEUE &&
                same_context(&h->context, c) && h->state == LOCK_HELD &&
                (old->class_id == LOCK_CLASS_TASK_REGISTRY ||
                 old->class_id == LOCK_CLASS_SCHEDULER))
                e = fail(g, LOCK_CYCLE, c, old->class_id, p->class_id,
                         address, generation, origin);
            if (e) break;
            if (try_only && h->state == LOCK_HELD && same_context(&h->context, c) &&
                old->class_id == p->class_id && old->address != p->address &&
                (p->class_id == LOCK_CLASS_RUNQUEUE ||
                 (p->class_id == LOCK_CLASS_TASK_STATE && window->active)) &&
                !instance_precedes(old, p))
                e = fail(g, LOCK_INSTANCE_ORDER, c, old->class_id, p->class_id,
                         address, generation, origin);
            if (e) break;
            if (try_only || h->state != LOCK_HELD || !same_context(&h->context, c)) continue;
            if (old->class_id == p->class_id) {
                if (!instance_precedes(old, p))
                    e = fail(g, LOCK_INSTANCE_ORDER, c, old->class_id, p->class_id, address, generation, origin);
            } else e = edge(g, old->class_id, p->class_id, c, address, generation, origin);
        }
        if (!e && (!increment(&g->sequence) || !increment(&g->statistics[p->class_id].attempts)))
            e = fail(g, LOCK_COUNTER_OVERFLOW, c, 0, p->class_id, address, generation, origin);
        if (!e) {
            ++p->pending;
            (*lock_graph_held(g,c->cpu,g->count[c->cpu]++)) = (lock_held_t){
                .sequence = g->sequence, .generation = generation, .origin = origin,
                .context = *c, .instance = index, .state = LOCK_ATTEMPT, .try_only = try_only};
            *out = (lock_attempt_t){.token = g->sequence, .cpu = c->cpu};
        }
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_task_try_begin(lock_graph_t *g, uintptr_t scheduler,
    uintptr_t first, uintptr_t second, const lock_context_t *c)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t a = find_instance(g, first, false);
    uint32_t b = find_instance(g, second, false);
    bool valid = context_valid(c) && !c->irq && !c->enabled &&
        g->count[c->cpu] == 1u && !g->task_try[c->cpu].active &&
        a < LOCK_GRAPH_INSTANCES && b < LOCK_GRAPH_INSTANCES;
    if (valid) {
        const lock_held_t *held = lock_graph_held(g,c->cpu,0);
        const lock_instance_t *queue = &g->instances[held->instance];
        const lock_instance_t *x = &g->instances[a], *y = &g->instances[b];
        valid = held->state == LOCK_HELD && same_context(&held->context, c) &&
            queue->address == scheduler && queue->class_id == LOCK_CLASS_SCHEDULER &&
            live(g, held->instance, held->generation) && queue->owned == 1u &&
            !x->retired && !y->retired && x->class_id == LOCK_CLASS_TASK_STATE &&
            y->class_id == LOCK_CLASS_TASK_STATE && x->order_id && y->order_id &&
            x->order_lifecycle && y->order_lifecycle &&
            ((c->task == x->order_id && c->lifecycle == x->order_lifecycle) ||
             (c->task == y->order_id && c->lifecycle == y->order_lifecycle));
        if (valid && !e) g->task_try[c->cpu] = (lock_task_try_window_t){
            .scheduler=scheduler, .first=first, .second=second,
            .scheduler_generation=queue->generation,
            .first_generation=x->generation, .second_generation=y->generation,
            .context=*c, .active=true};
    }
    if (!e && !valid) e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, scheduler, 0, 0);
    leave(g);
    return e;
}

lock_error_t lock_graph_task_try_end(lock_graph_t *g, uintptr_t scheduler,
    const lock_context_t *c)
{
    enter(g);
    lock_error_t e = g->failure.error;
    bool valid = context_valid(c) && !c->irq && !c->enabled;
    if (valid) {
        const lock_task_try_window_t *window = &g->task_try[c->cpu];
        uint32_t count = g->count[c->cpu], seen = 0;
        valid = window->active && !window->per_cpu && window->scheduler == scheduler &&
            same_context(&window->context, c) &&
            (count == 1u || count == (window->first == window->second ? 2u : 3u));
        for (uint32_t i = 0; valid && i < count; ++i) {
            const lock_held_t *h = lock_graph_held(g,c->cpu,i);
            const lock_instance_t *p = &g->instances[h->instance];
            uint32_t bit = 0;
            if (p->address == scheduler && p->generation == window->scheduler_generation)
                bit = 1u;
            else if (p->address == window->first && p->generation == window->first_generation)
                bit = 2u;
            else if (p->address == window->second && p->generation == window->second_generation)
                bit = 4u;
            valid = bit && !(seen & bit) && h->state == LOCK_HELD &&
                same_context(&h->context, c) && live(g, h->instance, h->generation) &&
                p->owned == 1u;
            seen |= bit;
        }
        valid = valid && (count == 1u ? seen == 1u :
                         seen == (window->first == window->second ? 3u : 7u));
        if (!e && valid) g->task_try[c->cpu] = (lock_task_try_window_t){0};
    }
    if (!e && !valid) e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, scheduler, 0, 0);
    leave(g);
    return e;
}

lock_error_t lock_graph_runqueue_try_begin(lock_graph_t *g,
    const lock_runqueue_identity_t *queues, uint32_t count,
    uintptr_t first, uintptr_t second, const lock_context_t *c)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t a = find_instance(g, first, false), b = find_instance(g, second, false);
    bool valid = context_valid(c) && !c->irq && !c->enabled && queues &&
        count && count <= 2u && g->count[c->cpu] == count &&
        !g->task_try[c->cpu].active && a < LOCK_GRAPH_INSTANCES &&
        b < LOCK_GRAPH_INSTANCES;
    uintptr_t local = 0;
    uint32_t seen = 0;
    if (valid) {
        const lock_instance_t *x = &g->instances[a], *y = &g->instances[b];
        valid = !x->retired && !y->retired && x->class_id == LOCK_CLASS_TASK_STATE &&
            y->class_id == LOCK_CLASS_TASK_STATE && x->order_id && y->order_id &&
            x->order_lifecycle && y->order_lifecycle &&
            ((c->task == x->order_id && c->lifecycle == x->order_lifecycle) ||
             (c->task == y->order_id && c->lifecycle == y->order_lifecycle));
        for (uint32_t i = 0; valid && i < count; ++i) {
            valid = queues[i].address && queues[i].generation &&
                queues[i].slot < HOBBYOS_MAX_CPUS &&
                (!i || queues[i-1].slot < queues[i].slot);
            if (queues[i].slot == c->cpu) local = queues[i].address;
        }
        valid = valid && local;
        for (uint32_t i = 0; valid && i < count; ++i) {
            const lock_held_t *h = lock_graph_held(g,c->cpu,i);
            const lock_instance_t *p = &g->instances[h->instance];
            uint32_t bit = 0;
            for (uint32_t j = 0; j < count; ++j)
                if (p->address == queues[j].address &&
                    h->generation == queues[j].generation &&
                    p->order_id == (uint64_t)queues[j].slot + 1u) bit = 1u << j;
            valid = bit && !(seen & bit) && p->class_id == LOCK_CLASS_RUNQUEUE &&
                h->state == LOCK_HELD && same_context(&h->context, c) &&
                live(g, h->instance, h->generation) && p->owned == 1u;
            seen |= bit;
        }
        valid = valid && seen == (1u << count) - 1u;
        if (!e && valid) {
            lock_task_try_window_t window = {.scheduler=local, .first=first,
                .second=second, .first_generation=x->generation,
                .second_generation=y->generation, .queue_count=count,
                .context=*c, .active=true, .per_cpu=true};
            for (uint32_t i = 0; i < count; ++i) window.queues[i] = queues[i];
            g->task_try[c->cpu] = window;
        }
    }
    if (!e && !valid) e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, local, 0, 0);
    leave(g);
    return e;
}

lock_error_t lock_graph_runqueue_try_end(lock_graph_t *g, uintptr_t local,
    const lock_context_t *c)
{
    enter(g);
    lock_error_t e = g->failure.error;
    bool valid = context_valid(c) && !c->irq && !c->enabled;
    if (valid) {
        const lock_task_try_window_t *w = &g->task_try[c->cpu];
        uint32_t count = g->count[c->cpu], tasks = w->first == w->second ? 1u : 2u;
        uint32_t seen = 0, queue_mask = w->queue_count <= 2u ?
            (1u << w->queue_count) - 1u : 0u;
        valid = w->active && w->per_cpu && w->scheduler == local &&
            w->queue_count && w->queue_count <= 2u && same_context(&w->context, c) &&
            (count == w->queue_count || count == w->queue_count + tasks);
        for (uint32_t i = 0; valid && i < count; ++i) {
            const lock_held_t *h = lock_graph_held(g,c->cpu,i);
            const lock_instance_t *p = &g->instances[h->instance];
            uint32_t bit = 0;
            for (uint32_t j = 0; j < w->queue_count; ++j)
                if (p->address == w->queues[j].address &&
                    p->generation == w->queues[j].generation &&
                    p->class_id == LOCK_CLASS_RUNQUEUE &&
                    p->order_id == (uint64_t)w->queues[j].slot + 1u) bit = 1u << j;
            if (p->class_id == LOCK_CLASS_TASK_STATE) {
                if (p->address == w->first && p->generation == w->first_generation) bit = 4u;
                else if (p->address == w->second && p->generation == w->second_generation) bit = 8u;
            }
            valid = bit && !(seen & bit) && h->state == LOCK_HELD &&
                same_context(&h->context, c) && live(g, h->instance, h->generation) &&
                p->owned == 1u;
            seen |= bit;
        }
        valid = valid && seen == (count == w->queue_count ? queue_mask :
                                 queue_mask | (tasks == 1u ? 4u : 12u));
        if (!e && valid) g->task_try[c->cpu] = (lock_task_try_window_t){0};
    }
    if (!e && !valid) e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, local, 0, 0);
    leave(g);
    return e;
}

static void remove_entry(lock_graph_t *g, uint32_t cpu, uint32_t index)
{
    for (uint32_t n = index + 1; n < g->count[cpu]; ++n)
        (*lock_graph_held(g,cpu,n-1)) = (*lock_graph_held(g,cpu,n));
    --g->count[cpu];
    if (g->count[cpu] == LOCK_GRAPH_DEPTH && g->marker_owner==cpu+1)
        g->marker_owner=0;
}

static bool duration(lock_stamp_t a, lock_stamp_t b, uint64_t *value)
{
    if (a.collection != b.collection || !a.collection ||
        a.cpu != b.cpu || a.epoch != b.epoch || a.source != b.source ||
        !a.source || !a.epoch || b.ns < a.ns) return false;
    *value = b.ns - a.ns;
    return true;
}

static bool sample(lock_statistics_t *s, lock_stamp_t a, lock_stamp_t b, uint32_t cpu, bool hold)
{
    uint64_t value;
    if (!a.valid || !b.valid) return increment(hold ? &s->hold_unavailable : &s->wait_unavailable);
    if (a.cpu != cpu || !duration(a, b, &value)) return increment(hold ? &s->hold_invalid : &s->wait_invalid);
    if (!hold && value > UINT64_MAX - s->wait_total) return false;
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    if (hold && value > UINT64_MAX - s->hold_total) return false;
#endif
    if (!increment(hold ? &s->hold_valid : &s->wait_valid)) return false;
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_MEASURE)
    if (hold) s->hold_total += value;
    if (a.collection > s->collection) {
        s->collection = a.collection;
        s->recent_wait_max = s->recent_hold_max = 0;
    }
    if (a.collection == s->collection) {
        uint64_t *peak = hold ? &s->recent_hold_max : &s->recent_wait_max;
        if (value > *peak) *peak = value;
    }
#endif
    if (hold) { if (value > s->hold_max) s->hold_max = value; }
    else { s->wait_total += value; if (value > s->wait_max) s->wait_max = value; }
    return true;
}

lock_error_t lock_graph_acquired(lock_graph_t *g, lock_attempt_t attempt,
    const lock_context_t *c, bool success, bool contended, lock_stamp_t before, lock_stamp_t after)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t n = LOCK_GRAPH_MARKER_DEPTH;
    if (context_valid(c) && c->cpu == attempt.cpu)
        for (uint32_t i = 0; i < g->count[c->cpu]; ++i)
            if (lock_graph_held(g,c->cpu,i)->sequence == attempt.token) { n = i; break; }
    if (!e && n == LOCK_GRAPH_MARKER_DEPTH) e = fail(g, LOCK_BAD_CONTEXT, c, 0, 0, 0, 0, 0);
    if (!e) {
        lock_held_t *h = lock_graph_held(g,c->cpu,n);
        lock_instance_t *p = &g->instances[h->instance];
        lock_statistics_t *s = &g->statistics[p->class_id];
        if (h->state != LOCK_ATTEMPT || !same_context(&h->context, c) ||
            !live(g, h->instance, h->generation) || !p->pending ||
            (!success && !h->try_only) || (contended && h->try_only))
            e = fail(g, LOCK_BAD_CONTEXT, c, 0, p->class_id, p->address, h->generation, h->origin);
        else if (!success) {
            if (!increment(&s->try_failed)) e = fail(g, LOCK_COUNTER_OVERFLOW, c, 0, p->class_id, p->address, h->generation, h->origin);
            else { --p->pending; remove_entry(g, c->cpu, n); }
        } else if (p->owned) e = fail(g, LOCK_RECURSIVE, c, 0, p->class_id, p->address, h->generation, h->origin);
        else {
            /* A failed nonblocking try never owns a lock. A successful try must
             * still respect the declared order of simultaneous same-class
             * instances; no blocking graph edge is inferred from that try. */
            for (uint32_t j = 0; h->try_only && !e && j < g->count[c->cpu]; ++j) {
                lock_held_t *other = lock_graph_held(g,c->cpu,j);
                lock_instance_t *old = &g->instances[other->instance];
                if (other->state == LOCK_HELD && same_context(&other->context, c) &&
                    old->class_id == p->class_id && !instance_precedes(old, p))
                    e = fail(g, LOCK_INSTANCE_ORDER, c, old->class_id, p->class_id,
                             p->address, h->generation, h->origin);
            }
            if (!e) e = usage(g, p->class_id, c, !h->try_only, p->address, h->generation, h->origin);
        }
        if (!e && success) {
        if (!increment(&s->acquired) || (contended && !increment(&s->contended)) ||
                 !sample(s, before, after, c->cpu, false))
            e = fail(g, LOCK_COUNTER_OVERFLOW, c, 0, p->class_id, p->address, h->generation, h->origin);
        else { --p->pending; p->owned = 1; h->state = LOCK_HELD; h->acquired = after; }
        }
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_release_prepare(lock_graph_t *g, uintptr_t address,
    uint64_t generation, const lock_context_t *c, uint32_t *entry)
{
    enter(g);
    lock_error_t e = g->failure.error;
    uint32_t index = find_instance(g, address, false), n = LOCK_GRAPH_MARKER_DEPTH;
    /* An interrupted nonblocking attempt and its IRQ's successful try may
     * refer to the same instance. Select the actual releasing context before
     * checking ownership; a pending outer attempt must remain untouched. */
    if (context_valid(c)) for (uint32_t i = 0; i < g->count[c->cpu]; ++i)
        if (lock_graph_held(g,c->cpu,i)->instance == index && lock_graph_held(g,c->cpu,i)->generation == generation &&
            same_context(&lock_graph_held(g,c->cpu,i)->context, c)) { n = i; break; }
    if (!e && (!entry || n == LOCK_GRAPH_MARKER_DEPTH || !live(g, index, generation)))
        e = fail(g, LOCK_NOT_OWNED, c, 0, 0, address, generation, 0);
    if (!e && try_queue_matches(&g->task_try[c->cpu], &g->instances[index]))
        e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, address, generation, 0);
    if (!e) {
        lock_held_t *h = lock_graph_held(g,c->cpu,n);
        lock_instance_t *p = &g->instances[index];
        if (h->state != LOCK_HELD || !same_context(&h->context, c) || p->owned != 1)
            e = fail(g, LOCK_NOT_OWNED, c, 0, p->class_id, address, generation, h->origin);
        else *entry = n;
    }
    if (e) leave(g);
    return e;
}

lock_error_t lock_graph_release_sample(lock_graph_t *g, uint32_t cpu,
                                        uint32_t entry, lock_stamp_t now)
{
    /* The same prepare caller still owns the gate, with IRQs masked. Sampling
     * here includes time spent waiting for release admission. Only the fixed
     * counter operations and real ticket stores follow the final clock read. */
    lock_error_t e = LOCK_OK;
    if (cpu >= LOCK_GRAPH_CONTEXTS || entry >= g->count[cpu] ||
        lock_graph_held(g,cpu,entry)->state != LOCK_HELD) {
        e = fail(g, LOCK_NOT_OWNED, 0, 0, 0, 0, 0, 0);
    } else {
        lock_held_t *h = lock_graph_held(g,cpu,entry);
        lock_instance_t *p = &g->instances[h->instance];
        if (!increment(&g->statistics[p->class_id].released) ||
            !sample(&g->statistics[p->class_id], h->acquired, now, cpu, true))
            e = fail(g, LOCK_COUNTER_OVERFLOW, &h->context, 0, p->class_id,
                     p->address, h->generation, h->origin);
        else h->state = LOCK_RELEASING;
    }
    if (e) leave(g);
    return e;
}

void lock_graph_release_finish(lock_graph_t *g, uint32_t cpu, uint32_t entry)
{
    /* Only the successful release-prepare caller owns this gate and token. */
    g->instances[lock_graph_held(g,cpu,entry)->instance].owned = 0;
    remove_entry(g, cpu, entry);
    leave(g);
}

lock_error_t lock_graph_enable_irqs(lock_graph_t *g, const lock_context_t *c)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && !context_valid(c)) e = fail(g, LOCK_BAD_CONTEXT, c, 0, 0, 0, 0, 0);
    for (uint32_t n = 0; !e && n < g->count[c->cpu]; ++n) {
        lock_held_t *h = lock_graph_held(g,c->cpu,n);
        if (h->state != LOCK_ATTEMPT) {
            lock_context_t enabled = h->context; enabled.enabled = true;
            e = usage(g, g->instances[h->instance].class_id, &enabled, !h->try_only,
                      g->instances[h->instance].address, h->generation, h->origin);
        }
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_transfer_begin(lock_graph_t *g, uintptr_t address,
    const lock_context_t *c, uint64_t sequence)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && (!context_valid(c) || c->irq || c->enabled || !sequence ||
               g->count[c->cpu] != 1 || g->task_try[c->cpu].active))
        e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, address, 0, 0);
    if (!e) {
        lock_held_t *h = lock_graph_held(g,c->cpu,0);
        if (g->instances[h->instance].address != address || h->state != LOCK_HELD ||
            !same_context(&h->context, c)) e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, address, 0, h->origin);
        else { h->state = LOCK_TRANSFER; h->transfer_sequence = sequence; }
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_transfer_finish(lock_graph_t *g, uintptr_t address,
    const lock_context_t *c, uint64_t sequence, uint64_t next_task, uint64_t next_lifecycle)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && (!context_valid(c) || c->irq || c->enabled || !next_task ||
               !next_lifecycle || g->count[c->cpu] != 1))
        e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, address, 0, 0);
    if (!e) {
        lock_held_t *h = lock_graph_held(g,c->cpu,0);
        if (g->instances[h->instance].address != address || h->state != LOCK_TRANSFER ||
            h->transfer_sequence != sequence || !same_context(&h->context, c))
            e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, address, 0, h->origin);
        else { h->state = LOCK_HELD; h->context.task = next_task; h->context.lifecycle = next_lifecycle; }
    }
    leave(g);
    return e;
}

static bool task_transfer_set(lock_graph_t *g, const lock_task_handoff_t *set,
    const lock_context_t *c, uint64_t sequence, lock_entry_state_t state,
    uint32_t queue_class, uint32_t queue_slot)
{
    if (!set || !context_valid(c) || c->irq || c->enabled || !sequence ||
        g->count[c->cpu] != 3u || g->task_try[c->cpu].active || !set->scheduler ||
        !set->outgoing.address || !set->incoming.address ||
        set->outgoing.address == set->incoming.address ||
        !set->outgoing.task || !set->outgoing.lifecycle ||
        !set->incoming.task || !set->incoming.lifecycle ||
        set->outgoing.task == set->incoming.task ||
        c->task != set->outgoing.task || c->lifecycle != set->outgoing.lifecycle)
        return false;
    uint32_t seen = 0;
    for (uint32_t i = 0; i < g->count[c->cpu]; ++i) {
        const lock_held_t *h = lock_graph_held(g,c->cpu,i);
        const lock_instance_t *p = &g->instances[h->instance];
        if (!live(g, h->instance, h->generation) || p->owned != 1u ||
            h->state != state || !same_context(&h->context, c) ||
            (state == LOCK_TRANSFER && h->transfer_sequence != sequence))
            return false;
        uint32_t bit;
        if (p->address == set->scheduler) {
            if (p->class_id != queue_class ||
                (queue_class == LOCK_CLASS_RUNQUEUE &&
                 (queue_slot != c->cpu || p->order_id != (uint64_t)queue_slot + 1u)) ||
                h->generation != set->scheduler_generation) return false;
            bit = 1u;
        } else {
            const lock_task_identity_t *task;
            if (p->address == set->outgoing.address) {
                task = &set->outgoing; bit = 2u;
            } else if (p->address == set->incoming.address) {
                task = &set->incoming; bit = 4u;
            } else return false;
            if (p->class_id != LOCK_CLASS_TASK_STATE ||
                h->generation != task->generation ||
                p->order_id != task->task || p->order_lifecycle != task->lifecycle)
                return false;
        }
        if (seen & bit) return false;
        seen |= bit;
    }
    return seen == 7u;
}

lock_error_t lock_graph_task_transfer_begin(lock_graph_t *g,
    const lock_task_handoff_t *set, const lock_context_t *c, uint64_t sequence)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && !task_transfer_set(g, set, c, sequence, LOCK_HELD,
                                LOCK_CLASS_SCHEDULER, 0))
        e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0,
                 set ? set->scheduler : 0, 0, 0);
    /* Validate the whole set before publishing any transfer entry. */
    if (!e) for (uint32_t i = 0; i < g->count[c->cpu]; ++i) {
        lock_graph_held(g,c->cpu,i)->state = LOCK_TRANSFER;
        lock_graph_held(g,c->cpu,i)->transfer_sequence = sequence;
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_task_transfer_finish(lock_graph_t *g,
    const lock_task_handoff_t *set, const lock_context_t *c, uint64_t sequence,
    bool abort)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && !task_transfer_set(g, set, c, sequence, LOCK_TRANSFER,
                                LOCK_CLASS_SCHEDULER, 0))
        e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0,
                 set ? set->scheduler : 0, 0, 0);
    if (!e) {
        const lock_task_identity_t *owner = abort ? &set->outgoing : &set->incoming;
        for (uint32_t i = 0; i < g->count[c->cpu]; ++i) {
            lock_held_t *h = lock_graph_held(g,c->cpu,i);
            h->state = LOCK_HELD;
            h->context.task = owner->task;
            h->context.lifecycle = owner->lifecycle;
        }
    }
    leave(g);
    return e;
}

static lock_error_t runqueue_transfer(lock_graph_t *g, const lock_runqueue_handoff_t *set,
    const lock_context_t *c, uint64_t sequence, bool finish, bool abort)
{
    enter(g);
    lock_error_t e = g->failure.error;
    lock_task_handoff_t common = {0};
    if (set) common = (lock_task_handoff_t){.scheduler=set->queue.address,
        .scheduler_generation=set->queue.generation,
        .outgoing=set->outgoing, .incoming=set->incoming};
    if (!e && (!set || !task_transfer_set(g, &common, c, sequence,
        finish ? LOCK_TRANSFER : LOCK_HELD, LOCK_CLASS_RUNQUEUE, set->queue.slot)))
        e = fail(g, LOCK_BAD_TRANSFER, c, 0, 0, common.scheduler, 0, 0);
    /* Refusal changes no entry: the complete physical set is checked first. */
    if (!e) for (uint32_t i = 0; i < g->count[c->cpu]; ++i) {
        lock_held_t *h = lock_graph_held(g,c->cpu,i);
        if (finish) {
            const lock_task_identity_t *owner = abort ? &set->outgoing : &set->incoming;
            h->state = LOCK_HELD;
            h->context.task = owner->task;
            h->context.lifecycle = owner->lifecycle;
        } else {
            h->state = LOCK_TRANSFER;
            h->transfer_sequence = sequence;
        }
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_runqueue_transfer_begin(lock_graph_t *g,
    const lock_runqueue_handoff_t *set, const lock_context_t *c, uint64_t sequence)
{
    return runqueue_transfer(g, set, c, sequence, false, false);
}

lock_error_t lock_graph_runqueue_transfer_finish(lock_graph_t *g,
    const lock_runqueue_handoff_t *set, const lock_context_t *c, uint64_t sequence, bool abort)
{
    return runqueue_transfer(g, set, c, sequence, true, abort);
}

lock_error_t lock_graph_snapshot(lock_graph_t *g, lock_statistics_t *out,
    uint32_t capacity, uint64_t *sequence, uint64_t *pending, uint64_t *owned)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && (!out || capacity < LOCK_GRAPH_CLASSES || !sequence || !pending || !owned))
        e = fail(g, LOCK_BAD_SAMPLE, 0, 0, 0, 0, 0, 0);
    if (!e && !increment(&g->snapshot_sequence)) e = fail(g, LOCK_COUNTER_OVERFLOW, 0, 0, 0, 0, 0, 0);
    if (!e) {
        *pending = 0; *owned = 0; *sequence = g->snapshot_sequence;
        for (uint32_t i = 0; i < LOCK_GRAPH_CLASSES; ++i) {
            out[i] = g->statistics[i]; out[i].pending = 0; out[i].owned = 0;
        }
        for (uint32_t i = 0; i < LOCK_GRAPH_INSTANCES; ++i) {
            *pending += g->instances[i].pending; *owned += g->instances[i].owned;
            out[g->instances[i].class_id].pending += g->instances[i].pending;
            out[g->instances[i].class_id].owned += g->instances[i].owned;
        }
    }
    leave(g);
    return e;
}

lock_error_t lock_graph_local_count(lock_graph_t *g, const lock_context_t *c,
                                    uint32_t *held, uint32_t *pending, uint64_t *sequence)
{
    enter(g);
    lock_error_t e = g->failure.error;
    if (!e && (!context_valid(c) || !held || !pending || !sequence))
        e = fail(g, LOCK_BAD_CONTEXT, c, 0, 0, 0, 0, 0);
    if (!e) {
        *held = 0; *pending = 0; *sequence = g->sequence;
        for (uint32_t i=0; i<g->count[c->cpu]; ++i) {
            const lock_held_t *entry=lock_graph_held(g,c->cpu,i);
            if (!same_context(&entry->context,c)) continue;
            if (entry->state==LOCK_ATTEMPT) ++*pending;
            else ++*held;
        }
    }
    leave(g);
    return e;
}
