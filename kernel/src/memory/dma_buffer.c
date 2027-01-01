#include "../core/irq_latency.h"
#include "dma_buffer.h"
#include "pmem.h"
#include "mapping_core.h"
#include "physical_translation.h"
#include "../core/spinlock.h"
#include "../libc/memory.h"

#define DMA_BUFFER_CAPACITY 2048u
typedef struct {
    dma_buffer_t buffer;
    dma_lifetime_t state;
    bool allocated, preparing;
    dma_session_t *session;
    dma_owner_t owner;
} dma_slot_t;
static dma_slot_t g_dma[DMA_BUFFER_CAPACITY];
static PmmDmaRun g_dma_backing[DMA_BUFFER_CAPACITY];
static spinlock_t g_dma_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_DMA);
static uint64_t g_dma_generation;
#ifdef HOBBYOS_SELFTEST
#include "mapping_probe.h"
bool dma_buffer_sample(unsigned index, dma_buffer_t *out, dma_lifetime_t *state)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!out || !state || index >= DMA_BUFFER_CAPACITY) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    const dma_slot_t *slot = &g_dma[index];
    bool ok = slot->allocated && !slot->preparing;
    if (ok) { *out = slot->buffer; *state = slot->state; }
    spin_unlock_irqrestore(&g_dma_lock, flags); return ok;
}
#endif

/* g_dma_lock protects sessions and slots together. A PMM operation drops it
 * with a preparing slot and a session user, keeping the same activation
 * pinned until the operation publishes or rolls back. */
static bool matches(dma_owner_t a, dma_owner_t b)
{
    return a.id && a.id == b.id && a.generation && a.generation == b.generation;
}

static bool belongs(const dma_slot_t *slot, const dma_session_t *s)
{
    return slot->session == s && (!s || (!s->retiring && !s->retired &&
           matches(slot->owner, s->owner) && slot->buffer.maximum_address == s->maximum));
}

bool dma_session_open(dma_session_t *s, dma_owner_t owner, uint64_t maximum)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!s || !owner.id || owner.id == UINT32_MAX || !owner.generation || maximum < PAGE_SIZE - 1)
        return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    bool ok = !s->owner.generation || (s->retired && owner.generation > s->owner.generation);
    if (ok) *s = (dma_session_t){.owner = owner, .maximum = maximum, .accepting = true};
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

bool dma_session_close(dma_session_t *s, dma_owner_t owner)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!s) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    bool ok = matches(s->owner, owner);
    if (ok) s->accepting = false;
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

