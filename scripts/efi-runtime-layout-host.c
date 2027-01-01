/* Replay eight type 5/6/11 extents observed on the i9. The fixture omits the five
 * type 3/4 entries reported by the host. All contents, including the MAT,
 * entry point, page-table frames and stack location, are synthetic. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>
#include "../kernel/src/power/efi_reset.c"

#define DATA_BASE UINT64_C(0x7871f000)
#define CODE_BASE UINT64_C(0x79f1f000)
#define TABLE (DATA_BASE + 0x100)
#define MAT (DATA_BASE + PAGE_SIZE)
#define ENTRY (CODE_BASE + PAGE_SIZE + 0x128)
#define STACK_BASE UINT64_C(0x3000000)
#define ROOT UINT64_C(0x4000000)
#define POOL UINT64_C(0x5000000)
#define HUGE_BYTES UINT64_C(0x200000)

typedef struct {
    uint64_t type, start, pages, attributes;
} extent_t;

static const extent_t layout[] = {
    { 6, DATA_BASE, 0x1800, UINT64_C(0x800000000000000f)},
    { 5, CODE_BASE,   0xe0, UINT64_C(0x800000000000000f)},
    {11, 0xc0000000, 0x10000, UINT64_C(0x8000000000000001)},
    {11, 0xfe000000,    0x11, UINT64_C(0x8000000000000001)},
    {11, 0xfec00000,       1, UINT64_C(0x8000000000000001)},
    {11, 0xfed00000,       1, UINT64_C(0x8000000000000001)},
    {11, 0xfee00000,       1, UINT64_C(0x8000000000000001)},
    {11, 0xff000000,  0x1000, UINT64_C(0x800000000000100d)}
};
enum { REGIONS = sizeof(layout) / sizeof(layout[0]) };

static void check_capture(const char *path)
{
    FILE *in = fopen(path, "r");
    assert(in);
    unsigned next = REGIONS, omitted = 0;
    uint64_t type, start, pages, attr;
    while (fscanf(in, "%" SCNx64, &type) == 1) {
        assert(fscanf(in, "%" SCNx64 "%" SCNx64 "%" SCNx64, &start, &pages, &attr) == 3);
        if (type == 3 || type == 4) {
            ++omitted;
            continue;
        }
        assert(next);
        const extent_t *r = &layout[--next];
        assert(type == r->type && start == r->start && pages == r->pages && attr == r->attributes);
    }
    assert(!next && omitted == 5 && feof(in) && !ferror(in));
    assert(fclose(in) == 0);
}

physical_contract_t g_physical_contract;
static ram_map_plan_t direct;
static PageTable root, pool[TABLE_LIMIT];
static unsigned live, issued, released;
static uint8_t table[136], mat[16 + 4 * 48];

void *pmm_alloc_frame(void)
{
    assert(live < TABLE_LIMIT);
    memset(&pool[live], 0xa5, PAGE_SIZE);
    ++issued;
    return (void *)(uintptr_t)(POOL + live++ * PAGE_SIZE);
}

void pmm_free_frame(void *frame)
{
    assert(live && (uintptr_t)frame == POOL + (live - 1) * PAGE_SIZE);
    --live;
    ++released;
}

uint64_t paging_kernel_root_physical(void) { return ROOT; }

bool physical_image_address_range(uint64_t va, size_t size, uint64_t *pa)
{
    assert(va == (uintptr_t)firmware_stack && size == STACK_BYTES);
    *pa = STACK_BASE;
    return true;
}

bool physical_pointer_range(uint64_t addr, size_t size, physical_kind_t kind, void **out)
{
    assert(kind == PHYSICAL_RAM && size);
    if (addr == TABLE && size <= sizeof(table)) *out = table;
    else if (addr == MAT && size <= sizeof(mat)) *out = mat;
    else if (addr == ROOT && size == PAGE_SIZE) *out = &root;
    else {
        assert(live && addr == POOL + (live - 1) * PAGE_SIZE && size == PAGE_SIZE);
        *out = &pool[live - 1];
    }
    return true;
}

void efi_reset_call(uint64_t root_pa, uint64_t stack, uint64_t entry, uint32_t type)
{
    (void)root_pa; (void)stack; (void)entry; (void)type;
    assert(0 && "layout test must never call firmware");
}

static void descriptor(unsigned i, uint32_t type, uint64_t first, uint64_t pages, uint64_t flags)
{
    EfiMemoryDescriptor d = {.Type = type, .PhysicalStart = first,
                             .NumberOfPages = pages, .Attribute = RUNTIME | flags};
    memcpy(mat + 16 + i * 48, &d, sizeof(d));
}

static void fixture(void)
{
    g_physical_contract.ready = g_physical_contract.identity_retired = true;
    g_physical_contract.direct_map = &direct;
    g_physical_contract.count = REGIONS;
    direct.ready = direct.features.nx = true;
    direct.features.physical_bits = 48;
    direct.count = 2;
    for (unsigned i = 0; i < REGIONS; ++i) {
        const extent_t *r = &layout[i];
        uint64_t end = r->start + r->pages * PAGE_SIZE;
        g_physical_contract.regions[i] =
            (physical_region_t){r->start, end, r->attributes, r->type, 0};
        if (i < 2) direct.intervals[i] = (ram_interval_t){.first = r->start, .end = end};
    }

    runtime_prefix_t h = {.revision = 0x20064, .bytes = sizeof(table), .reset = ENTRY};
    memcpy(&h.signature, "RUNTSERV", 8);
    memcpy(table, &h, sizeof(h));
    h.crc = crc32(0, table, sizeof(table));
    memcpy(table, &h, sizeof(h));
    attributes_header_t head = {2, 4, 48, 0};
    memcpy(mat, &head, sizeof(head));
    descriptor(0, 6, DATA_BASE, 0x1800, EXECUTE_PROTECT);
    descriptor(1, 5, CODE_BASE, 1, READ_ONLY | EXECUTE_PROTECT);
    descriptor(2, 5, CODE_BASE + PAGE_SIZE, 0xde, READ_ONLY);
    descriptor(3, 5, CODE_BASE + 0xdf * PAGE_SIZE, 1, EXECUTE_PROTECT);
}

/* Account for all slots, even high aliases or tables which no legitimate
 * lookup visits. Every private frame must be reachable exactly once. */
