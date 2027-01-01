/* Exercise the real physical contract, command handler and formatter.
 * Only descriptor metadata exists in this process. There is no backing
 * storage at the physical addresses used by these test cases. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "kernel/src/acpi/numa_topology.h"
#include "kernel/src/drivers/serial.h"
#include "kernel/src/graphics/console.h"
#include "kernel/src/memory/heap.h"
#include "kernel/src/memory/physical_internal.h"
#include "kernel/src/memory/pmem.h"
#include "kernel/src/shell/commands/cmd_mem.h"

physical_contract_t g_physical_contract;
static physical_contract_t original;
static EfiMemoryDescriptor fixture[PHYSICAL_DESCRIPTOR_CAPACITY];
static unsigned cases, checked, census_calls;
static char screen[4096], serial[4096];

static void append(char *output, const char *text)
{
    size_t used = strlen(output), n = strlen(text);
    assert(used + n < sizeof(screen));
    memcpy(output + used, text, n + 1);
}

void console_write(const char *text) { append(screen, text); }
void serial_write_all(const char *text) { append(serial, text); }
void console_set_color(uint32_t fg, uint32_t bg) { (void)fg; (void)bg; }
void console_print_dec(uint64_t value)
{
    char text[32];
    snprintf(text, sizeof(text), "%" PRIu64, value);
    append(screen, text);
}

uint64_t pmm_get_total_memory(void) { ++census_calls; return 8192; }
bool pmm_get_reachability(PmmReachability *out)
{
    ++census_calls;
    *out = (PmmReachability){.free_frames = 1};
    return true;
}
bool pmm_validate_integrity(void) { ++census_calls; return true; }
PmmNumaInfo pmm_numa_info(void) { ++census_calls; return (PmmNumaInfo){0}; }
bool numa_topology_report(bool raw) { ++census_calls; return !raw; }
bool heap_validate_integrity(void) { ++census_calls; return true; }
bool heap_cache_census(HeapCensus *out)
{
    ++census_calls;
    *out = (HeapCensus){.logical = {.total_bytes = 32, .free_bytes = 24, .used_bytes = 8}};
    return true;
}

static void reset_output(void)
{
    screen[0] = serial[0] = '\0';
    census_calls = 0;
}

static void invoke(int argc, char **argv, int status)
{
    reset_output();
    memcpy(&original, &g_physical_contract, sizeof(original));
    assert(cmd_mem(argc, argv) == status);
    assert(!memcmp(&original, &g_physical_contract, sizeof(original)));
    assert(!census_calls);
#ifdef HOBBYOS_SERIAL_CONSOLE
    assert(!serial[0]); /* console_write is already captured in this profile. */
#else
    assert(!strcmp(screen, serial));
#endif
    unsigned rows = 0;
    for (const char *p = screen; *p; ++rows) {
        const char *end = strchr(p, '\n');
        assert(end && end - p < 75);
        p = end + 1;
    }
    assert(rows && rows <= 20);
    ++cases;
}

/* Reverse the input to exercise sorting. Include page zero, gaps, the
 * highest legal exclusive endpoint and all combinations of display flags. */
static void build_map(unsigned count)
{
    assert(count && count <= PHYSICAL_DESCRIPTOR_CAPACITY);
    for (unsigned i = 0; i < count; ++i) {
        unsigned kind = i % 18;
        uint64_t attr = 0x108d;
        if (i & 1) attr |= UINT64_C(1) << 13;
        if (i & 2) attr |= UINT64_C(1) << 17;
        if (i & 4) attr |= UINT64_C(1) << 14;
        if (i & 8) attr |= UINT64_C(1) << 63;
        fixture[count - 1 - i] = (EfiMemoryDescriptor){
            .Type = count == 1 ? 7 : kind == 17 ? UINT32_MAX : kind,
            .PhysicalStart = i && i + 1 == count ? PHYSICAL_ADDRESS_LIMIT - 4096 :
                             (uint64_t)i * UINT64_C(0x100000000),
            .NumberOfPages = i + 1 == count ? 1 : 1 + (i % 64),
            .Attribute = i == 0 ? UINT64_MAX : i == 16 ? 0 : attr,
        };
    }
    MemoryMap raw = {.Base = fixture, .Size = count * sizeof(fixture[0]),
                     .DescriptorSize = sizeof(fixture[0])};
    memset(&g_physical_contract, 0, sizeof(g_physical_contract));
    assert(physical_contract_init(&g_physical_contract, &raw,
                                  KERNEL_IMAGE_OFFSET, KERNEL_IMAGE_OFFSET + 4096, 1));
}

