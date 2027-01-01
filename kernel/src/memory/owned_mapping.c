#include "../core/irq_latency.h"
#include "mmio_mapping.h"
#include "firmware_mapping.h"
#include "mapping_core.h"
#include "cache_alias_history.h"
#include "ram_map_plan.h"
#include "physical_internal.h"
#include "boot_address.h"
#include "kernel_tlb.h"
#include "../core/spinlock.h"
#include "../utils/bitmap.h"

/* The admission token is never acquired by an interrupt callback. Metadata
 * locks only protect bounded copies and are released before paging or waits. */
typedef enum { VIEW_FREE, VIEW_PREPARING, VIEW_LIVE, VIEW_RETIRED, VIEW_QUARANTINED, VIEW_TEST_RETIRED } view_state_t;
typedef struct {
    mapping_view_t view;
    mapping_range_t range;
    uint64_t first_page, flags, source;
    cache_attribute_t cache;
    view_state_t state;
    mmio_origin_kind_t origin;
    bool pinned;
} owned_view_t;
static owned_view_t g_views[OWNED_MAPPING_CAPACITY];
static uint8_t g_window_bits[MAPPING_WINDOW_PAGES / 8];
static Bitmap g_window_bitmap = {g_window_bits, sizeof(g_window_bits), MAPPING_WINDOW_PAGES};
static spinlock_t g_view_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_MAPPINGS);
static uint32_t g_admission;
static uint64_t g_generation;
static bool g_bootstrap_closed;
static cache_alias_history_t g_cache_history;
static mapping_status_t enter(irq_flags_t *saved);
static void leave(irq_flags_t saved);
#ifdef HOBBYOS_SELFTEST
#include "mapping_probe.h"
#include "cache_observation.h"
static mapping_handle_t g_probe_reservation;
static cache_observation_t g_cache_observations[CACHE_OBSERVATION_CAPACITY];
static uint32_t g_cache_observation_count;
static bool g_cache_observation_overflow;
static cache_observation_t g_cache_current;
bool owned_cache_observation_count(uint32_t *count)
{
    if (!count || __atomic_load_n(&g_cache_observation_overflow, __ATOMIC_ACQUIRE)) return false;
    *count = __atomic_load_n(&g_cache_observation_count, __ATOMIC_ACQUIRE);
    return true;
}
bool owned_cache_observation_copy(uint32_t index, cache_observation_t *out)
{
    uint32_t count;
    if (!out || !owned_cache_observation_count(&count) || index >= count) return false;
    *out = g_cache_observations[index];
    return true;
}
static void observe_cache_result(const cpu_request_result_t *result)
{
    if (!g_cache_current.cache_requests) g_cache_current.cache_first = result->generation;
    g_cache_current.cache_last = result->generation;
    ++g_cache_current.cache_requests;
}
bool owned_mapping_sample(unsigned slot, mapping_view_sample_t *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_MAPPING);
    if (!out || slot >= OWNED_MAPPING_CAPACITY) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    const owned_view_t *v = &g_views[slot];
    bool ok = v->state != VIEW_FREE;
    if (ok) *out = (mapping_view_sample_t){v->view,v->flags,v->source,v->origin,v->state};
    spin_unlock_irqrestore(&g_view_lock, flags); return ok;
}
bool owned_mapping_probe_cache_quarantine(mapping_handle_t handle)
{
    irq_flags_t saved;
    if (enter(&saved) != MAPPING_OK) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    bool valid = handle.slot < OWNED_MAPPING_CAPACITY && handle.domain == 1 &&
        handle.generation && g_probe_reservation.generation == handle.generation &&
        g_probe_reservation.slot == handle.slot;
    if (valid) {
        owned_view_t *v = &g_views[handle.slot];
        valid = v->state == VIEW_LIVE && v->view.handle.generation == handle.generation &&
            !v->origin && v->cache == CACHE_WRITE_BACK;
        if (valid) v->state = VIEW_QUARANTINED;
    }
    spin_unlock_irqrestore(&g_view_lock, flags);
    leave(saved);
    return valid;
}
#endif

