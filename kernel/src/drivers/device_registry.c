#include "device_registry.h"
#include "../memory/physical_layout.h"

/* One writer during runtime initialization. Registration order is stable,
 * IDs are never recycled and each generation belongs to one boot instance. */
static device_instance_t devices[DEVICE_REGISTRY_LIMIT];
static unsigned count;
static bool frozen;
static bool graph_changed;

#define ID_INDEX_BITS 12u
#define ID_SLOTS (1u << ID_INDEX_BITS)
_Static_assert(DEVICE_REGISTRY_LIMIT < ID_SLOTS && ID_SLOTS <= UINT16_MAX,
               "registry index has a free slot and fits in uint16_t");
static uint16_t id_slots[ID_SLOTS]; /* Device index plus one, zero if empty. */

static unsigned id_slot(uint32_t id)
{
    unsigned slot = (id * UINT32_C(2654435761)) >> (32u - ID_INDEX_BITS);
    while (id_slots[slot] && devices[id_slots[slot] - 1].id != id)
        slot = (slot + 1) % ID_SLOTS;
    return slot;
}

static device_instance_t *lookup(uint32_t id)
{
    unsigned index = id_slots[id_slot(id)];
    return index ? &devices[index - 1] : 0;
}

unsigned device_registry_count(void)
{
    return count;
}

const device_instance_t *device_registry_at(unsigned index)
{
    return index < count ? &devices[index] : 0;
}

const device_instance_t *device_registry_find(uint32_t id)
{
    return lookup(id);
}

bool device_registry_frozen(void)
{
    return __atomic_load_n(&frozen, __ATOMIC_ACQUIRE);
}

bool device_registry_add(uint32_t id)
{
    if (device_registry_frozen() || !id || id == DEVICE_MISSING_ID ||
        count == DEVICE_REGISTRY_LIMIT)
        return false;
    unsigned slot = id_slot(id);
    if (id_slots[slot])
        return false;
    devices[count].id = id;
    devices[count].generation = count + 1;
    id_slots[slot] = ++count;
    /* A new instance has no outgoing edges and cannot complete a cycle. */
    return true;
}

static bool unbound(const device_instance_t *d)
{
    return d && (d->state == DEVICE_FOUND || d->state == DEVICE_WAITING);
}

static device_instance_t *editable(uint32_t id)
{
    if (device_registry_frozen())
        return 0;
    device_instance_t *d = lookup(id);
    return unbound(d) ? d : 0;
}

static void reject(device_instance_t *d, device_reason_t reason)
{
    d->state = DEVICE_REFUSED;
    d->reason = reason;
    d->supplier = 0;
}

bool device_registry_refuse(uint32_t id, device_reason_t reason)
{
    device_instance_t *d = editable(id);
    if (!d || (reason != DEVICE_NO_DRIVER && reason != DEVICE_DRIVER_BUSY &&
               reason != DEVICE_UNSUPPORTED && reason != DEVICE_INVALID_RESOURCE &&
               reason != DEVICE_INVALID_DEPENDENCY && reason != DEVICE_CAPACITY))
        return false;
    reject(d, reason);
    return true;
}

/* Every resource denotes a half-open interval in its own namespace.
 * Vector and GSI counts are measured in interrupt numbers. */
static bool valid_interval(device_resource_kind_t kind, uint64_t first, uint64_t bytes)
{
    uint64_t limit;
    switch (kind) {
    case DEVICE_MMIO:   limit = PHYSICAL_ADDRESS_LIMIT; break;
    case DEVICE_IO:     limit = UINT64_C(1) << 16; break;
    case DEVICE_VECTOR:
        if (first < 32)
            return false;
        limit = 256;
        break;
    case DEVICE_GSI:    limit = UINT64_C(1) << 32; break;
    default: return false;
    }
    return bytes && first < limit && bytes <= limit - first;
}

static bool overlaps(const device_resource_t *a, const device_resource_t *b)
{
    return a->kind == b->kind && a->first < b->first + b->bytes &&
           b->first < a->first + a->bytes;
}