static mapping_status_t allocate(dma_session_t *s, size_t bytes, size_t alignment,
                                 uint64_t maximum, bool persistent, dma_buffer_t *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    mapping_range_t extent;
    uint64_t limit;
    if (!out) return MAPPING_INVALID;
    uint64_t ceiling = physical_allocation_ceiling();
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    if (s && !s->accepting) {
        spin_unlock_irqrestore(&g_dma_lock, flags);
        return MAPPING_QUARANTINED;
    }
    if (s) maximum = s->maximum;
    if (!dma_extent_limit(bytes, alignment, maximum, ceiling, &extent, &limit)) {
        spin_unlock_irqrestore(&g_dma_lock, flags);
        return MAPPING_INVALID;
    }
    unsigned slot;
    for (slot = 0; slot < DMA_BUFFER_CAPACITY && g_dma[slot].allocated; ++slot) { }
    if (slot == DMA_BUFFER_CAPACITY || g_dma_generation == UINT64_MAX) {
        spin_unlock_irqrestore(&g_dma_lock, flags); return MAPPING_EXHAUSTED;
    }
    mapping_handle_t handle = {++g_dma_generation, slot, 2};
    dma_slot_t *entry = &g_dma[slot];
    *entry = (dma_slot_t){.allocated = true, .preparing = true, .session = s};
    if (s) {
        ++s->users;
        entry->owner = s->owner;
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);

    uint64_t physical = 0;
    void *cpu = NULL;
    size_t alignment_frames = alignment > PAGE_SIZE ? alignment / PAGE_SIZE : 1;
    bool acquired = pmm_dma_acquire(&g_dma_backing[slot], extent.pages, alignment_frames, limit, &physical);
    bool ok = acquired && physical_pointer_range(physical, extent.pages * PAGE_SIZE, PHYSICAL_RAM, &cpu);
    if (!ok && acquired)
        pmm_dma_release(&g_dma_backing[slot]);
    dma_buffer_t buffer = {handle, cpu, physical, maximum, bytes, extent.pages * PAGE_SIZE, alignment};
    if (ok) memset(cpu, 0, buffer.backing_bytes);

    flags = spin_lock_irqsave(&g_dma_lock);
    mapping_status_t result = ok ? MAPPING_OK : MAPPING_NO_MEMORY;
    if (ok && s && !s->accepting) {
        /* Never exposed to either CPU client or hardware. */
        spin_unlock_irqrestore(&g_dma_lock, flags);
        pmm_dma_release(&g_dma_backing[slot]);
        flags = spin_lock_irqsave(&g_dma_lock);
        result = MAPPING_QUARANTINED;
    }
    if (s) --s->users;
    if (result == MAPPING_OK) {
        entry->buffer = buffer;
        entry->preparing = false;
        entry->state = persistent ? DMA_PERSISTENT : DMA_OWNED;
        *out = buffer;
    } else {
        *entry = (dma_slot_t){0};
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return result;
}

mapping_status_t dma_buffer_allocate(size_t bytes, size_t alignment,
                                     uint64_t maximum, dma_buffer_t *out)
{
    return allocate(NULL, bytes, alignment, maximum, false, out);
}

mapping_status_t dma_session_allocate(dma_session_t *s, size_t bytes, size_t alignment,
                                      bool persistent, dma_buffer_t *out)
{
    return s ? allocate(s, bytes, alignment, 0, persistent, out) : MAPPING_INVALID;
}

static dma_slot_t *owned(mapping_handle_t handle)
{
    if (!handle.generation || handle.domain != 2 || handle.slot >= DMA_BUFFER_CAPACITY) return NULL;
    dma_slot_t *slot = &g_dma[handle.slot];
    return slot->allocated && !slot->preparing && slot->buffer.handle.generation == handle.generation ? slot : NULL;
}

bool dma_buffer_owner(mapping_handle_t handle, dma_owner_t *out, dma_lifetime_t *state)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!out || !state) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    const dma_slot_t *slot = owned(handle);
    bool ok = slot && slot->session && belongs(slot, slot->session);
    if (ok) { *out = slot->owner; *state = slot->state; }
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

static mapping_status_t release(dma_session_t *s, mapping_handle_t handle)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    dma_slot_t *slot = owned(handle);
    mapping_status_t status = !slot ? MAPPING_STALE :
        (belongs(slot, s) && (!s || s->accepting) &&
         (slot->state == DMA_OWNED || slot->state == DMA_COMPLETED)) ? MAPPING_OK : MAPPING_QUARANTINED;
    if (status == MAPPING_OK) {
        slot->preparing = true;
        if (s) ++s->users;
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);
    if (status != MAPPING_OK) return status;
    pmm_dma_release(&g_dma_backing[handle.slot]);
    flags = spin_lock_irqsave(&g_dma_lock);
    *slot = (dma_slot_t){0};
    if (s) --s->users;
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return MAPPING_OK;
}

mapping_status_t dma_buffer_release(mapping_handle_t handle)
{
    return release(NULL, handle);
}

bool dma_session_release(dma_session_t *s, mapping_handle_t handle)
{
    return s && release(s, handle) == MAPPING_OK;
}

bool dma_buffer_state(mapping_handle_t handle, dma_lifetime_t state)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    dma_slot_t *slot = owned(handle);
    bool ok = slot && !slot->session &&
        ((state == DMA_IN_FLIGHT && (slot->state == DMA_OWNED || slot->state == DMA_COMPLETED)) ||
        (state == DMA_COMPLETED && slot->state == DMA_IN_FLIGHT) ||
        (state == DMA_PERSISTENT && slot->state == DMA_OWNED) ||
        (state == DMA_UNCERTAIN && (slot->state == DMA_IN_FLIGHT || slot->state == DMA_PERSISTENT)));
    if (ok) slot->state = state;
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

