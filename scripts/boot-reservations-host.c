/* Exercise the actual EFI adapter, PMM initialization and direct-map change.
 * Physical backing, IRQ/lock operations and serial output are hosted. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../kernel/src/acpi/acpi.h"
#include "../kernel/src/memory/pmem.c"

#define FRAME(n) ((uint64_t)(n) * PAGE_SIZE)
#define HIGH 1048576u
#define FB (FRAME(279) + 64)
#define ARRAY_COUNT(a) (sizeof(a) / sizeof((a)[0]))

static unsigned char handoff[14 * PAGE_SIZE], original[sizeof(handoff)];
static unsigned char *bitmap_bytes;
static unsigned bitmap_pages, span;
static bool taken[HIGH + 9];
static irq_flags_t flags = 0x202;

void spinlock_init(spinlock_t *lock)
{ assert(lock == &g_pmm_lock && !lock->word); }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(lock == &g_pmm_lock && !lock->word && flags == 0x202);
    lock->word = SPINLOCK_HELD;
    flags = 2;
    return 0x202;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t saved)
{
    assert(lock == &g_pmm_lock && lock->word == SPINLOCK_HELD && flags == 2 && saved == 0x202);
    lock->word = 0;
    flags = saved;
}
void kpanic(const char *message)
{ fprintf(stderr, "PMM panic: %s\n", message); abort(); }
int ksnprintf(char *dst, size_t size, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int result = vsnprintf(dst, size, fmt, args);
    va_end(args);
    return result;
}
void serial_write_all(const char *line)
{ assert(line && !strstr(line, "FORMAT_ERROR") && !strstr(line, "CRITICAL")); }

const void *physical_host_backing(uint64_t address, size_t bytes)
{
    assert(address >= FRAME(256) && address < FRAME(270) && bytes <= FRAME(270) - address);
    return handoff + (address - FRAME(256));
}
static void put(uint64_t address, const void *value, size_t bytes)
{ memcpy((void *)physical_host_backing(address, bytes), value, bytes); }

/* Require both real translations before substituting a dereferenceable buffer.
 * Move it on publication to make a stale identity pointer observable. */
bool __real_physical_pointer_range(uint64_t, size_t, physical_kind_t, void **);
bool __wrap_physical_pointer_range(uint64_t address, size_t size, physical_kind_t kind, void **out)
{
    assert(!bitmap_bytes && address == FRAME(300) && size == FRAME(bitmap_pages) && kind == PHYSICAL_RAM);
    assert(__real_physical_pointer_range(address, size, kind, out) && (uintptr_t)*out == address);
    bitmap_bytes = aligned_alloc(PAGE_SIZE, size);
    assert(bitmap_bytes);
    memset(bitmap_bytes, 0xa5, size);
    *out = bitmap_bytes;
    return true;
}
bool __real_ram_map_pointer(const ram_map_plan_t *, uint64_t, uint64_t, uint64_t *);
bool __wrap_ram_map_pointer(const ram_map_plan_t *plan, uint64_t address, uint64_t size, uint64_t *out)
{
    assert(bitmap_bytes && address == FRAME(300) && size == FRAME(bitmap_pages));
    assert(__real_ram_map_pointer(plan, address, size, out) && *out == RAM_DIRECT_BASE + address);
    unsigned char *next = aligned_alloc(PAGE_SIZE, size);
    assert(next);
    memcpy(next, bitmap_bytes, size);
    free(bitmap_bytes);
    bitmap_bytes = next;
    *out = (uintptr_t)next;
    return true;
}