static mapping_status_t enter(irq_flags_t *saved)
{
    bool boot = !__atomic_load_n(&g_bootstrap_closed, __ATOMIC_ACQUIRE);
    if (!boot && !cpu_request_mapping_context_allowed()) return MAPPING_CONTEXT;
    *saved = boot ? irq_save() : 0;
    uint32_t empty = 0;
    if (!__atomic_compare_exchange_n(&g_admission, &empty, 1, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        if (boot) irq_restore(*saved);
        return MAPPING_BUSY;
    }
    return MAPPING_OK;
}
static void leave(irq_flags_t saved)
{
    __atomic_store_n(&g_admission, 0, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&g_bootstrap_closed, __ATOMIC_ACQUIRE)) irq_restore(saved);
}
void owned_mapping_close_bootstrap(void)
{ __atomic_store_n(&g_bootstrap_closed, true, __ATOMIC_RELEASE); }

bool owned_mapping_seal_cache_history(void)
{
    if (!g_bootstrap_closed || g_admission || irq_is_enabled()) return false;
    bool direct = g_physical_contract.direct_map && g_physical_contract.direct_map->ready;
    if (!g_physical_contract.identity_retired || !direct || !paging_low_half_empty()) return false;
    bool ready = cpu_cache_bootstrap_seal();
    return cache_alias_seal(&g_cache_history, true, direct, ready, ready);
}

static bool flush(uint64_t first, uint64_t bytes, uint64_t *generation)
{
    if (!g_bootstrap_closed) return kernel_tlb_bootstrap_invalidate(first, bytes);
    cpu_request_result_t result = kernel_mapping_invalidate(first, bytes);
    if (generation) *generation = result.generation;
    return result.status == CPU_REQUEST_OK;
}
static bool overlap(uint64_t first, uint64_t bytes, const mapping_range_t *r)
{ return first < r->first + r->pages * PAGE_SIZE && r->first < first + bytes; }

static bool maintain(const mapping_range_t *range, uint64_t virtual_first,
                     const cache_alias_plan_t *plan, bool keep_wb)
{
    if (plan->method == CACHE_PLAN_NONE) return true;
    uint64_t generation = 1;
    if (!g_bootstrap_closed) {
        if (!kernel_cache_bootstrap_writeback()) return false;
    } else if (plan->method == CACHE_PLAN_RANGE) {
        uint32_t cursor = 0;
        cache_alias_extent_t r;
        while (cache_alias_next(&g_cache_history, range->first, range->pages * PAGE_SIZE, &cursor, &r)) {
            cpu_request_result_t result = kernel_cache_range(
                virtual_first + r.first - range->first, r.end - r.first, r.first);
#ifdef HOBBYOS_SELFTEST
            observe_cache_result(&result);
#endif
            if (result.status != CPU_REQUEST_OK) return false;
            generation = result.generation;
        }
    } else {
        cpu_request_result_t result = kernel_cache_writeback();
#ifdef HOBBYOS_SELFTEST
        observe_cache_result(&result);
#endif
        if (result.status != CPU_REQUEST_OK) return false;
        generation = result.generation;
    }
    bool conservative;
    /* Only the transitioning interval can be forgotten, never other live WB
     * mappings touched incidentally by a global fallback. A WB target can refill. */
    return keep_wb || cache_alias_clean(&g_cache_history, range->first,
        range->pages * PAGE_SIZE, generation, &conservative);
}

static bool terminal_byte(mmio_origin_kind_t kind)
{
    return kind == MMIO_ACPI_RESET || kind == MMIO_ACPI_SLEEP_CONTROL ||
           kind == MMIO_ACPI_SLEEP_STATUS;
}

static bool terminal_word(mmio_origin_kind_t kind)
{
    return kind >= MMIO_PM1_CONTROL_A && kind <= MMIO_PM1_STATUS_B;
}

static bool terminal_conflict(const owned_view_t *other, mmio_origin_kind_t kind,
                              uint64_t source, uint64_t physical, size_t bytes)
{
    bool current = terminal_byte(kind) || terminal_word(kind);
    bool previous = terminal_byte(other->origin) || terminal_word(other->origin);
    if (!current && !previous) return false;
    /* Page sharing is restricted to disjoint registers of the same FADT. */
    if (!current || !previous || kind == other->origin || source != other->source) return true;
    uint64_t start = other->view.physical;
    return physical >= start ? physical - start < other->view.bytes : start - physical < bytes;
}