static void check_page(unsigned page, char *arg)
{
    static const char *const names[] = {
        "Reserved", "LoaderCode", "LoaderData", "BootServicesCode", "BootServicesData",
        "RuntimeServicesCode", "RuntimeServicesData", "ConventionalMemory", "UnusableMemory",
        "ACPIReclaimMemory", "ACPIMemoryNVS", "MemoryMappedIO", "MemoryMappedIOPortSpace",
        "PalCode", "PersistentMemory", "UnacceptedMemory", "Unknown (16)", "Unknown (4294967295)"
    };
    unsigned count = g_physical_contract.count, pages = (count + 7) / 8;
    char *argv[] = {page == 1 ? "mem" : "memory", "regions", arg, NULL};
    invoke(arg ? 3 : 2, argv, 0);
    char expected[160];
    snprintf(expected, sizeof(expected), "UEFI boot map   %u regions   Page %u/%u   [start,end) in hex\n",
             count, page, pages);
    assert(!strncmp(screen, expected, strlen(expected)));
    assert(strstr(screen, "RP read protected | RO read only | XP execute protected | RT runtime\n"));
    const char *cursor = screen;
    for (unsigned i = 0; i < 3; ++i) cursor = strchr(cursor, '\n') + 1;
    for (unsigned i = (page - 1) * 8; i < count && i < page * 8; ++i) {
        EfiMemoryDescriptor d = fixture[count - 1 - i];
        uint64_t flags = d.Attribute;
        snprintf(expected, sizeof(expected),
                 "%4u  [%016" PRIx64 ",%016" PRIx64 ")  %s\n"
                 "      Attributes 0x%016" PRIx64 "   %s %s %s %s\n",
                 i + 1, d.PhysicalStart, d.PhysicalStart + 4096 * d.NumberOfPages,
                 names[d.Type == UINT32_MAX ? 17 : d.Type], flags,
                 flags & 8192 ? "RP" : "--", flags & 131072 ? "RO" : "--",
                 flags & 16384 ? "XP" : "--", flags >> 63 ? "RT" : "--");
        assert(!strncmp(cursor, expected, strlen(expected)));
        cursor += strlen(expected);
        ++checked;
    }
    expected[0] = '\0';
    if (page < pages) snprintf(expected, sizeof(expected), "Next page   mem regions %u\n", page + 1);
    assert(!strcmp(cursor, expected));
}

static void invalid_pages(void)
{
    char *invalid[] = {NULL, "", "0", "-1", "1x", " 1", "1 ", "+2", "0x1", "129",
                       "4294967297", "18446744073709551617", "9999999999999999999999999"};
    char *args[] = {"mem", "regions", "1", "extra", NULL};
    invoke(4, args, 1);
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        args[2] = invalid[i];
        invoke(3, args, 1);
        assert(!strcmp(screen, "Usage  mem regions [page]   Page range 1-128\n"));
    }
    g_physical_contract.ready = false;
    invoke(2, args, 1);
    assert(!strcmp(screen, "Physical memory map unavailable.\n"));
    g_physical_contract.ready = true;
    g_physical_contract.count = 0;
    invoke(2, args, 1);
    g_physical_contract.count = PHYSICAL_DESCRIPTOR_CAPACITY + 1;
    invoke(2, args, 1);
}

static void statistics(void)
{
    char *args[] = {"mem", "region", "3", NULL};
    reset_output();
    assert(cmd_mem(1, args) == 0 && census_calls == 7);
    assert(strstr(screen, "Memory Statistics\n") && strstr(screen, "Global free: 1 pages"));
    assert(strstr(serial, "[MEM][SUMMARY] PASS") && strstr(serial, "[NUMA_ALLOC][SUMMARY]"));
    char prior_screen[sizeof(screen)], prior_serial[sizeof(serial)];
    strcpy(prior_screen, screen);
    strcpy(prior_serial, serial);
    reset_output();
    assert(cmd_mem(3, args) == 0 && census_calls == 7);
    assert(!strcmp(screen, prior_screen) && !strcmp(serial, prior_serial));
    cases += 2;
}

int main(void)
{
    unsigned sizes[] = {1, 8, 9, 86, PHYSICAL_DESCRIPTOR_CAPACITY};
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        build_map(sizes[i]);
        for (unsigned page = 1; page <= (sizes[i] + 7) / 8; ++page) {
            char arg[16];
            snprintf(arg, sizeof(arg), "%u", page);
            check_page(page, page == 1 ? NULL : arg);
        }
    }
    unsigned pages = cases;
    invalid_pages();
    statistics();
    printf("MEM_REGIONS pages=%u descriptors=%u cases=%u status=PASS\n", pages, checked, cases);
    return 0;
}
