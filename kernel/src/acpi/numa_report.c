#include "numa_topology.h"
#include "acpi.h"
#include "../drivers/serial.h"
#include "../graphics/console.h"
#include "../libc/string.h"
#include "../memory/pmem.h"

static bool summary(const numa_plan_t *p)
{
    char line[384];
    int n = ksnprintf(line, sizeof(line),
        "\n[NUMA][SUMMARY] schema=1 generation=1 source=%u reason=%u cpus=%u nodes=%u "
        "ranges=%u managed_bytes=%llu distance_source=%u distance_reason=%u metadata_bytes=%llu peak_bytes=%llu\n",
        p->source, p->reason, p->inputs.cpus, p->node_count, p->range_count,
        (unsigned long long)p->managed_bytes, p->distance_source, p->distance_reason,
        (unsigned long long)p->metadata_bytes, (unsigned long long)p->peak_metadata_bytes);
    if (n < 0 || (size_t)n >= sizeof(line)) return false;
    serial_write_all(line);
    console_write("NUMA: "); console_print_dec(p->node_count);
    console_write(p->source == NUMA_SRAT ? " node(s), SRAT" : " node, compatibility");
    console_write(", reason="); console_print_dec(p->reason); console_write("\n");
    for (uint32_t i = 0; i < p->node_count; ++i) {
        numa_node_t node;
        if (!numa_plan_node(p, i, &node)) return false;
        console_write("  node "); console_print_dec(i);
        console_write(": CPUs="); console_print_dec(node.cpus);
        console_write(" managed RAM="); console_print_dec(node.managed_bytes);
        console_write(" bytes\n");
    }
    return true;
}

#if defined(HOBBYOS_SELFTEST) && HOBBYOS_SELFTEST
#include "../memory/boot_address.h"

#define NUMA_EXPORT_BYTES (8u * 1024u * 1024u)
typedef struct { uint64_t hash, bytes; uint32_t sequence; } numa_export_t;

static bool record(numa_export_t *stream, const char *type, const char *format, ...)
    __attribute__((format(printf, 3, 4)));
