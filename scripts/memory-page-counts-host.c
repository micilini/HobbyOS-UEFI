/* Exercise the real mem handler and formatter with deterministic census inputs.
 * The host process exposes console and serial through distinct streams. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>

#include "kernel/src/acpi/numa_topology.h"
#include "kernel/src/drivers/serial.h"
#include "kernel/src/graphics/console.h"
#include "kernel/src/memory/heap.h"
#include "kernel/src/memory/physical_internal.h"
#include "kernel/src/memory/pmem.h"
#include "kernel/src/shell/commands/cmd_mem.h"

physical_contract_t g_physical_contract;
static PmmReachability physical;
static bool available;
static unsigned checks, reports;

PmmNumaInfo pmm_numa_info(void)
{
    return (PmmNumaInfo){.nodes = 2, .cpus = 4, .metadata_bytes = 128};
}

bool numa_topology_report(bool raw)
{
    ++reports;
    return !raw;
}

uint64_t pmm_get_total_memory(void)
{
    return 1073741824ULL;
}

bool pmm_get_reachability(PmmReachability *out)
{
    if (!available)
        return false;
    *out = physical;
    return true;
}

bool pmm_validate_integrity(void)
{
    ++checks;
    return true;
}

bool heap_cache_census(HeapCensus *out)
{
    *out = (HeapCensus){
        .logical = {
            .total_bytes = 4194304, .used_bytes = 1048576, .free_bytes = 3145728,
            .blocks_total = 8, .blocks_free = 4, .largest_free_bytes = 2097152,
        },
        .global_payload_bytes = 3145248, .cached_bytes = 224, .metadata_bytes = 256,
        .cached_blocks = 2, .registered_blocks = 3,
    };
    return true;
}

bool heap_validate_integrity(void)
{
    return true;
}

void console_write(const char *text)
{
    fputs(text, stdout);
}

void console_print_dec(uint64_t value)
{
    printf("%" PRIu64, value);
}

void console_set_color(uint32_t fg, uint32_t bg)
{
    (void)fg;
    (void)bg;
}

void serial_write_all(const char *text)
{
    fputs(text, stderr);
}

int main(int argc, char **argv)
{
    if (argc != 4)
        return 2;

    available = atoi(argv[1]) != 0;
    physical.represented_frames = 262144;
    physical.eligible_frames = 261888;
    physical.free_frames = strtoull(argv[2], NULL, 10);
    physical.eligible_free_frames = physical.free_frames;
    physical.cached_frames = strtoull(argv[3], NULL, 10);
    physical.client_frames = physical.eligible_frames - physical.free_frames - physical.cached_frames;

    char *command[] = {"mem", NULL};
    int status = cmd_mem(1, command);
    if (checks != (unsigned)available || reports != (unsigned)available ||
        ferror(stdout) || ferror(stderr))
        return 2;
    return status;
}
