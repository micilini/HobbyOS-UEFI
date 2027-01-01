#include "cmd_mem.h"

#include "../../drivers/serial.h"
#include "../../graphics/console.h"
#include "../../libc/string.h"
#include "../../memory/pmem.h"
#include "../../memory/heap.h"
#include "../../memory/physical_internal.h"
#include "../../acpi/numa_topology.h"

/* Two lines per descriptor keep full-width addresses and attributes visible
 * even on a 75-column console. No byte from a described range is read. */
enum { REGIONS_PER_PAGE = 8 };

static const char *const region_types[] = {
    [EFI_RESERVED_MEMORY_TYPE] = "Reserved",
    [EFI_LOADER_CODE] = "LoaderCode",
    [EFI_LOADER_DATA] = "LoaderData",
    [EFI_BOOT_SERVICES_CODE] = "BootServicesCode",
    [EFI_BOOT_SERVICES_DATA] = "BootServicesData",
    [EFI_RUNTIME_SERVICES_CODE] = "RuntimeServicesCode",
    [EFI_RUNTIME_SERVICES_DATA] = "RuntimeServicesData",
    [EFI_CONVENTIONAL_MEMORY] = "ConventionalMemory",
    [EFI_UNUSABLE_MEMORY] = "UnusableMemory",
    [EFI_ACPI_RECLAIM_MEMORY] = "ACPIReclaimMemory",
    [EFI_ACPI_MEMORY_NVS] = "ACPIMemoryNVS",
    [EFI_MEMORY_MAPPED_IO] = "MemoryMappedIO",
    [EFI_MEMORY_MAPPED_IO_PORT_SPACE] = "MemoryMappedIOPortSpace",
    [EFI_PAL_CODE] = "PalCode",
    [EFI_PERSISTENT_MEMORY] = "PersistentMemory",
    [EFI_UNACCEPTED_MEMORY_TYPE] = "UnacceptedMemory",
};

static bool region_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
static bool region_line(const char *format, ...)
{
    char line[96];
    va_list args;
    va_start(args, format);
    int n = kvsnprintf(line, sizeof(line), format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof(line)) return false;
    console_write(line);
#ifndef HOBBYOS_SERIAL_CONSOLE
    /* Interactive serial sessions already capture console_write. */
    serial_write_all(line);
#endif
    return true;
}

static unsigned region_page(const char *number, unsigned pages)
{
    unsigned page = 0;
    if (!number) return 0;
    for (; *number; ++number)
    {
        if (*number < '0' || *number > '9') return 0;
        page = page * 10 + (unsigned)(*number - '0');
        if (page > pages) return 0;
    }
    return page;
}

static int print_regions(int argc, char **argv)
{
    const physical_contract_t *map = &g_physical_contract;
    if (!map->ready || !map->count || map->count > PHYSICAL_DESCRIPTOR_CAPACITY)
    {
        region_line("Physical memory map unavailable.\n");
        return 1;
    }
    unsigned pages = (map->count + REGIONS_PER_PAGE - 1) / REGIONS_PER_PAGE;
    unsigned page = argc == 2 ? 1 : (argc == 3 ? region_page(argv[2], pages) : 0);
    if (!page)
    {
        region_line("Usage  mem regions [page]   Page range 1-%u\n", pages);
        return 1;
    }
    if (!region_line("UEFI boot map   %u regions   Page %u/%u   [start,end) in hex\n",
                     map->count, page, pages) ||
        !region_line("Firmware attributes can differ from active kernel permissions.\n") ||
        !region_line("RP read protected | RO read only | XP execute protected | RT runtime\n"))
        return 1;

    unsigned first = (page - 1) * REGIONS_PER_PAGE;
    for (unsigned i = first; i < first + REGIONS_PER_PAGE && i < map->count; ++i)
    {
        const physical_region_t *r = &map->regions[i];
        char unknown[32];
        const char *type;
        if (r->type < sizeof(region_types) / sizeof(region_types[0]))
            type = region_types[r->type];
        else
        {
            int n = ksnprintf(unknown, sizeof(unknown), "Unknown (%u)", r->type);
            if (n < 0 || (size_t)n >= sizeof(unknown)) return 1;
            type = unknown;
        }
        uint64_t flags = r->attributes;
        if (!region_line("%4u  [%016llx,%016llx)  %s\n", i + 1,
                         (unsigned long long)r->first, (unsigned long long)r->end, type) ||
            !region_line("      Attributes 0x%016llx   %s %s %s %s\n",
                         (unsigned long long)flags, flags & 0x2000u ? "RP" : "--",
                         flags & 0x20000u ? "RO" : "--", flags & 0x4000u ? "XP" : "--",
                         flags & (UINT64_C(1) << 63) ? "RT" : "--"))
            return 1;
    }
    if (page < pages && !region_line("Next page   mem regions %u\n", page + 1))
        return 1;
    return 0;
}

static void print_bytes_mib(uint64_t bytes)
{

    console_print_dec(bytes);
    console_write(" bytes (");

    const uint64_t mib_div = 1024ULL * 1024ULL;
    uint64_t mib = bytes / mib_div;
    uint64_t rem = bytes % mib_div;

    uint64_t dec2 = (rem * 100ULL) / mib_div;

    console_print_dec(mib);
    console_write(".");
    if (dec2 < 10)
        console_write("0");
    console_print_dec(dec2);
    console_write(" MiB)");
}

static void print_page_count(uint64_t pages)
{
    console_print_dec(pages);
    console_write(" pages");
}

static void print_pages_from_bytes(uint64_t bytes)
{
    print_page_count(bytes / PAGE_SIZE);
}