static BootInfo *prepare(unsigned stride, bool high)
{
    /* The two contiguous conventional descriptors are distinct. The distant
     * reserved descriptor must not enlarge installed RAM or bitmap coverage. */
    const struct { unsigned type, frame, count; } areas[] = {
        {EFI_CONVENTIONAL_MEMORY, 0, 256}, {EFI_LOADER_DATA, 256, 13},
        {EFI_ACPI_RECLAIM_MEMORY, 269, 1}, {EFI_CONVENTIONAL_MEMORY, 270, 7},
        {EFI_RESERVED_MEMORY_TYPE, 277, 2}, {EFI_MEMORY_MAPPED_IO, 279, 2},
        {EFI_CONVENTIONAL_MEMORY, 281, 1}, {EFI_ACPI_MEMORY_NVS, 282, 1},
        {EFI_ACPI_RECLAIM_MEMORY, 283, 1}, {EFI_LOADER_CODE, 284, 1},
        {EFI_BOOT_SERVICES_CODE, 285, 1}, {EFI_BOOT_SERVICES_DATA, 286, 1},
        {EFI_RUNTIME_SERVICES_CODE, 287, 1}, {EFI_RUNTIME_SERVICES_DATA, 288, 1},
        {EFI_UNUSABLE_MEMORY, 289, 1}, {EFI_CONVENTIONAL_MEMORY, 300, 76},
        {EFI_CONVENTIONAL_MEMORY, 376, 4}, {EFI_ACPI_RECLAIM_MEMORY, 380, 10},
        {EFI_CONVENTIONAL_MEMORY, 390, 3}, {EFI_LOADER_DATA, 508, 8},
        {EFI_CONVENTIONAL_MEMORY, 516, 3}, {EFI_RESERVED_MEMORY_TYPE, 0xff0000, 17},
        {EFI_CONVENTIONAL_MEMORY, HIGH, 3}, {EFI_ACPI_MEMORY_NVS, HIGH + 3, 1},
        {EFI_CONVENTIONAL_MEMORY, HIGH + 4, 5}
    };
    unsigned count = ARRAY_COUNT(areas) - (high ? 0 : 3);
    MemoryMap map = {.Base=(void *)0x103000, .Size=stride*count, .DescriptorSize=stride};
    BootInfo raw = {.header=HOBBYOS_BOOT_HEADER_INIT, .memory_map=(void *)0x102000,
        .framebuffer=(void *)0x105000, .font=(void *)0x106000, .logo=(void *)0x109000,
        .rsdp=(void *)0x10d010};
    Framebuffer fb = {.BaseAddress=(void *)FB, .BufferSize=PAGE_SIZE,
        .Width=16, .Height=16, .PixelsPerScanLine=16};
    Psf1_Font font = {.psf_header=(void *)(0x106000 + sizeof(font)), .glyph_buffer=(void *)0x107000};
    Psf1_Header header = {.magic={0x36,0x04}, .mode=1, .charsize=16};
    SimpleImage logo = {.Width=16, .Height=16, .Size=1024, .PixelBuffer=(void *)0x10a000};
    AcpiRsdp rsdp = {.revision=2, .length=sizeof(AcpiRsdp)};
    memset(handoff, 0xa5, sizeof(handoff));
    put(0x101000, &raw, sizeof(raw));
    put((uintptr_t)raw.memory_map, &map, sizeof(map));
    assert(map.Size <= 2 * PAGE_SIZE);
    for (unsigned i = 0; i < count; ++i) {
        unsigned j = stride == 48 ? count - i - 1 : i;
        EfiMemoryDescriptor d = {.Type=areas[j].type, .PhysicalStart=FRAME(areas[j].frame),
                                  .NumberOfPages=areas[j].count};
        put((uintptr_t)map.Base + i * stride, &d, sizeof(d));
    }
    put((uintptr_t)raw.framebuffer, &fb, sizeof(fb));
    put((uintptr_t)raw.font, &font, sizeof(font));
    put((uintptr_t)font.psf_header, &header, sizeof(header));
    put((uintptr_t)raw.logo, &logo, sizeof(logo));
    put((uintptr_t)raw.rsdp, &rsdp, sizeof(rsdp));
    memcpy(original, handoff, sizeof(original));
    BootInfo *view = NULL;
    if (!physical_boot_adapt(0x101000, &view)) kpanic(physical_boot_error());
    assert(view && view->memory_map->DescriptorSize == stride);
    return view;
}

/* Literal oracle, independent of the kernel's EFI classification and bit APIs. */
static bool eligible(unsigned page)
{
    return (page >= 270 && page < 277) || page == 281 ||
           (page >= 300 + bitmap_pages && page < 380) ||
           (page >= 390 && page < 393) || (page >= 516 && page < 519) ||
           (page >= HIGH && page < span && page != HIGH + 3);
}