/* The close gate forbids new submissions. Previously admitted work may
 * still translate its own rings while the controller is being drained. */
static bool lookup(dma_session_t *s, const void *cpu, size_t bytes, bool submit,
                   dma_buffer_t *out, uint64_t *address)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!cpu || !bytes || !out || !address) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    bool ok = false;
    for (unsigned i = 0; i < DMA_BUFFER_CAPACITY; ++i) {
        dma_slot_t *slot = &g_dma[i];
        size_t offset = (uintptr_t)cpu - (uintptr_t)slot->buffer.cpu;
        if (slot->allocated && !slot->preparing && slot->state != DMA_UNCERTAIN &&
            (uintptr_t)cpu >= (uintptr_t)slot->buffer.cpu && offset < slot->buffer.requested_bytes &&
            bytes <= slot->buffer.requested_bytes - offset && belongs(slot, s)) {
            if (submit) {
                if (!s->accepting || (slot->state != DMA_OWNED && slot->state != DMA_COMPLETED))
                    break;
                slot->state = DMA_IN_FLIGHT;
            }
            *out = slot->buffer;
            *address = slot->buffer.device_address + offset;
            ok = true;
            break;
        }
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

bool dma_buffer_lookup(const void *cpu, size_t bytes, dma_buffer_t *out, uint64_t *address)
{
    return lookup(NULL, cpu, bytes, false, out, address);
}

bool dma_session_lookup(dma_session_t *s, const void *cpu, size_t bytes,
                        dma_buffer_t *out, uint64_t *address)
{
    return s && lookup(s, cpu, bytes, false, out, address);
}

bool dma_session_begin(dma_session_t *s, void *cpu, size_t bytes, dma_buffer_t *out, uint64_t *address)
{
    return s && lookup(s, cpu, bytes, true, out, address);
}

bool dma_session_finish(dma_session_t *s, const dma_buffer_t *buffer, bool completed)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!s || !buffer) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    dma_slot_t *slot = owned(buffer->handle);
    bool ok = slot && belongs(slot, s) && slot->state == DMA_IN_FLIGHT &&
        slot->buffer.cpu == buffer->cpu && slot->buffer.device_address == buffer->device_address;
    if (ok) {
        slot->state = completed ? DMA_COMPLETED : DMA_UNCERTAIN;
        if (!completed) {
            s->accepting = false;
            s->isolated = true;
        }
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

static bool retain_rejected(dma_session_t *s, const dma_buffer_t *buffer, bool escalate)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!s || !buffer) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    dma_slot_t *slot = owned(buffer->handle);
    bool ok = slot && belongs(slot, s) &&
        (escalate ? slot->state == DMA_UNCERTAIN :
                    slot->state == DMA_IN_FLIGHT && s->accepting && !s->isolated) &&
        slot->buffer.cpu == buffer->cpu &&
        slot->buffer.device_address == buffer->device_address &&
        slot->buffer.maximum_address == buffer->maximum_address &&
        slot->buffer.requested_bytes == buffer->requested_bytes &&
        slot->buffer.backing_bytes == buffer->backing_bytes &&
        slot->buffer.alignment == buffer->alignment;
    if (ok && escalate) {
        s->accepting = false;
        s->isolated = true;
    } else if (ok) slot->state = DMA_UNCERTAIN;
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

bool dma_session_retain_rejected(dma_session_t *s, const dma_buffer_t *buffer)
{
    return retain_rejected(s, buffer, false);
}

bool dma_session_isolate_retained(dma_session_t *s, const dma_buffer_t *buffer)
{
    return retain_rejected(s, buffer, true);
}

bool dma_buffer_address(const dma_buffer_t *buffer, size_t offset, size_t bytes, uint64_t *address)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!buffer || !address || !bytes) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    dma_slot_t *slot = owned(buffer->handle);
    bool ok = slot && !slot->session && slot->state != DMA_UNCERTAIN && slot->buffer.cpu == buffer->cpu &&
        slot->buffer.device_address == buffer->device_address && offset < slot->buffer.requested_bytes &&
        bytes <= slot->buffer.requested_bytes - offset;
    if (ok) *address = slot->buffer.device_address + offset;
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