static mapping_status_t acquire(uint64_t physical, size_t bytes, uint64_t attributes,
    cache_attribute_t cache, mmio_origin_kind_t origin, uint64_t source,
    bool firmware_history, mapping_view_t *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_MAPPING);
    mapping_range_t range;
    if (!out || !mapping_range_checked(physical, bytes, &range) || range.pages > MAPPING_WINDOW_PAGES ||
        !paging_owned_extent_allowed(range.first,range.pages*PAGE_SIZE))
        return MAPPING_INVALID;
    const cpu_policy_t *policy=cpu_policy_get();
    if (!policy) return MAPPING_INVALID;
    if (policy->efer_write & CPU_EFER_NXE) attributes|=PAGE_NX;
    irq_flags_t saved;
    mapping_status_t status = enter(&saved);
    if (status != MAPPING_OK) return status;
    cpu_cache_capability_t capability = cpu_cache_common();
    cache_alias_plan_t plan = {0};
    irq_flags_t locked = spin_lock_irqsave(&g_view_lock);
    unsigned slot = OWNED_MAPPING_CAPACITY;
    for (unsigned i = 0; i < OWNED_MAPPING_CAPACITY; ++i) {
        if (g_views[i].state == VIEW_FREE) { if (slot == OWNED_MAPPING_CAPACITY) slot = i; continue; }
        if (overlap(range.first, range.pages * PAGE_SIZE, &g_views[i].range) &&
            (cache != g_views[i].cache || g_views[i].state != VIEW_LIVE ||
             terminal_conflict(&g_views[i], origin, source, physical, bytes))) {
            status = MAPPING_CONFLICT; break;
        }
    }
    size_t first = 0;
    if (status == MAPPING_OK && (slot == OWNED_MAPPING_CAPACITY || g_generation == UINT64_MAX ||
        !bitmap_find_zero_run(&g_window_bitmap, 0, range.pages, &first, NULL))) status = MAPPING_EXHAUSTED;
    /* Permanent direct-map RAM is excluded by MMIO provenance. Every WB alias
     * eligible for a later device transition, including RO firmware and the
     * framebuffer reference, must be tracked before any translation changes. */
    /* Firmware can span both RAM and reserved descriptors. Track its complete
     * interval conservatively: rejecting the whole interval as MMIO does not
     * prove that every subinterval is excluded from future device provenance. */
    if (status == MAPPING_OK && cache == CACHE_WRITE_BACK &&
        (firmware_history || physical_device_extent_allowed(range.first, range.pages * PAGE_SIZE)) &&
        !cache_alias_mark(&g_cache_history, range.first, range.pages * PAGE_SIZE))
        status = MAPPING_EXHAUSTED;
    if (status == MAPPING_OK && origin && !cache_alias_plan(&g_cache_history,
        range.first, range.pages * PAGE_SIZE, &capability, &plan)) status = MAPPING_INVALID;
    if (status == MAPPING_OK) {
        (void)bitmap_set_range(&g_window_bitmap, first, range.pages);
        g_views[slot] = (owned_view_t){
            .view = {{++g_generation, slot, 1}, (void *)(uintptr_t)(DEVICE_WINDOW_BASE + first * PAGE_SIZE + range.offset), physical, bytes},
            .range = range, .first_page = first, .flags = attributes, .source = source,
            .cache = cache, .state = VIEW_PREPARING, .origin = origin, .pinned = origin == MMIO_ACPI_RESET};
    }
    spin_unlock_irqrestore(&g_view_lock, locked);
    if (status != MAPPING_OK) { leave(saved); return status; }
#ifdef HOBBYOS_SELFTEST
    g_cache_current = (cache_observation_t){.view=g_views[slot].view, .plan=plan,
        .virtual_first=DEVICE_WINDOW_BASE+first*PAGE_SIZE, .physical_first=range.first,
        .pages=range.pages, .origin=origin, .selection=cache, .sealed=g_cache_history.sealed};
#endif
    uint64_t retired_generation = 0, installed_generation = 0;
    /* The seal follows the all-CPU boot barrier on the identity-free root.
     * Window parents are permanent; installation rejects every nonzero leaf.
     * The bitmap exposes only never-used VAs or VAs whose removal completed on
     * every CPU. Failed removals retain their bits/owner forever. Thus this is
     * exclusively P=0 -> P=1, for which x86 needs no new invalidation (Intel
     * SDM 3A 5.10.4.3, including its prior P=1 -> P=0 proviso).
     * Keep the conservative protocol before that seal. No pointer escapes
     * until cache maintenance, when required by physical history, completes. */
    bool fresh = g_bootstrap_closed && g_cache_history.sealed;
    if (fresh && !paging_low_half_empty()) status = MAPPING_QUARANTINED;
    if (!fresh && origin && (!paging_owned_withdraw_identity(range.first, range.pages * PAGE_SIZE) ||
                   !flush(range.first, range.pages * PAGE_SIZE, &retired_generation))) status = MAPPING_QUARANTINED;
    if (status == MAPPING_OK && !paging_owned_install(first, range.first, range.pages, attributes))
        status = MAPPING_QUARANTINED;
    if (status == MAPPING_OK && ((!fresh && !flush(DEVICE_WINDOW_BASE + first * PAGE_SIZE, range.pages * PAGE_SIZE, &installed_generation)) ||
        (origin && !maintain(&range, DEVICE_WINDOW_BASE + first * PAGE_SIZE, &plan,
                             cache == CACHE_WRITE_BACK)))) status = MAPPING_QUARANTINED;
    locked = spin_lock_irqsave(&g_view_lock);
    g_views[slot].state = status == MAPPING_OK ? VIEW_LIVE : VIEW_QUARANTINED;
    if (status == MAPPING_OK) *out = g_views[slot].view;
    spin_unlock_irqrestore(&g_view_lock, locked);