static bool seen[TABLE_LIMIT];
static unsigned small, large, device_edges;

static unsigned child_index(uint64_t slot)
{
    uint64_t address = slot & PAGE_ADDR_MASK;
    assert(slot == (address | PAGE_PRESENT | PAGE_RW));
    assert(address >= POOL && address < POOL + live * PAGE_SIZE);
    return (address - POOL) / PAGE_SIZE;
}

static void census(unsigned frame, unsigned level)
{
    assert(frame < live && !seen[frame]);
    seen[frame] = true;
    unsigned entries = 0;
    for (unsigned i = 0; i < 512; ++i) {
        uint64_t slot = pool[frame].entries[i];
        if (!slot) continue;
        assert(slot & PAGE_PRESENT);
        ++entries;
        if (level == 1) {
            ++small;
            if (slot & PAGE_PCD) ++device_edges;
        } else if (slot & PAGE_HUGE) {
            assert(level == 2);
            ++large;
        } else {
            census(child_index(slot), level - 1);
        }
    }
    assert(entries);
}

/* Decode the hardware slots directly, independently of the production
 * encoder. Both ends of every 4 KiB slice must translate byte for byte. */
static void translation(uint64_t va, uint64_t expected_flags)
{
    unsigned frame = 0;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t slot = pool[frame].entries[(va >> shift) & 511];
        if (!slot) {
            assert(!expected_flags);
            return;
        }
        if (shift == 12 || (slot & PAGE_HUGE)) {
            assert(expected_flags && shift == ((expected_flags & PAGE_HUGE) ? 21 : 12));
            uint64_t offset = (UINT64_C(1) << shift) - 1;
            uint64_t physical = slot & PAGE_ADDR_MASK & ~offset;
            assert(slot == (physical | expected_flags));
            assert((physical | (va & offset)) == va);
            return;
        }
        frame = child_index(slot);
    }
    assert(0);
}

static void verify_layout(void)
{
    assert(efi_reset_ready() && runtime.table == TABLE && runtime.entry == ENTRY);
    assert(runtime.kernel == &root && runtime.top == STACK_BASE + 4 * PAGE_SIZE);
    assert(runtime.count == live && issued == live && !released);
    assert(runtime.page[0].physical == POOL && runtime.page[0].view == &pool[0]);
    census(0, 4);
    for (unsigned i = 0; i < live; ++i) assert(seen[i]);
    for (unsigned i = 0; i < 512; ++i) assert(!root.entries[i]);
    assert(large == 136 && small == 6392 && device_edges == 20);

    unsigned pages = 0;
    uint64_t previous_end = 0;
    const extent_t stack = {0, STACK_BASE, 4, 0};
    for (unsigned i = 0; i <= REGIONS; ++i) {
        const extent_t *r = i ? &layout[i - 1] : &stack;
        assert(r->start >= previous_end);
        if (r->start != previous_end) {
            translation(previous_end, 0);
            translation(r->start - 1, 0);
        }
        for (uint64_t j = 0; j < r->pages; ++j) {
            uint64_t va = r->start + j * PAGE_SIZE;
            uint64_t flags = PAGE_PRESENT | PAGE_NX | PAGE_RW;
            if (r->type == 5) {
                if (!j) flags = PAGE_PRESENT | PAGE_NX;
                else if (j < 0xdf) flags = PAGE_PRESENT;
            } else if (r->type == 11) {
                flags |= PAGE_PCD | PAGE_PWT;
                if (r->start == 0xc0000000 || r->start == 0xff000000)
                    flags |= PAGE_HUGE;
            }
            translation(va, flags);
            translation(va + PAGE_SIZE - 1, flags);
            ++pages;
        }
        previous_end = r->start + r->pages * PAGE_SIZE;
    }
    translation(previous_end, 0);
    assert(previous_end == UINT64_C(0x100000000));
    assert(pages == 76024 && pages == small + large * (HUGE_BYTES / PAGE_SIZE));
}

int main(int argc, char **argv)
{
    assert(argc >= 1 && argc <= 3);
    if (argc >= 2) check_capture(argv[1]);
    fixture();
    const char *status = efi_reset_init(TABLE, MAT);
    fprintf(stderr, "EFI_LAYOUT geometry=i9-types-5-6-11 contents=synthetic reason=%s "
                    "frames=%u released=%u\n", status, issued, released);
    if (argc == 3) {
        assert(strcmp(argv[2], "--expect-page-limit") == 0);
        assert(strcmp(status, "runtime-page-limit") == 0);
        assert(!runtime.count && !live && !runtime.entry && issued && issued == released);
        assert(!efi_reset_ready());
        puts("EFI_LAYOUT expected_refusal=runtime-page-limit status=REPRODUCED");
    } else {
        assert(strcmp(status, "ready") == 0);
        verify_layout();
        printf("EFI_LAYOUT regions=%u runtime_pages=76020 stack_pages=4 "
               "leaves_2m=%u leaves_4k=%u mmio_4k=%u status=PASS\n",
               REGIONS, large, small, device_edges);
    }
    return 0;
}
