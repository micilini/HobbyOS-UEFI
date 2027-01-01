#include "boot_error.h"
#include "acpi.h"
#include "../libc/memory.h"
#include "../memory/firmware_mapping.h"
#include "../memory/physical_internal.h"

/* ACPI 6.6 sections 18.3.1 and 18.3.2.7.1. Keep the wire format local.
 * Sections are opaque. Only the framing of revision 3 entries is supported. */
typedef struct {
    AcpiSdtHeader header;
    uint32_t bytes;
    uint64_t address;
} __attribute__((packed)) bert_t;

typedef struct {
    uint32_t status, raw_offset, raw_bytes, data_bytes, severity;
} error_block_t;

typedef struct {
    uint8_t section_type[16];
    uint32_t severity;
    uint16_t revision;
    uint8_t validation, flags;
    uint32_t payload_bytes;
} entry_prefix_t;

#define ENTRY_HEADER_BYTES 72u
#define WB_ATTRIBUTE UINT64_C(0x8)
#define READ_PROTECT_ATTRIBUTE UINT64_C(0x2000)
_Static_assert(sizeof(bert_t) == 48 && sizeof(error_block_t) == 20 &&
               sizeof(entry_prefix_t) == 28, "ACPI error record layout");

static uint8_t scratch[BOOT_ERROR_COPY_LIMIT];
static const boot_error_snapshot_t pending;
static boot_error_snapshot_t result;
enum { UNCLAIMED, READING, PUBLISHED };
static unsigned publication;

/* The firmware mapper also admits boot data and reclaimable memory. Here
 * require reserved memory with WB capability over the *entire* declaration,
 * even if only its first page fits in scratch. Reject holes and MMIO. */
static bool reserved_storage(uint64_t first, uint32_t bytes)
{
    const physical_contract_t *c = &g_physical_contract;
    uint64_t end;
    if (!c->ready || c->count > PHYSICAL_DESCRIPTOR_CAPACITY ||
        first < PHYSICAL_PAGE_BYTES || !physical_range_valid(first, bytes, &end))
        return false;
    for (unsigned i = 0; i < acpi_inventory_count(); ++i) {
        const AcpiTableEntry *link = acpi_inventory_at(i);
        if (link && link->status == ACPI_TABLE_OK &&
            link->physical < end && first < link->physical + link->length)
            return false;
    }
    for (unsigned i = 0; i < c->count; ++i) {
        const physical_region_t *r = &c->regions[i];
        if (r->end <= first) continue;
        if (r->first > first || !(r->kind & PHYSICAL_FIRMWARE) ||
            !(r->attributes & WB_ATTRIBUTE) || (r->attributes & READ_PROTECT_ATTRIBUTE) ||
            (r->type != EFI_RESERVED_MEMORY_TYPE && r->type != EFI_ACPI_MEMORY_NVS))
            return false;
        if (r->end >= end) return true;
        first = r->end;
    }
    return false;
}

static boot_error_status_t refuse(boot_error_status_t status, boot_error_reason_t reason)
{
    result.reason = reason;
    return status;
}

/* Only consume the private copy. Publish no partial or raw error fields. */
static boot_error_status_t parse_record(void)
{
    error_block_t block;
    memcpy(&block, scratch, sizeof(block));
    uint32_t status = block.status;
    if (!status) return BOOT_ERROR_EMPTY;
    if ((status >> 14) || !(status & 3u) || ((status >> 2) & 3u & ~status) ||
        block.severity > 3u)
        return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_BLOCK);
    if (block.data_bytes > result.copied_bytes - sizeof(block))
        return refuse(BOOT_ERROR_TRUNCATED, BOOT_ERROR_DATA_LENGTH);
    if (block.raw_bytes) {
        if (block.raw_offset < sizeof(block) + block.data_bytes)
            return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_RAW_RANGE);
        if ((uint64_t)block.raw_offset + block.raw_bytes > result.copied_bytes)
            return refuse(BOOT_ERROR_TRUNCATED, BOOT_ERROR_RAW_RANGE);
    }

    uint32_t count = status >> 4;
    uint32_t remaining = block.data_bytes;
    const uint8_t *cursor = scratch + sizeof(block);
    for (uint32_t i = 0; i < count; ++i) {
        if (!remaining)
            return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_ENTRY_COUNT);
        if (remaining < ENTRY_HEADER_BYTES)
            return refuse(BOOT_ERROR_TRUNCATED, BOOT_ERROR_ENTRY_LENGTH);
        entry_prefix_t entry;
        memcpy(&entry, cursor, sizeof(entry));
        static const uint8_t zero_guid[16];
        if (entry.revision != 0x0300 || (entry.validation & ~7u) ||
            entry.severity > 3u || !memcmp(entry.section_type, zero_guid, 16))
            return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_ENTRY);
        if (entry.payload_bytes > remaining - ENTRY_HEADER_BYTES)
            return refuse(BOOT_ERROR_TRUNCATED, BOOT_ERROR_ENTRY_LENGTH);
        uint32_t step = ENTRY_HEADER_BYTES + entry.payload_bytes;
        cursor += step;
        remaining -= step;
    }
    if (remaining)
        return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_ENTRY_COUNT);
    result.block_status = status;
    result.severity = block.severity;
    result.entries = count;
    result.data_bytes = block.data_bytes;
    result.raw_bytes = block.raw_bytes;
    return BOOT_ERROR_VALID;
}