#ifdef HOBBYOS_SELFTEST
    /* Serialized admission owns this append. Published records are immutable;
     * printing happens only later, outside maintenance and IRQ callbacks. */
    if (origin) {
        g_cache_current.retired_generation = retired_generation;
        g_cache_current.installed_generation = installed_generation;
        g_cache_current.status = status;
        uint32_t index = g_cache_observation_count;
        if (index == CACHE_OBSERVATION_CAPACITY)
            __atomic_store_n(&g_cache_observation_overflow, true, __ATOMIC_RELEASE);
        else {
            g_cache_observations[index] = g_cache_current;
            __atomic_store_n(&g_cache_observation_count, index+1, __ATOMIC_RELEASE);
        }
    }
#endif
    leave(saved);
    return status;
}

mapping_status_t mmio_mapping_acquire(const mmio_origin_t *origin,
    cache_attribute_t cache, mapping_view_t *out)
{
    mapping_range_t range;
    uint64_t selection;
    if (!origin || origin->kind < MMIO_FRAMEBUFFER || origin->kind > MMIO_PM1_STATUS_B ||
        (terminal_word(origin->kind) && (cache != CACHE_UNCACHEABLE ||
            origin->bytes != 2 || (origin->physical & 1))) ||
        (terminal_byte(origin->kind) && (cache != CACHE_UNCACHEABLE || origin->bytes != 1)) ||
        cache == CACHE_WRITE_BACK || !cache_attribute_encode(cpu_policy_get(), cache, CACHE_LEAF_4K, &selection) ||
        !mapping_range_checked(origin->physical, origin->bytes, &range) ||
        !physical_device_extent_allowed(range.first, range.pages * PAGE_SIZE)) return MAPPING_INVALID;
    if (!mmio_origin_valid(origin)) return MAPPING_INVALID;
    return acquire(origin->physical, origin->bytes, PAGE_PRESENT | PAGE_RW | selection,
                   cache, origin->kind, origin->source, false, out);
}

bool mmio_mapping_pin_pm1(const mapping_handle_t handles[4], unsigned mask)
{
    if (!handles || !mask || mask > 15u) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    uint64_t source = 0;
    bool ok = true;
    for (unsigned i = 0; ok && i < 4; ++i) {
        if (!(mask & (1u << i))) continue;
        mapping_handle_t h = handles[i];
        if (h.domain != 1 || h.slot >= OWNED_MAPPING_CAPACITY) { ok = false; break; }
        const owned_view_t *v = &g_views[h.slot];
        ok = v->state == VIEW_LIVE && !v->pinned && v->source &&
             (!source || source == v->source) && v->origin == MMIO_PM1_CONTROL_A + i &&
             v->view.handle.generation == h.generation;
        source = v->source;
    }
    if (ok)
        for (unsigned i = 0; i < 4; ++i)
            if (mask & (1u << i)) g_views[handles[i].slot].pinned = true;
    spin_unlock_irqrestore(&g_view_lock, flags);
    return ok;
}

bool mmio_mapping_pin_sleep_byte(mapping_handle_t handle, mmio_origin_kind_t kind)
{
    if (handle.domain != 1 || handle.slot >= OWNED_MAPPING_CAPACITY ||
        (kind != MMIO_ACPI_SLEEP_CONTROL && kind != MMIO_ACPI_SLEEP_STATUS)) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    owned_view_t *v = &g_views[handle.slot];
    bool ok = v->state == VIEW_LIVE && !v->pinned && v->origin == kind &&
              v->view.handle.generation == handle.generation;
    if (ok) v->pinned = true;
    spin_unlock_irqrestore(&g_view_lock, flags);
    return ok;
}