bool device_registry_request(uint32_t id, device_resource_kind_t kind,
                             uint64_t first, uint64_t bytes)
{
    device_instance_t *d = editable(id);
    if (!d)
        return false;
    if (!valid_interval(kind, first, bytes)) {
        reject(d, DEVICE_INVALID_RESOURCE);
        return false;
    }
    device_resource_t request = { kind, first, bytes };
    for (unsigned i = 0; i < d->resource_count; ++i) {
        const device_resource_t *r = &d->resources[i];
        if (!overlaps(r, &request))
            continue;
        if (first == r->first && bytes == r->bytes)
            return true;
        reject(d, DEVICE_INVALID_RESOURCE);
        return false;
    }
    if (d->resource_count == DEVICE_RESOURCE_LIMIT) {
        reject(d, DEVICE_CAPACITY);
        return false;
    }
    d->resources[d->resource_count++] = request;
    return true;
}

bool device_registry_depend(uint32_t id, uint32_t supplier_id)
{
    device_instance_t *d = editable(id);
    if (!d)
        return false;
    if (!supplier_id) {
        reject(d, DEVICE_INVALID_DEPENDENCY);
        return false;
    }
    for (unsigned i = 0; i < d->dependency_count; ++i)
        if (d->dependencies[i] == supplier_id)
            return true;
    if (d->dependency_count == DEVICE_DEPENDENCY_LIMIT) {
        reject(d, DEVICE_CAPACITY);
        return false;
    }
    d->dependencies[d->dependency_count++] = supplier_id;
    graph_changed = true;
    return true;
}

/* Iterative Tarjan traversal. Neither stack grows on the kernel stack.
 * A downstream dependent of a cycle is waiting, not a cycle member. */
typedef struct {
    uint16_t order, low, next;
    bool pending, self_loop;
} traversal_t;

static traversal_t visits[DEVICE_REGISTRY_LIMIT];
static uint16_t path[DEVICE_REGISTRY_LIMIT], pending[DEVICE_REGISTRY_LIMIT];

static void reject_cycles(void)
{
    if (!graph_changed)
        return;
    graph_changed = false;
    unsigned depth = 0, size = 0, order = 0;
    for (unsigned i = 0; i < count; ++i)
        visits[i] = (traversal_t){0};
    for (unsigned root = 0; root < count; ++root) {
        if (!unbound(&devices[root]) || visits[root].order)
            continue;
        path[depth++] = root;
        while (depth) {
            unsigned index = path[depth - 1];
            device_instance_t *d = &devices[index];
            traversal_t *v = &visits[index];
            if (!v->order) {
                v->order = v->low = ++order;
                v->pending = true;
                pending[size++] = index;
            }
            if (v->next < d->dependency_count) {
                device_instance_t *supplier = lookup(d->dependencies[v->next++]);
                if (!unbound(supplier))
                    continue;
                unsigned child = (unsigned)(supplier - devices);
                traversal_t *w = &visits[child];
                if (!w->order)
                    path[depth++] = child;
                else if (child == index)
                    v->self_loop = true;
                else if (w->pending && w->order < v->low)
                    v->low = w->order;
                continue;
            }

            if (v->low == v->order) {
                bool cycle = v->self_loop || pending[size - 1] != index;
                unsigned member;
                do {
                    member = pending[--size];
                    visits[member].pending = false;
                    if (cycle)
                        reject(&devices[member], DEVICE_DEPENDENCY_CYCLE);
                } while (member != index);
            }
            if (--depth) {
                traversal_t *parent = &visits[path[depth - 1]];
                if (v->low < parent->low)
                    parent->low = v->low;
            }
        }
    }
}

static bool suppliers_ready(device_instance_t *d)
{
    for (unsigned i = 0; i < d->dependency_count; ++i) {
        uint32_t id = d->dependencies[i];
        const device_instance_t *s = lookup(id);
        if (s && s->state == DEVICE_READY)
            continue;
        d->state = DEVICE_WAITING;
        d->supplier = id;
        if (!s)
            d->reason = DEVICE_MISSING_SUPPLIER;
        else if (s->state == DEVICE_FAILED || s->state == DEVICE_REFUSED)
            d->reason = DEVICE_SUPPLIER_FAILED;
        else
            d->reason = DEVICE_SUPPLIER_PENDING;
        return false;
    }
    d->state = DEVICE_FOUND;
    d->reason = DEVICE_NONE;
    d->supplier = 0;
    return true;
}