int cmd_mem(int argc, char **argv)
{
    if (argc > 1 && argv && argv[1] && !strcmp(argv[1], "regions"))
        return print_regions(argc, argv);

    console_set_color(CONSOLE_COLOR_GREEN, CONSOLE_COLOR_HOBBYOS_BLUE);
    console_write("Memory Statistics\n");
    console_set_color(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_HOBBYOS_BLUE);

    uint64_t total = pmm_get_total_memory();
    PmmReachability reach = {0};
    bool physical_ok = pmm_get_reachability(&reach);
    uint64_t free = (reach.free_frames + reach.cached_frames) * PAGE_SIZE;
    uint64_t used = (total >= free) ? (total - free) : 0;

    console_write("\n[PMM]\n");
    console_write("  Total: ");
    print_bytes_mib(total);
    console_write(" | ");
    print_pages_from_bytes(total);
    console_write("\n");
    console_write("  Free : ");
    print_bytes_mib(free);
    console_write(" | ");
    print_pages_from_bytes(free);
    console_write("\n");
    console_write("  Used : ");
    print_bytes_mib(used);
    console_write(" | ");
    print_pages_from_bytes(used);
    console_write("\n");

    console_write("  Global free: ");
    print_page_count(reach.free_frames);
    console_write(" | cached: ");
    print_page_count(reach.cached_frames);
    console_write("\n");
    HeapCensus census = {0};
    bool heap_available = heap_cache_census(&census);
    HeapStats hs = census.logical;
    if (heap_available)
    {
        console_write("\n[HEAP]\n");
        console_write("  Total: ");
        print_bytes_mib(hs.total_bytes);
        console_write("\n");
        console_write("  Used : ");
        print_bytes_mib(hs.used_bytes);
        console_write("\n");
        console_write("  Free : ");
        print_bytes_mib(hs.free_bytes);
        console_write("\n");

        console_write("  Global payload: ");
        print_bytes_mib(census.global_payload_bytes);
        console_write(" | cached: ");
        print_bytes_mib(census.cached_bytes);
        console_write("\n");
        console_write("  Blocks total: ");
        console_print_dec(hs.blocks_total);
        console_write(" | free: ");
        console_print_dec(hs.blocks_free);
        console_write("\n");

        console_write("  Largest free block: ");
        print_bytes_mib(hs.largest_free_bytes);
        console_write("\n");
    }
    else
    {
        console_set_color(CONSOLE_COLOR_YELLOW, CONSOLE_COLOR_HOBBYOS_BLUE);
        console_write("\n[HEAP] heap_get_stats() not available.\n");
        console_set_color(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_HOBBYOS_BLUE);
    }

    console_write("\n");

    bool pmm_ok = physical_ok && total != 0 && free <= total && used == total - free &&
                  pmm_validate_integrity();
    bool heap_ok = heap_available && hs.total_bytes != 0 &&
                   hs.used_bytes <= hs.total_bytes &&
                   hs.free_bytes == hs.total_bytes - hs.used_bytes &&
                   hs.blocks_free <= hs.blocks_total &&
                   hs.largest_free_bytes <= hs.free_bytes &&
                   heap_validate_integrity();
    bool ok = pmm_ok && heap_ok;
    char record[512];
    int n = ksnprintf(record, sizeof(record),
        "[MEM][RESERVES] global_frames=%llu eligible_free=%llu cached_frames=%llu "
        "clients=%llu eligible=%llu global_payload=%llu cached_bytes=%llu headers=%llu "
        "cached_blocks=%u registered=%u\n",
        (unsigned long long)reach.free_frames, (unsigned long long)reach.eligible_free_frames,
        (unsigned long long)reach.cached_frames, (unsigned long long)reach.client_frames,
        (unsigned long long)reach.eligible_frames, (unsigned long long)census.global_payload_bytes,
        (unsigned long long)census.cached_bytes, (unsigned long long)census.metadata_bytes,
        census.cached_blocks, census.registered_blocks);
    if (n < 0 || (size_t)n >= sizeof(record)) return 1;
    serial_write_all(record);
    int required = ksnprintf(
        record, sizeof(record),
        "[MEM][SUMMARY] %s pmm_total=%llu pmm_free=%llu pmm_used=%llu "
        "heap_total=%llu heap_used=%llu heap_free=%llu heap_blocks=%llu "
        "heap_free_blocks=%llu heap_largest_free=%llu pmm_integrity=%u "
        "heap_integrity=%u\n",
        ok ? "PASS" : "FAIL", (unsigned long long)total,
        (unsigned long long)free, (unsigned long long)used,
        (unsigned long long)hs.total_bytes,
        (unsigned long long)hs.used_bytes,
        (unsigned long long)hs.free_bytes,
        (unsigned long long)hs.blocks_total,
        (unsigned long long)hs.blocks_free,
        (unsigned long long)hs.largest_free_bytes,
        pmm_ok ? 1u : 0u, heap_ok ? 1u : 0u);
    if (required < 0 || (size_t)required >= sizeof(record))
    {
        serial_write_all("[MEM][SUMMARY] FAIL reason=format\n");
        return 1;
    }
    serial_write_all(record);
    PmmNumaInfo locality = pmm_numa_info();
    required = ksnprintf(record,sizeof(record),
        "[NUMA_ALLOC][SUMMARY] schema=1 active=%u reason=%u nodes=%u cpus=%u metadata_bytes=%llu\n",
        locality.nodes != 0,locality.reason,locality.nodes,locality.cpus,
        (unsigned long long)locality.metadata_bytes);
    if (required < 0 || (size_t)required >= sizeof(record)) return 1;
    serial_write_all(record);
    return ok && numa_topology_report(false) ? 0 : 1;
}