static bool device_view(dma_session_t *s, uint64_t address, size_t bytes, uint64_t maximum, void **cpu)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!bytes || !cpu) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    if (s) maximum = s->maximum;
    bool ok = false;
    for (unsigned i = 0; i < DMA_BUFFER_CAPACITY; ++i) {
        const dma_slot_t *slot = &g_dma[i];
        uint64_t offset = address - slot->buffer.device_address;
        if (slot->allocated && !slot->preparing && slot->state != DMA_UNCERTAIN &&
            slot->buffer.maximum_address == maximum && address >= slot->buffer.device_address &&
            offset < slot->buffer.requested_bytes && bytes <= slot->buffer.requested_bytes - offset &&
            belongs(slot, s)) {
            *cpu = (uint8_t *)slot->buffer.cpu + offset;
            ok = true;
            break;
        }
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

bool dma_buffer_device_view(uint64_t address, size_t bytes, uint64_t maximum, void **cpu)
{
    return device_view(NULL, address, bytes, maximum, cpu);
}

bool dma_session_device_view(dma_session_t *s, uint64_t address, size_t bytes, void **cpu)
{
    return s && device_view(s, address, bytes, 0, cpu);
}

bool dma_session_snapshot(dma_session_t *s, dma_owner_t owner, dma_session_snapshot_t *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!s || !out) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    bool ok = matches(s->owner, owner) && !s->retiring;
    if (ok) {
        *out = (dma_session_snapshot_t){.owner = owner, .accepting = s->accepting,
            .isolated = s->isolated, .retired = s->retired, .users = s->users};
        for (unsigned i = 0; i < DMA_BUFFER_CAPACITY; ++i) {
            const dma_slot_t *slot = &g_dma[i];
            if (slot->session != s || !slot->allocated || slot->preparing) continue;
            ++out->buffers;
            out->persistent += slot->state == DMA_PERSISTENT;
            out->in_flight += slot->state == DMA_IN_FLIGHT;
            out->uncertain += slot->state == DMA_UNCERTAIN;
            out->bytes += slot->buffer.backing_bytes;
        }
    }
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return ok;
}

bool dma_session_retire(dma_session_t *s, dma_owner_t owner, bool stopped, bool drained)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_DMA);
    if (!s) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_dma_lock);
    if (!matches(s->owner, owner) || s->retiring || s->accepting) {
        spin_unlock_irqrestore(&g_dma_lock, flags);
        return false;
    }
    if (s->retired) {
        spin_unlock_irqrestore(&g_dma_lock, flags);
        return true;
    }
    /* Validate the entire set before releasing a single page. A timed out
     * transfer is recoverable only after a positive stop and software drain. */
    bool safe = stopped && drained && !s->users;
    for (unsigned i = 0; safe && i < DMA_BUFFER_CAPACITY; ++i) {
        const dma_slot_t *slot = &g_dma[i];
        if (slot->session == s)
            safe = slot->allocated && !slot->preparing && belongs(slot, s) &&
                   slot->state != DMA_IN_FLIGHT;
    }
    if (!safe) {
        s->isolated = true;
        spin_unlock_irqrestore(&g_dma_lock, flags);
        return false;
    }
    /* Single retirement owner. Slots are inaccessible until the PMM has
     * retired their complete runs, with no DMA lock held across PMM calls. */
    s->retiring = true;
    for (unsigned i = 0; i < DMA_BUFFER_CAPACITY; ++i) {
        dma_slot_t *slot = &g_dma[i];
        if (slot->session != s) continue;
        slot->preparing = true;
        spin_unlock_irqrestore(&g_dma_lock, flags);
        pmm_dma_release(&g_dma_backing[i]);
        flags = spin_lock_irqsave(&g_dma_lock);
        *slot = (dma_slot_t){0};
    }
    s->retiring = s->isolated = false;
    s->retired = true;
    spin_unlock_irqrestore(&g_dma_lock, flags);
    return true;
}