static boot_error_status_t capture(const bert_t *table)
{
    uint32_t bytes = result.region_bytes = table->bytes;
    if (!bytes)
        return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_REGION_LENGTH);
    if (!reserved_storage(table->address, bytes))
        return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_RESERVATION);
    if (bytes < sizeof(error_block_t))
        return refuse(BOOT_ERROR_TRUNCATED, BOOT_ERROR_REGION_LENGTH);
    if (bytes > sizeof(scratch)) bytes = sizeof(scratch);
    mapping_view_t view;
    if (firmware_mapping_acquire(table->address, bytes, &view) != MAPPING_OK)
        return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_MAPPING);
    if (view.cpu && view.physical == table->address && view.bytes == bytes) {
        memcpy(scratch, view.cpu, bytes);
        result.copied_bytes = bytes;
    }
    if (owned_mapping_release(view.handle) != MAPPING_OK)
        return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_RELEASE);
    if (!result.copied_bytes)
        return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_MAPPING);
    if (bytes < result.region_bytes)
        return refuse(BOOT_ERROR_TRUNCATED, BOOT_ERROR_COPY_BOUND);
    return parse_record();
}

static boot_error_status_t discover(void)
{
    bert_t table = {0};
    uint64_t source = 0;
    bool bad = false, short_table = false, ambiguous = false;
    for (unsigned i = 0; i < acpi_inventory_count(); ++i) {
        const AcpiTableEntry *link = acpi_inventory_at(i);
        if (!link || memcmp(link->signature, "BERT", 4)) continue;
        if (!result.tables++) source = link->physical;
        if (source != link->physical) ambiguous = true;
        if (link->status != ACPI_TABLE_OK || !link->table || !link->physical) {
            bad = true;
            continue;
        }
        if (link->length < sizeof(table)) {
            short_table = true;
            continue;
        }
        if (link->length != sizeof(table) || link->revision != 1) {
            bad = true;
            continue;
        }
        bert_t copy;
        memcpy(&copy, link->table, sizeof(copy));
        uint8_t sum = 0;
        for (unsigned j = 0; j < sizeof(copy); ++j)
            sum += ((const uint8_t *)&copy)[j];
        if (sum || memcmp(copy.header.signature, "BERT", 4) ||
            copy.header.length != sizeof(table) || copy.header.revision != 1)
            bad = true;
        if (result.tables > 1 && memcmp(&copy, &table, sizeof(copy))) bad = true;
        table = copy;
    }
    if (!result.tables) return BOOT_ERROR_ABSENT;
    if (ambiguous) return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_AMBIGUOUS);
    if (bad) return refuse(BOOT_ERROR_INVALID, BOOT_ERROR_TABLE);
    if (short_table) return refuse(BOOT_ERROR_TRUNCATED, BOOT_ERROR_TABLE_LENGTH);
    return capture(&table);
}

void boot_error_discover(void)
{
    unsigned expected = UNCLAIMED;
    if (!__atomic_compare_exchange_n(&publication, &expected, READING, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    result.status = discover();
    /* Erase only the private staging copy, never the firmware record. */
    volatile uint8_t *private_copy = scratch;
    for (unsigned i = 0; i < result.copied_bytes; ++i) private_copy[i] = 0;
    __atomic_store_n(&publication, PUBLISHED, __ATOMIC_RELEASE);
}

const boot_error_snapshot_t *boot_error_snapshot(void)
{
    return __atomic_load_n(&publication, __ATOMIC_ACQUIRE) == PUBLISHED ? &result : &pending;
}

const char *boot_error_status_name(boot_error_status_t status)
{
    static const char *const names[] = {
        "not_scanned", "absent", "empty", "truncated", "invalid", "valid"
    };
    return (unsigned)status < sizeof(names)/sizeof(*names) ? names[status] : "unknown";
}

const char *boot_error_reason_name(boot_error_reason_t reason)
{
    static const char *const names[] = {
        "none", "ambiguous", "table", "table_length", "region_length", "reservation",
        "mapping", "release", "copy_bound", "block", "data_length", "raw_range",
        "entry_count", "entry", "entry_length"
    };
    return (unsigned)reason < sizeof(names)/sizeof(*names) ? names[reason] : "unknown";
}
