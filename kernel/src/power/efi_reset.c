#include "efi_reset.h"
#include "../libc/memory.h"
#include "../memory/paging_private.h"
#include "../memory/paging_entry.h"
#include "../memory/physical_internal.h"

/* UEFI x64 physical runtime. The ordinary kernel root never acquires a
 * low mapping. Only the terminal CPU may load the private root. */
#define RUNTIME (UINT64_C(1) << 63)
#define WRITE_BACK 8u
#define UNCACHED 1u
#define READ_PROTECT 0x2000u
#define EXECUTE_PROTECT 0x4000u
#define READ_ONLY 0x20000u
#define TABLE_LIMIT 128u
#define LEAF_LIMIT 49152u
#define DEVICE_BLOCK_BYTES (UINT64_C(1) << 21)
#define STACK_BYTES (4u * PAGE_SIZE)

typedef struct {
    uint64_t signature;
    uint32_t revision, bytes, crc, reserved;
    uint64_t other[10], reset;
} runtime_prefix_t;
_Static_assert(offsetof(runtime_prefix_t, reset) == 104, "UEFI x64 ResetSystem slot");

typedef struct {
    uint64_t physical;
    PageTable *view;
} private_page_t;

static struct {
    private_page_t page[TABLE_LIMIT];
    unsigned count;
    unsigned leaves_4k, leaves_2m;
    uint64_t table, entry, top;
    PageTable *kernel;
} runtime;
static uint8_t firmware_stack[STACK_BYTES] __attribute__((aligned(PAGE_SIZE)));

extern void efi_reset_call(uint64_t root, uint64_t stack, uint64_t entry, uint32_t type);

/* Count descriptors even when firmware is unusable. The protection counts
 * overlap and describe the original map, before optional MAT subdivision.
 * Leaf counts exclude the separate kernel-owned call stack. */
efi_reset_summary_t efi_reset_summary(void)
{
    const physical_contract_t *c = &g_physical_contract;
    efi_reset_summary_t s = {0};
    if (!c->ready) return s;
    s.regions = c->count;
    for (unsigned i = 0; i < c->count; ++i) {
        const physical_region_t *r = &c->regions[i];
        s.read_protected += !!(r->attributes & READ_PROTECT);
        s.read_only += !!(r->attributes & READ_ONLY);
        s.execute_protected += !!(r->attributes & EXECUTE_PROTECT);
        if (!(r->attributes & RUNTIME)) continue;
        ++s.requested;
        switch (r->type) {
        case EFI_RUNTIME_SERVICES_CODE: ++s.code; break;
        case EFI_RUNTIME_SERVICES_DATA: ++s.data; break;
        case EFI_MEMORY_MAPPED_IO: ++s.device; break;
        default: ++s.other; break;
        }
    }
    s.leaves_4k = runtime.leaves_4k;
    s.leaves_2m = runtime.leaves_2m;
    return s;
}