bool mmio_mapping_pin_sleep_pair(mapping_handle_t control, mapping_handle_t status)
{
    if (control.domain != 1 || status.domain != 1 ||
        control.slot >= OWNED_MAPPING_CAPACITY || status.slot >= OWNED_MAPPING_CAPACITY)
        return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    owned_view_t *c = &g_views[control.slot], *s = &g_views[status.slot];
    bool ok = c->state == VIEW_LIVE && s->state == VIEW_LIVE && !c->pinned && !s->pinned &&
              c->view.handle.generation == control.generation &&
              s->view.handle.generation == status.generation &&
              c->origin == MMIO_ACPI_SLEEP_CONTROL && s->origin == MMIO_ACPI_SLEEP_STATUS &&
              c->source == s->source && c->view.physical != s->view.physical;
    if (ok) c->pinned = s->pinned = true;
    spin_unlock_irqrestore(&g_view_lock, flags);
    return ok;
}

#if defined(HOBBYOS_SELFTEST) && defined(HOBBYOS_FRAMEBUFFER_REFERENCE)
mapping_status_t mmio_framebuffer_reference(const mmio_origin_t *origin, mapping_view_t *out)
{
    if (!origin || origin->kind!=MMIO_FRAMEBUFFER || !mmio_origin_valid(origin)) return MAPPING_INVALID;
    return acquire(origin->physical, origin->bytes, PAGE_PRESENT|PAGE_RW|PAGE_PAT,
                   CACHE_WRITE_BACK, origin->kind, origin->source, false, out);
}
#endif

mapping_status_t firmware_mapping_acquire(uint64_t physical, size_t bytes, mapping_view_t *out)
{
    mapping_range_t range;
    if (!mapping_range_checked(physical, bytes, &range) ||
        !physical_provenance_range(range.first, range.pages * PAGE_SIZE, PHYSICAL_FIRMWARE)) return MAPPING_INVALID;
    return acquire(physical, bytes, PAGE_PRESENT, CACHE_WRITE_BACK, 0, physical, true, out);
}

mapping_status_t owned_mapping_release(mapping_handle_t handle)
{
    IRQ_LATENCY_SCOPE_MASK((UINT64_C(1) << IRQ_PATH_MAPPING) | (UINT64_C(1) << IRQ_PATH_UNMAP));
    if (!handle.generation || handle.domain != 1 || handle.slot >= OWNED_MAPPING_CAPACITY) return MAPPING_STALE;
    irq_flags_t saved;
    mapping_status_t status = enter(&saved);
    if (status != MAPPING_OK) return status;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    owned_view_t view = g_views[handle.slot];
    if (view.view.handle.generation != handle.generation || view.state == VIEW_FREE)
        status = MAPPING_STALE;
    else if (view.state != VIEW_LIVE) status = MAPPING_QUARANTINED;
    /* The terminal CPU cannot retake the mapping lock after peers park. */
    else if (view.pinned) status = MAPPING_BUSY;
    else g_views[handle.slot].state = VIEW_RETIRED;
    spin_unlock_irqrestore(&g_view_lock, flags);
    if (status != MAPPING_OK) { leave(saved); return status; }
    if (!paging_owned_remove(view.first_page, view.range.first, view.range.pages, view.flags) ||
        !flush(DEVICE_WINDOW_BASE + view.first_page * PAGE_SIZE, view.range.pages * PAGE_SIZE, NULL))
        status = MAPPING_QUARANTINED;
    flags = spin_lock_irqsave(&g_view_lock);
    if (status == MAPPING_OK) {
#ifdef HOBBYOS_SELFTEST
        if (g_probe_reservation.generation == handle.generation && g_probe_reservation.slot == handle.slot)
            g_views[handle.slot].state = VIEW_TEST_RETIRED;
        else
#endif
        {
            (void)bitmap_clear_range(&g_window_bitmap, view.first_page, view.range.pages);
            g_views[handle.slot].state = VIEW_FREE;
        }
    } else g_views[handle.slot].state = VIEW_QUARANTINED;
    spin_unlock_irqrestore(&g_view_lock, flags);
    leave(saved);
    return status;
}