static void check(bool direct, bool exhausted)
{
    const bool high = span > HIGH;
    unsigned limit = high && !direct ? HIGH : span;
    unsigned hidden = high && !direct ? 8 : 0;
    unsigned available = (high ? 37 : 93) - hidden;
    unsigned clients = exhausted ? available : 0;
    PmmReachability r;
    assert(pmm_validate_integrity() && pmm_get_reachability(&r));
    assert(r.minimum == FRAME(256) && r.represented_frames == span && r.ceiling == FRAME(limit));
    assert(r.bitmap_physical == FRAME(300) && r.bitmap_bytes == FRAME(bitmap_pages));
    assert(r.eligible_frames == available && r.eligible_free_frames == available - clients);
    assert(r.above_ceiling_free_frames == hidden && r.free_frames == available - clients + hidden);
    assert(!r.cached_frames && r.client_frames == clients && pmm_get_free_memory() == FRAME(r.free_frames));
    assert(pmm_get_total_memory() == FRAME(high ? 398 : 389) && pmm_physical_span() == FRAME(span));
    assert(g_bitmap.buffer == bitmap_bytes && g_reserved_bitmap.buffer == bitmap_bytes + (span + 7) / 8);
    for (unsigned i = 0; i < span; ++i) {
        bool reserved = !eligible(i);
        unsigned mask = 1u << (i % 8);
        assert(taken[i] == (exhausted && !reserved && i < limit));
        assert(!!(g_reserved_bitmap.buffer[i / 8] & mask) == reserved);
        assert(!!(g_bitmap.buffer[i / 8] & mask) == (reserved || taken[i]));
    }
    uint64_t cursor = 0, first, end;
    PmmTopologyLimits bounds;
    assert(pmm_topology_limits(&bounds) == direct);
    if (direct) {
        assert(bounds.minimum == FRAME(256) && bounds.ceiling == FRAME(span));
        assert(bounds.image_first == FRAME(512) && bounds.image_end == FRAME(516));
        assert(bounds.framebuffer_first == FRAME(279) && bounds.framebuffer_end == FRAME(281));
        assert(bounds.bitmap_first == FRAME(300) && bounds.bitmap_end == FRAME(300 + bitmap_pages));
        for (unsigned i = 0; i < span; ) {
            if (!eligible(i)) { ++i; continue; }
            unsigned start = i;
            while (i < span && eligible(i)) ++i;
            assert(pmm_topology_next(&cursor, &first, &end) == 1);
            assert(first == FRAME(start) && end == FRAME(i) && cursor == end);
        }
    }
    assert(pmm_topology_next(&cursor, &first, &end) == (direct ? 0 : -1));
    assert(!memcmp(original, handoff, sizeof(original)) && !g_pmm_lock.word && flags == 0x202);
}

static void reject_reserved(void)
{
    PmmHardeningStats before, after;
    assert(pmm_get_hardening_stats(&before));
    unsigned rejected = 0;
    /* Include every low reservation, the last hole and the upper NVS page. */
    for (unsigned i = 1; i < span; ++i) {
        if ((i >= 519 && i < HIGH - 1) || eligible(i)) continue;
        pmm_free_frame((void *)FRAME(i));
        assert(!pmm_is_frame_free(FRAME(i)));
        ++rejected;
    }
    assert(pmm_get_hardening_stats(&after));
    assert(after.reject_reserved - before.reject_reserved == rejected);
}

static void exhaust(bool direct)
{
    reject_reserved();
    check(direct, false);
    unsigned limit = !direct && span > HIGH ? HIGH : span;
    const unsigned widths[] = {3, 1};
    for (unsigned n = 0; n < ARRAY_COUNT(widths); ++n) {
        unsigned count = widths[n], runs = 0;
        void *address;
        while ((address = count == 3 ? pmm_alloc_contiguous_frames(count) : pmm_alloc_frame())) {
            uintptr_t page = (uintptr_t)address / PAGE_SIZE;
            assert(!((uintptr_t)address % PAGE_SIZE) && page <= limit - count);
            for (unsigned j = 0; j < count; ++j) {
                assert(eligible(page + j) && !taken[page + j]);
                taken[page + j] = true;
            }
            ++runs;
        }
        assert(runs);
    }
    assert(!pmm_alloc_contiguous_frames(2) && !pmm_alloc_frame());
    check(direct, true);
    for (unsigned i = 0; i < limit; ++i) if (taken[i]) {
        pmm_free_frame((void *)FRAME(i));
        taken[i] = false;
    }
    check(direct, false);
}

static void scenario(unsigned stride, bool high)
{
    span = high ? HIGH + 9 : 519;
    bitmap_pages = high ? 65 : 1;
    BootInfo *view = prepare(stride, high);
    init_pmm(view->memory_map);
    check(false, false);
    assert(pmm_reserve_boot_framebuffer());
    exhaust(false);
    static ram_map_plan_t plan;
    ram_features_t features;
    ram_mtrr_inputs_t mtrr = {.available=true, .defaults=0x806};
    assert(ram_features_decode(0x80000008, (1u<<29)|(1u<<26)|(1u<<20), 40, true, &features));
    assert(ram_map_plan_create(&plan, &g_physical_contract, &features, &mtrr, FB, PAGE_SIZE));
    assert(pmm_direct_map_ready(&plan) && pmm_direct_map_activate(&plan));
    assert(!pmm_reserve_boot_framebuffer());
    exhaust(true);
    free(bitmap_bytes);
}

int main(void)
{
    const unsigned strides[] = {40, 48, 256};
    for (unsigned i = 0; i < ARRAY_COUNT(strides); ++i) for (unsigned high = 0; high <= 1; ++high) {
        pid_t child = fork();
        assert(child >= 0);
        if (!child) { scenario(strides[i], high); _exit(0); }
        int status;
        assert(waitpid(child, &status, 0) == child);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "PMM scenario failed stride=%u high=%u\n", strides[i], high);
            return 1;
        }
    }
    puts("BOOT_PMM_HOST status=PASS cases=6 strides=40,48,256 bitmap_pages=1,65 eligible=93,37 exhausted=1 restored=1 topology=UNCHANGED");
    return 0;
}