static uint32_t table_crc(const uint8_t *p, unsigned length)
{
    uint32_t crc = UINT32_MAX;
    for (unsigned i = 0; i < length; ++i) {
        if (i < 16 || i >= 20) crc ^= p[i];
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* Contract regions are sorted, non-overlapping, and already checked for
 * arithmetic overflow. Never inspect an unclassified firmware pointer. */
static bool covered(const physical_contract_t *c, uint64_t start, unsigned len, uint32_t type)
{
    if (!start || !len || start >= (UINT64_C(1) << 47) - len) return false;
    uint64_t end = start + len;
    for (unsigned i = 0; i < c->count; ++i) {
        const physical_region_t *r = &c->regions[i];
        if (r->end <= start) continue;
        if (r->first > start || r->type != type || !(r->attributes & RUNTIME) ||
            (r->attributes & READ_PROTECT)) return false;
        if (r->end >= end) return true;
        start = r->end;
    }
    return false;
}

/* Only diagnose the ResetSystem slot after verifying the entire table.
 * A bad checksum must not look like a service omitted by the firmware. */
static const char *validated_entry(const physical_contract_t *c, uint64_t table, uint64_t *entry)
{
    void *p;
    if ((table & 7) || !covered(c, table, sizeof(runtime_prefix_t), EFI_RUNTIME_SERVICES_DATA) ||
        !physical_pointer_range(table, sizeof(runtime_prefix_t), PHYSICAL_RAM, &p))
        return "invalid-table";
    runtime_prefix_t header;
    memcpy(&header, p, sizeof(header));
    if (header.signature != UINT64_C(0x56524553544e5552) || !header.revision ||
        header.reserved || header.bytes < sizeof(header) || header.bytes > PAGE_SIZE ||
        !covered(c, table, header.bytes, EFI_RUNTIME_SERVICES_DATA) ||
        !physical_pointer_range(table, header.bytes, PHYSICAL_RAM, &p) ||
        table_crc(p, header.bytes) != header.crc || memcmp(&header, p, sizeof(header)))
        return "invalid-table";
    if (!header.reset) return "runtime-entry-null";
    if (!covered(c, header.reset, 1, EFI_RUNTIME_SERVICES_CODE))
        return "runtime-entry-range";
    *entry = header.reset;
    return NULL;
}

static private_page_t *new_page(void)
{
    if (runtime.count == TABLE_LIMIT) return NULL;
    void *frame = pmm_alloc_frame(), *view;
    if (!frame) return NULL;
    if (!physical_pointer_range((uintptr_t)frame, PAGE_SIZE, PHYSICAL_RAM, &view)) {
        pmm_free_frame(frame);
        return NULL;
    }
    private_page_t *page = &runtime.page[runtime.count++];
    *page = (private_page_t){(uintptr_t)frame, view};
    memset(view, 0, PAGE_SIZE);
    return page;
}

/* A 2 MiB leaf is only for a complete aligned block of UC, NX device
 * space. The caller clips to a single descriptor. Never descend through
 * an existing leaf, even if its address happens to match a table frame. */
static bool map_page(const ram_features_t *f, uint64_t address, bool writable,
                     bool executable, bool device, unsigned leaf)
{
    PageTable *node = runtime.page[0].view;
    if (address < PAGE_SIZE || address >= (UINT64_C(1) << 47)) return false;
    if ((leaf != 1 && (leaf != 2 || !device)) || (device && executable)) return false;
    for (unsigned level = 4; level > leaf; --level) {
        PageEntry *slot = &node->entries[(address >> (12 + 9 * (level - 1))) & 511u];
        if (!*slot) {
            private_page_t *child = new_page();
            if (!child || !paging_entry_encode(f, level, false, child->physical, 0,
                                                true, false, slot)) return false;
            node = child->view;
        } else {
            if (*slot & PAGE_HUGE) return false;
            unsigned i = 1;
            while (i < runtime.count && runtime.page[i].physical != (*slot & PAGE_ADDR_MASK)) ++i;
            if (i == runtime.count) return false;
            node = runtime.page[i].view;
        }
    }
    PageEntry *slot = &node->entries[(address >> (leaf == 2 ? 21 : 12)) & 511u];
    return !*slot && paging_entry_encode(f, leaf, true, address, device ? PAGE_PCD | PAGE_PWT : 0,
                                         writable, !executable, slot);
}

/* The coarse memory map can classify writable firmware data as code.
 * UEFI 4.6.3 describes the actual protections of its page-sized subranges.
 * Parse this optional table once, before any call into firmware. */
typedef struct { uint32_t version, count, stride, flags; } attributes_header_t;
typedef struct {
    const uint8_t *next;
    uint32_t left, stride;
} attributes_cursor_t;

static bool attribute_source(const physical_contract_t *c, uint64_t address, unsigned bytes)
{
    if (address < PAGE_SIZE || address >= (UINT64_C(1) << 47) - bytes) return false;
    uint64_t end = address + bytes;
    for (unsigned i = 0; i < c->count; ++i) {
        const physical_region_t *r = &c->regions[i];
        if (r->end <= address) continue;
        if (r->first > address || (r->attributes & READ_PROTECT) ||
            !firmware_storage_type(r->type)) return false;
        if (r->end >= end) return true;
        address = r->end;
    }
    return false;
}

static bool attributes_open(const physical_contract_t *c, uint64_t address, attributes_cursor_t *a)
{
    if (!address) return true;
    void *p;
    if ((address & 7u) || !attribute_source(c, address, sizeof(attributes_header_t)) ||
        !physical_pointer_range(address, sizeof(attributes_header_t), PHYSICAL_RAM, &p))
        return false;
    attributes_header_t h;
    memcpy(&h, p, sizeof(h));
    if ((h.version != 1 && h.version != 2) || (h.flags & ~1u) || !h.count ||
        h.count > 4096 || h.stride < sizeof(EfiMemoryDescriptor) ||
        h.stride > 256 || h.stride % 8) return false;
    unsigned bytes = sizeof(h) + h.count * h.stride;
    if (!attribute_source(c, address, bytes) ||
        !physical_pointer_range(address, bytes, PHYSICAL_RAM, &p) ||
        memcmp(&h, p, sizeof(h))) return false;
    *a = (attributes_cursor_t){(const uint8_t *)p + sizeof(h), h.count, h.stride};
    return true;
}

/* The MAT stride is independent of GetMemoryMap. Read just the common
 * prefix once so that the same values drive validation and mapping.
 * UEFI 4.6.3 reserves other descriptor types for future uses. */
static bool attributes_next(attributes_cursor_t *a, EfiMemoryDescriptor *d)
{
    while (a->left) {
        memcpy(d, a->next, sizeof(*d));
        --a->left;
        a->next += a->stride;
        if (d->Type == EFI_RUNTIME_SERVICES_CODE || d->Type == EFI_RUNTIME_SERVICES_DATA)
            return true;
    }
    return false;
}

/* Report the first failed invariant while the terminal is still available.
 * A null result means that the complete private mapping is ready. */
static const char *map_runtime(const physical_contract_t *c, attributes_cursor_t *a, uint64_t entry)
{
    const ram_map_plan_t *map = c->direct_map;
    unsigned leaves = LEAF_LIMIT;
    const char *entry_failure = "runtime-entry-permission";
    bool has_mat = a->left != 0;
    EfiMemoryDescriptor d;
    bool pending = attributes_next(a, &d);
    for (unsigned i = 0; i < c->count; ++i) {
        const physical_region_t *r = &c->regions[i];
        bool code = r->type == EFI_RUNTIME_SERVICES_CODE;
        bool data = r->type == EFI_RUNTIME_SERVICES_DATA;
        bool device = r->type == EFI_MEMORY_MAPPED_IO;
        uint64_t attr = r->attributes;
        if (!(attr & RUNTIME)) {
            if (code || data) return "runtime-flag";
            continue;
        }
        uint64_t bytes = r->end - r->first;
        if (attr & READ_PROTECT) return "runtime-read-protect";
        if (!code && !data && !device) return "runtime-type";
        if (device) {
            if (!(attr & UNCACHED)) return "runtime-device-cache";
            if (r->first < map->framebuffer.end && r->end > map->framebuffer.first)
                return "runtime-framebuffer";
        } else {
            if (!(attr & WRITE_BACK)) return "runtime-ram-cache";
            if (!ram_map_contains(map, r->first, bytes)) return "runtime-ram-range";
        }

        bool split = pending && d.PhysicalStart < r->end;
        for (uint64_t at = r->first; at < r->end;) {
            uint64_t end = r->end;
            uint64_t protection = attr;
            if (split) {
                if (!pending || d.PhysicalStart != at) return "attributes-coverage";
                if (d.Type != r->type) return "attributes-type";
                if (!d.NumberOfPages || d.NumberOfPages > (r->end - at) / PAGE_SIZE)
                    return "attributes-length";
                if (!(d.Attribute & RUNTIME) ||
                    (d.Attribute & ~(RUNTIME | READ_ONLY | EXECUTE_PROTECT)))
                    return "attributes-flags";
                protection |= d.Attribute;
                end = at + d.NumberOfPages * PAGE_SIZE;
                pending = attributes_next(a, &d);
            }
            /* Unclassified padding in a mixed code region is read-only
             * and NX. In particular it cannot contain ResetSystem. */
            bool executable = code && (protection & READ_ONLY) &&
                              !(protection & EXECUTE_PROTECT);
            bool writable = !(protection & READ_ONLY) &&
                            (!code || (protection & EXECUTE_PROTECT));
            if (entry >= at && entry < end) {
                if (executable) entry_failure = NULL;
                else if (!(protection & EXECUTE_PROTECT))
                    entry_failure = has_mat ? "runtime-entry-no-ro" : "runtime-entry-no-mat";
            }
            while (at < end) {
                bool large = device && !(at & (DEVICE_BLOCK_BYTES - 1)) &&
                             end - at >= DEVICE_BLOCK_BYTES;
                if (!leaves) return "runtime-leaf-limit";
                --leaves;
                if (!map_page(&map->features, at, writable, executable, device, large ? 2 : 1))
                    return "runtime-page-table";
                if (large) ++runtime.leaves_2m;
                else ++runtime.leaves_4k;
                at += large ? DEVICE_BLOCK_BYTES : PAGE_SIZE;
            }
        }
    }
    if (pending) return "attributes-outside";
    if (entry_failure) return entry_failure;
    uint64_t stack;
    if (!physical_image_address_range((uintptr_t)firmware_stack, STACK_BYTES, &stack))
        return "runtime-stack-address";
    for (unsigned pos = 0; pos < STACK_BYTES; pos += PAGE_SIZE)
        if (!map_page(&map->features, stack + pos, true, false, false, 1))
            return "runtime-stack-map";
    runtime.top = stack + STACK_BYTES;
    return NULL;
}

const char *efi_reset_init(uint64_t table, uint64_t attributes)
{
    const physical_contract_t *c = &g_physical_contract;
    if (runtime.count) return "already-prepared";
    if (!table) return "unavailable";
    if (!c->ready || !c->identity_retired || !c->direct_map || !c->direct_map->features.nx)
        return "address-space";
    uint64_t entry;
    const char *failure = validated_entry(c, table, &entry);
    if (failure) return failure;
    void *root;
    if (!physical_pointer_range(paging_kernel_root_physical(), PAGE_SIZE, PHYSICAL_RAM, &root))
        return "kernel-root";
    /* These private frames live for the lifetime of the kernel. No allocation
     * or page-table construction occurs during a power transition. */
    attributes_cursor_t cursor = {0};
    if (!attributes_open(c, attributes, &cursor)) return "invalid-attributes";
    failure = new_page() ? map_runtime(c, &cursor, entry) : "runtime-root";
    if (failure) {
        while (runtime.count)
            pmm_free_frame((void *)(uintptr_t)runtime.page[--runtime.count].physical);
        memset(&runtime, 0, sizeof(runtime));
        return failure;
    }
    runtime.kernel = root;
    runtime.table = table;
    runtime.entry = entry;
    return "ready";
}

bool efi_reset_ready(void)
{
    uint64_t entry;
    return runtime.entry && !validated_entry(&g_physical_contract, runtime.table, &entry) &&
           entry == runtime.entry;
}

void efi_reset_invoke(efi_reset_kind_t kind)
{
    if (kind != EFI_RESET_COLD && kind != EFI_RESET_WARM && kind != EFI_RESET_SHUTDOWN)
        return;
    /* All peers are parked. Snapshot the final high mappings, including
     * exception handlers and the caller's stack if firmware returns. */
    if (!efi_reset_ready()) return;
    PageTable *root = runtime.page[0].view;
    for (unsigned i = 256; i < 512; ++i)
        root->entries[i] = runtime.kernel->entries[i];
    efi_reset_call(runtime.page[0].physical, runtime.top, runtime.entry, (uint32_t)kind);
}