bool owned_mapping_subview(mapping_handle_t handle, size_t offset, size_t bytes, void **cpu)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_MAPPING);
    if (!cpu || !bytes || !handle.generation || handle.domain != 1 || handle.slot >= OWNED_MAPPING_CAPACITY) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    const owned_view_t *v = &g_views[handle.slot];
    bool ok = v->state == VIEW_LIVE && v->view.handle.generation == handle.generation &&
              offset < v->view.bytes && bytes <= v->view.bytes - offset;
    if (ok) *cpu = (uint8_t *)v->view.cpu + offset;
    spin_unlock_irqrestore(&g_view_lock, flags);
    return ok;
}

bool owned_mapping_physical(const void *cpu, size_t bytes, uint64_t *physical)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_MAPPING);
    if (!cpu || !bytes || !physical) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    bool ok = false;
    for (unsigned i = 0; i < OWNED_MAPPING_CAPACITY; ++i) {
        const owned_view_t *v = &g_views[i];
        uint64_t offset = (uintptr_t)cpu - (uintptr_t)v->view.cpu;
        if (v->state == VIEW_LIVE && (uintptr_t)cpu >= (uintptr_t)v->view.cpu &&
            offset < v->view.bytes && bytes <= v->view.bytes - offset) {
            *physical = v->view.physical + offset; ok = true; break;
        }
    }
    spin_unlock_irqrestore(&g_view_lock, flags);
    return ok;
}

bool owned_mapping_device_view(uint64_t physical, size_t bytes, mapping_view_t *out)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_MAPPING);
    if (!out || !bytes) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_view_lock);
    bool ok = false;
    for (unsigned i = 0; i < OWNED_MAPPING_CAPACITY; ++i) {
        const owned_view_t *v = &g_views[i];
        uint64_t offset = physical - v->view.physical;
        if (v->state == VIEW_LIVE && v->origin && physical >= v->view.physical &&
            offset < v->view.bytes && bytes <= v->view.bytes - offset) {
            *out = v->view;
            out->cpu = (uint8_t *)v->view.cpu + offset;
            out->physical = physical; out->bytes = bytes; ok = true; break;
        }
    }
    spin_unlock_irqrestore(&g_view_lock, flags);
    return ok;
}

#ifdef HOBBYOS_SELFTEST
mapping_status_t owned_mapping_stress_buffer(const dma_buffer_t *buffer, mapping_view_t *out)
{
    dma_buffer_t actual; uint64_t address;
    if (!buffer || !out || !buffer->cpu || !buffer->requested_bytes ||
        !dma_buffer_lookup(buffer->cpu, buffer->requested_bytes, &actual, &address) ||
        actual.handle.domain != buffer->handle.domain ||
        actual.handle.generation != buffer->handle.generation || actual.handle.slot != buffer->handle.slot ||
        address != buffer->device_address) return MAPPING_INVALID;
    return acquire(address, buffer->requested_bytes, PAGE_PRESENT|PAGE_RW,
                   CACHE_WRITE_BACK, 0, address, false, out);
}

mapping_status_t owned_mapping_test_buffer(const dma_buffer_t *buffer, mapping_view_t *out)
{
    dma_buffer_t actual; uint64_t address;
    if (!buffer || !out || !buffer->cpu || !buffer->requested_bytes || g_probe_reservation.generation ||
        !dma_buffer_lookup(buffer->cpu, buffer->requested_bytes, &actual, &address) ||
        actual.handle.generation != buffer->handle.generation || actual.handle.slot != buffer->handle.slot ||
        address != buffer->device_address) return MAPPING_INVALID;
    mapping_view_t view;
    mapping_status_t status=acquire(address, buffer->requested_bytes, PAGE_PRESENT|PAGE_RW,
                                    CACHE_WRITE_BACK, 0, address, false, &view);
    if(status==MAPPING_OK) { g_probe_reservation=view.handle; *out=view; }
    return status;
}
bool owned_mapping_test_finish(mapping_handle_t handle)
{
    IRQ_LATENCY_SCOPE(IRQ_PATH_MAPPING);
    irq_flags_t flags=spin_lock_irqsave(&g_view_lock);
    bool ok=handle.domain==1 && handle.slot<OWNED_MAPPING_CAPACITY &&
        handle.generation && g_probe_reservation.generation==handle.generation &&
        g_probe_reservation.slot==handle.slot && g_views[handle.slot].state==VIEW_TEST_RETIRED;
    if(ok) {
        owned_view_t *v=&g_views[handle.slot];
        (void)bitmap_clear_range(&g_window_bitmap,v->first_page,v->range.pages);
        v->state=VIEW_FREE; g_probe_reservation=(mapping_handle_t){0};
    }
    spin_unlock_irqrestore(&g_view_lock,flags); return ok;
}
#endif