static bool record(numa_export_t *stream, const char *type, const char *format, ...)
{
    char line[512];
    int prefix = ksnprintf(line, sizeof(line), "\n[NUMA][%s] schema=1 seq=%u ", type, stream->sequence);
    if (prefix < 0 || (size_t)prefix >= sizeof(line)) return false;
    va_list args;
    va_start(args, format);
    int n = kvsnprintf(line + prefix, sizeof(line) - (size_t)prefix, format, args);
    va_end(args);
    if (n < 0 || (size_t)n >= sizeof(line) - (size_t)prefix) return false;
    size_t size = (size_t)prefix + (size_t)n;
    if (size + 16u >= sizeof(line) || stream->bytes > NUMA_EXPORT_BYTES - size - 16u) return false;
    uint32_t crc = UINT32_MAX;
    for (size_t i = 1; i < size; ++i) {
        crc ^= (uint8_t)line[i];
        for (unsigned bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (UINT32_C(0xedb88320) & (0u - (crc & 1u)));
        stream->hash = (stream->hash ^ (uint8_t)line[i]) * UINT64_C(1099511628211);
    }
    stream->hash = (stream->hash ^ '\n') * UINT64_C(1099511628211);
    stream->bytes += size; /* Body (excluding leading LF) plus one normalized LF. */
    n = ksnprintf(line + size, sizeof(line) - size, " crc=%08x\n", ~crc);
    if (n < 0 || (size_t)n >= sizeof(line) - size) return false;
    serial_write_all(line); ++stream->sequence;
    return true;
}
static bool chunks(numa_export_t *stream, const char *tag, const void *data, size_t bytes)
{
    const uint8_t *source = data;
    static const char digits[] = "0123456789abcdef";
    for (size_t at = 0; at < bytes;) {
        size_t count = bytes - at < 64u ? bytes - at : 64u;
        char text[129];
        for (size_t i = 0; i < count; ++i) {
            text[i * 2] = digits[source[at + i] >> 4]; text[i * 2 + 1] = digits[source[at + i] & 15u];
        }
        text[count * 2] = 0;
        if (!record(stream, "DATA", "tag=%s offset=%llu hex=%s", tag, (unsigned long long)at, text)) return false;
        at += count;
    }
    return true;
}
static bool table(numa_export_t *stream, const char *signature)
{
    const void *address;
    uint64_t physical, bytes;
    unsigned matches = acpi_retained_observe(signature, &address, &physical, &bytes);
    uint64_t exported = bytes <= NUMA_TABLE_BYTES ? bytes : 0;
    return record(stream, "TABLE", "tag=%s matches=%u physical=0x%llx mapped=%llu bytes=%llu",
        signature, matches, (unsigned long long)physical, (unsigned long long)bytes,
        (unsigned long long)exported) && chunks(stream, signature, address, exported);
}
static bool inventory(const numa_plan_t *p)
{
    const BootInfo *boot = physical_boot_view();
    PmmTopologyLimits limits;
    if (!boot || !boot->memory_map || !pmm_topology_limits(&limits)) return false;
    const MemoryMap *map = boot->memory_map;
    if (!map->Base || !map->DescriptorSize || map->DescriptorSize > 256u ||
        map->Size / map->DescriptorSize > HOBBYOS_EFI_DESCRIPTORS) return false;
    numa_export_t stream = {.hash = UINT64_C(14695981039346656037)};
    if (!record(&stream, "BEGIN", "generation=1 source=%u reason=%u cpus=%u nodes=%u ranges=%u managed_bytes=%llu "
                "distance_source=%u distance_reason=%u metadata_bytes=%llu peak_bytes=%llu budget=%u",
                p->source, p->reason, p->inputs.cpus, p->node_count, p->range_count,
                (unsigned long long)p->managed_bytes, p->distance_source, p->distance_reason,
                (unsigned long long)p->metadata_bytes, (unsigned long long)p->peak_metadata_bytes, NUMA_METADATA_BYTES) ||
        !record(&stream, "LIMITS", "minimum=0x%llx ceiling=0x%llx bitmap_first=0x%llx bitmap_end=0x%llx "
                "image_first=0x%llx image_end=0x%llx framebuffer_first=0x%llx framebuffer_end=0x%llx",
                (unsigned long long)limits.minimum, (unsigned long long)limits.ceiling,
                (unsigned long long)limits.bitmap_first, (unsigned long long)limits.bitmap_end,
                (unsigned long long)limits.image_first, (unsigned long long)limits.image_end,
                (unsigned long long)limits.framebuffer_first, (unsigned long long)limits.framebuffer_end) ||
        !record(&stream, "EFI", "tag=EFI bytes=%llu stride=%llu", (unsigned long long)map->Size,
                (unsigned long long)map->DescriptorSize) || !chunks(&stream, "EFI", map->Base, map->Size) ||
        !table(&stream, "APIC") || !table(&stream, "SRAT") || !table(&stream, "SLIT")) return false;
    for (uint32_t i = 0; i < p->inputs.cpus; ++i) {
        uint32_t apic, node;
        if (!numa_plan_cpu(p, i, &apic, &node) ||
            !record(&stream, "CPU", "slot=%u apic=%u node=%u", i, apic, node)) return false;
    }
    for (uint32_t i = 0; i < p->node_count; ++i) {
        numa_node_t node;
        if (!numa_plan_node(p, i, &node) || !record(&stream, "NODE", "node=%u domain=%u cpus=%u managed_bytes=%llu",
            i, node.domain, node.cpus, (unsigned long long)node.managed_bytes)) return false;
    }
    for (uint32_t i = 0; i < p->range_count; ++i) {
        numa_range_t r;
        if (!numa_plan_range(p, i, &r) || !record(&stream, "RANGE", "index=%u first=0x%llx end=0x%llx node=%u",
            i, (unsigned long long)r.first, (unsigned long long)r.end, r.node)) return false;
    }
    if (p->distances) {
        if (!record(&stream, "DISTANCES", "tag=DIST bytes=%llu nodes=%u",
                    (unsigned long long)p->node_count * p->node_count, p->node_count) ||
            !chunks(&stream, "DIST", p->distances, (size_t)p->node_count * p->node_count)) return false;
    }
    return record(&stream, "END", "generation=1 records=%u bytes=%llu fnv64=0x%llx status=PASS",
                  stream.sequence, (unsigned long long)stream.bytes, (unsigned long long)stream.hash);
}
#endif

bool numa_topology_report(bool raw)
{
    const numa_plan_t *p = numa_topology_view();
    if (!p || !summary(p)) return false;
#if defined(HOBBYOS_SELFTEST) && HOBBYOS_SELFTEST
    if (raw && !inventory(p)) {
        serial_write_all("\n[NUMA][ERROR] reason=incomplete_inventory\n"); return false;
    }
#else
    (void)raw;
#endif
    return true;
}