void device_registry_refresh(void)
{
    if (device_registry_frozen())
        return;
    reject_cycles();
    for (unsigned i = 0; i < count; ++i)
        if (unbound(&devices[i]))
            suppliers_ready(&devices[i]);
}

bool device_registry_begin(uint32_t id)
{
    device_instance_t *d = editable(id);
    if (!d)
        return false;
    /* Fast path for providers already ready. A ready provider's edges
     * are immutable and cannot lead back to an unbound instance. */
    if (!suppliers_ready(d)) {
        reject_cycles();
        if (unbound(d))
            suppliers_ready(d);
        return false;
    }
    for (unsigned i = 0; d->resource_count && i < count; ++i) {
        const device_instance_t *other = &devices[i];
        if (!other->claimed)
            continue;
        for (unsigned j = 0; j < d->resource_count; ++j) {
            for (unsigned k = 0; k < other->resource_count; ++k) {
                if (overlaps(&d->resources[j], &other->resources[k])) {
                    reject(d, DEVICE_RESOURCE_BUSY);
                    d->owner = other->id;
                    return false;
                }
            }
        }
    }
    d->claimed = d->resource_count != 0;
    d->owner = d->claimed ? id : 0;
    d->state = DEVICE_STARTING;
    return true;
}

bool device_registry_finish(uint32_t id, bool success)
{
    if (device_registry_frozen())
        return false;
    device_instance_t *d = lookup(id);
    if (!d || d->state != DEVICE_STARTING)
        return false;
    d->state = success ? DEVICE_READY : DEVICE_FAILED;
    d->reason = success ? DEVICE_NONE : DEVICE_START_FAILED;
    return true;
}

bool device_registry_freeze(void)
{
    if (device_registry_frozen())
        return false;
    for (unsigned i = 0; i < count; ++i)
        if (devices[i].state == DEVICE_STARTING)
            return false;
    device_registry_refresh();
    __atomic_store_n(&frozen, true, __ATOMIC_RELEASE);
    return true;
}

const char *device_state_name(device_state_t state)
{
    switch (state) {
    case DEVICE_FOUND: return "found";
    case DEVICE_WAITING: return "waiting";
    case DEVICE_STARTING: return "starting";
    case DEVICE_READY: return "ready";
    case DEVICE_REFUSED: return "refused";
    case DEVICE_FAILED: return "failed";
    default: return "invalid";
    }
}

const char *device_reason_name(device_reason_t reason)
{
    switch (reason) {
    case DEVICE_NONE: return "none";
    case DEVICE_NO_DRIVER: return "no_driver";
    case DEVICE_DRIVER_BUSY: return "driver_busy";
    case DEVICE_UNSUPPORTED: return "unsupported";
    case DEVICE_INVALID_RESOURCE: return "invalid_resource";
    case DEVICE_INVALID_DEPENDENCY: return "invalid_dependency";
    case DEVICE_CAPACITY: return "capacity";
    case DEVICE_RESOURCE_BUSY: return "resource_busy";
    case DEVICE_MISSING_SUPPLIER: return "missing_supplier";
    case DEVICE_SUPPLIER_PENDING: return "supplier_pending";
    case DEVICE_SUPPLIER_FAILED: return "supplier_failed";
    case DEVICE_DEPENDENCY_CYCLE: return "dependency_cycle";
    case DEVICE_START_FAILED: return "start_failed";
    default: return "invalid";
    }
}

const char *device_resource_name(device_resource_kind_t kind)
{
    switch (kind) {
    case DEVICE_MMIO: return "mmio";
    case DEVICE_IO: return "io";
    case DEVICE_VECTOR: return "vector";
    case DEVICE_GSI: return "gsi";
    default: return "invalid";
    }
}
