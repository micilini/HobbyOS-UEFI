/* One process per previous-boot fixture. Only the retained ACPI links and
 * the temporary mapping service are supplied here. The production parser
 * and the production physical descriptor contract run unchanged. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#ifndef BOOT_ERROR_SOURCE
#define BOOT_ERROR_SOURCE "../kernel/src/acpi/boot_error.c"
#endif
#include BOOT_ERROR_SOURCE

#define PAGE 4096u
#define BASE UINT64_C(0x400000)
#define AT(name) (!strcmp(test, name))

physical_contract_t g_physical_contract;
static AcpiTableEntry links[ACPI_ROOT_ENTRY_LIMIT];
static unsigned nlinks, calls, releases, requested;
static const char *test;
static uint8_t *page;
static uint8_t wire[PAGE];
static uint64_t address;
static const mapping_handle_t handle = {5, 9, 12};

unsigned acpi_inventory_count(void) { return nlinks; }
const AcpiTableEntry *acpi_inventory_at(unsigned i)
{
    assert(i < nlinks);
    return &links[i];
}

mapping_status_t firmware_mapping_acquire(uint64_t physical, size_t bytes, mapping_view_t *out)
{
    assert(requested && bytes == requested && physical == address);
    assert(++calls == 1 && !releases);
    assert(boot_error_snapshot()->status == BOOT_ERROR_NOT_SCANNED);
    boot_error_discover(); /* An in-flight discovery is not re-entered. */
    if (AT("no-map")) return MAPPING_EXHAUSTED;
    *out = (mapping_view_t){handle, page + PAGE - bytes, physical, bytes};
    if (AT("bad-cpu")) out->cpu = NULL;
    if (AT("bad-origin")) ++out->physical;
    if (AT("bad-extent")) --out->bytes;
    return MAPPING_OK;
}

mapping_status_t owned_mapping_release(mapping_handle_t token)
{
    assert(calls == 1 && ++releases == 1 && !memcmp(&token, &handle, sizeof(handle)));
    assert(boot_error_snapshot()->status == BOOT_ERROR_NOT_SCANNED);
    assert(!memcmp(wire, page + PAGE - requested, requested));
    assert(!mprotect(page, PAGE, PROT_NONE));
    return AT("release") ? MAPPING_QUARANTINED : MAPPING_OK;
}

static void put32(unsigned offset, uint32_t value)
{
    assert(offset <= sizeof(wire) - 4);
    memcpy(wire + offset, &value, 4);
}

static void checksum(uint8_t sdt[48])
{
    sdt[9] = 0;
    uint8_t sum = 0;
    for (unsigned i = 0; i < 48; ++i) sum += sdt[i];
    sdt[9] = -sum;
}

static void load_map(void)
{
    /* Deliberately unsorted. The default unaligned record crosses from NVS
     * into an adjacent reserved page, but neither area is reusable by PMM. */
    EfiMemoryDescriptor desc[] = {
        {EFI_RESERVED_MEMORY_TYPE, 0, BASE+PAGE, 0, 1, 0xf},
        {EFI_CONVENTIONAL_MEMORY, 0, 0x100000, 0, 64, 0xf},
        {EFI_ACPI_MEMORY_NVS, 0, BASE, 0, 1, 0xf},
    };
    if (AT("ram")) desc[0].Type = EFI_CONVENTIONAL_MEMORY;
    if (AT("reclaim")) desc[0].Type = EFI_ACPI_RECLAIM_MEMORY;
    if (AT("loader")) desc[0].Type = EFI_LOADER_DATA;
    if (AT("mmio")) desc[0].Type = EFI_MEMORY_MAPPED_IO;
    if (AT("uncached")) desc[0].Attribute = 1;
    if (AT("read-protected")) desc[0].Attribute = 0x2008;
    if (AT("hole")) desc[0].PhysicalStart += PAGE;
    MemoryMap map = {desc, sizeof(desc), sizeof(*desc), 0};
    assert(physical_contract_init(&g_physical_contract, &map, KERNEL_IMAGE_OFFSET+0x100000,
                                  KERNEL_IMAGE_OFFSET+0x110000, 1));
    if (AT("unready")) g_physical_contract.ready = false;
    if (AT("wrong-kind")) g_physical_contract.regions[1].kind = PHYSICAL_DEVICE;
}

int main(int argc, char **argv)
{
    assert(argc == 2 && sysconf(_SC_PAGESIZE) == PAGE);
    test = argv[1];
    load_map();
    uint32_t size = 92, block = 0x12, severity = 2, entries = 1, data = 72, raw = 0;
    address = BASE + PAGE - 15;
    boot_error_status_t status = BOOT_ERROR_VALID;
    boot_error_reason_t reason = BOOT_ERROR_NONE;
    const char *reason_text = "none";
    unsigned tables = 1, region = 0, copied = 0;
    /* Construct offsets independently of the kernel's wire structures. */
    put32(0, block);
    put32(12, data);
    put32(16, severity);
    memset(wire + 20, 0xac, 16);
    put32(36, 2);
    wire[41] = 3;
    wire[42] = 7;
    memset(wire + 48, 0x5a, 44);
    uint8_t sdt[48] = "BERT\x30\0\0\0\x01";
    uint8_t other[48];
    AcpiTableEntry *first = &links[0];
    *first = (AcpiTableEntry){0, 0x300000, 48, 1, "BERT", ACPI_TABLE_OK,
                               (const AcpiSdtHeader *)sdt};
    nlinks = 1;
#define EXPECT(s, r, text) do { status = BOOT_ERROR_##s; reason = BOOT_ERROR_##r; \
                                reason_text = text; } while (0)
    if (AT("absent")) {
        memcpy(first->signature, "FACP", 4);
        status = BOOT_ERROR_ABSENT;
        tables = 0;
    } else if (AT("same") || AT("different") || AT("changed")) {
        nlinks = tables = 2;
        links[1] = *first;
        links[1].index = 1;
        links[1].table = (const AcpiSdtHeader *)other;
        if (AT("different")) {
            links[1].physical += PAGE;
            EXPECT(INVALID, AMBIGUOUS, "ambiguous");
        }
        if (AT("changed")) EXPECT(INVALID, TABLE, "table");
    } else if (AT("last-link")) {
        links[ACPI_ROOT_ENTRY_LIMIT-1] = *first;
        links[ACPI_ROOT_ENTRY_LIMIT-1].index = ACPI_ROOT_ENTRY_LIMIT-1;
        *first = (AcpiTableEntry){0};
        nlinks = ACPI_ROOT_ENTRY_LIMIT;
    } else if (AT("short-table")) {
        first->length = 47;
        EXPECT(TRUNCATED, TABLE_LENGTH, "table_length");
    } else if (AT("bad-table") || AT("stale-length") || AT("revision") ||
               AT("rejected") || AT("no-table") || AT("too-long") || AT("signature")) {
        if (AT("stale-length")) sdt[4] = 47;
        if (AT("signature")) sdt[0] = 'D';
        if (AT("revision")) sdt[8] = first->revision = 2;
        if (AT("rejected")) first->status = ACPI_TABLE_CHECKSUM;
        if (AT("no-table")) first->table = NULL;
        if (AT("too-long")) first->length = 49;
        EXPECT(INVALID, TABLE, "table");
    } else if (AT("zero")) {
        size = 0;
        EXPECT(INVALID, REGION_LENGTH, "region_length");
    } else if (AT("short-region")) {
        size = 19;
        EXPECT(TRUNCATED, REGION_LENGTH, "region_length");
    } else if (AT("ram") || AT("reclaim") || AT("loader") || AT("mmio") || AT("uncached") ||
               AT("read-protected") || AT("hole") || AT("unready") || AT("wrong-kind") ||
               AT("beyond-copy") || AT("wrap") || AT("limit") || AT("zero-pa") || AT("overlap")) {
        if (AT("beyond-copy")) size = PAGE+16;
        if (AT("wrap")) address = UINT64_MAX-4;
        if (AT("limit")) address = (UINT64_C(1)<<48) - 91;
        if (AT("zero-pa")) address = 0;
        if (AT("overlap")) first->physical = address+3;
        EXPECT(INVALID, RESERVATION, "reservation");
    } else if (AT("no-map") || AT("bad-cpu") || AT("bad-origin") || AT("bad-extent")) {
        EXPECT(INVALID, MAPPING, "mapping");
    } else if (AT("release")) {
        EXPECT(INVALID, RELEASE, "release");
    } else if (AT("exact-page") || AT("copy-bound")) {
        size = PAGE + AT("copy-bound");
        if (AT("copy-bound")) EXPECT(TRUNCATED, COPY_BOUND, "copy_bound");
        memset(wire+92, 0x42, PAGE-92);
    } else if (AT("empty")) {
        put32(0, 0);
        status = BOOT_ERROR_EMPTY;
    } else if (AT("zero-sections")) {
        size = 20;
        put32(0, block = 1);
        put32(12, data = 0);
        put32(16, severity = 1);
        entries = 0;
    } else if (AT("two-sections")) {
        size = 176;
        put32(0, block = 0x23);
        put32(4, 172);
        put32(8, raw = 4);
        put32(12, data = 147);
        put32(16, severity = 1);
        memcpy(wire + 95, wire + 20, 72);
        put32(95+16, 1);
        put32(44, 3);
        memcpy(wire + 92, "ABC", 3);
        memcpy(wire + 172, "TEST", 4);
        entries = 2;
    } else if (AT("block-reserved") || AT("no-valid") || AT("multiple") || AT("severity")) {
        if (AT("block-reserved")) put32(0, block | (1u << 14));
        if (AT("no-valid")) put32(0, 0x10);
        if (AT("multiple")) put32(0, 0x16);
        if (AT("severity")) put32(16, 4);
        EXPECT(INVALID, BLOCK, "block");
    } else if (AT("data-length") || AT("data-wrap")) {
        put32(12, AT("data-length") ? 73 : UINT32_MAX);
        EXPECT(TRUNCATED, DATA_LENGTH, "data_length");
    } else if (AT("raw-overlap")) {
        put32(4, 91);
        put32(8, 1);
        EXPECT(INVALID, RAW_RANGE, "raw_range");
    } else if (AT("raw-wrap") || AT("raw-long")) {
        put32(4, AT("raw-wrap") ? UINT32_MAX : 92);
        put32(8, 2);
        EXPECT(TRUNCATED, RAW_RANGE, "raw_range");
    } else if (AT("count-high") || AT("count-low")) {
        put32(0, AT("count-high") ? 0x3ff2 : 2);
        EXPECT(INVALID, ENTRY_COUNT, "entry_count");
    } else if (AT("guid") || AT("entry-severity") || AT("entry-revision") || AT("validation")) {
        if (AT("guid")) memset(wire+20, 0, 16);
        if (AT("entry-severity")) put32(36, 4);
        if (AT("entry-revision")) wire[41] = 2;
        if (AT("validation")) wire[42] = 8;
        EXPECT(INVALID, ENTRY, "entry");
    } else if (AT("header-length") || AT("payload") || AT("entry-wrap")) {
        if (AT("header-length")) put32(12, 71);
        if (AT("payload")) put32(44, 1);
        if (AT("entry-wrap")) put32(44, UINT32_MAX);
        EXPECT(TRUNCATED, ENTRY_LENGTH, "entry_length");
    } else {
        assert(AT("valid"));
    }
    if (tables && reason != BOOT_ERROR_TABLE && reason != BOOT_ERROR_TABLE_LENGTH &&
        reason != BOOT_ERROR_AMBIGUOUS) {
        region = size;
        if (reason != BOOT_ERROR_RESERVATION && reason != BOOT_ERROR_REGION_LENGTH) {
            requested = size > PAGE ? PAGE : size;
            if (reason != BOOT_ERROR_MAPPING) copied = requested;
        }
    }
    memcpy(sdt+36, &size, 4);
    memcpy(sdt+40, &address, 8);
    checksum(sdt);
    if (AT("bad-table")) ++sdt[9];
    memcpy(other, sdt, 48);
    if (AT("changed")) { ++other[11]; checksum(other); }
    uint8_t original[48];
    memcpy(original, sdt, 48);
    uint8_t *guard = mmap(NULL, PAGE*3, PROT_NONE, MAP_PRIVATE|MAP_ANONYMOUS, -1, 0);
    assert(guard != MAP_FAILED);
    page = guard + PAGE;
    assert(!mprotect(page, PAGE, PROT_READ|PROT_WRITE));
    if (requested) memcpy(page + PAGE - requested, wire, requested);
    assert(!mprotect(page, PAGE, PROT_READ));
    const boot_error_snapshot_t *before = boot_error_snapshot();
    assert(before && before->status == BOOT_ERROR_NOT_SCANNED && !before->tables);
    boot_error_discover();
    const boot_error_snapshot_t *snap = boot_error_snapshot();
    assert(snap && snap != before && before->status == BOOT_ERROR_NOT_SCANNED);
    assert(snap->status == status);
    assert(snap->reason == reason);
    assert(!strcmp(boot_error_reason_name(reason), reason_text));
    const char *states[] = {"not_scanned", "absent", "empty", "truncated", "invalid", "valid"};
    for (unsigned i = 0; i < sizeof(states)/sizeof(*states); ++i)
        assert(!strcmp(boot_error_status_name(i), states[i]));
    assert(!strcmp(boot_error_status_name(-1), "unknown"));
    assert(!strcmp(boot_error_reason_name(-1), "unknown"));
    assert(snap->tables == tables && snap->region_bytes == region && snap->copied_bytes == copied);
    if (status != BOOT_ERROR_VALID) block = severity = entries = data = raw = 0;
    assert(snap->block_status == block && snap->severity == severity && snap->entries == entries);
    assert(snap->data_bytes == data && snap->raw_bytes == raw);
    assert(!memcmp(original, sdt, 48));
    assert(!munmap(guard, PAGE*3));
    for (unsigned i = 0; i < sizeof(scratch); ++i) assert(scratch[i] == 0);
    boot_error_snapshot_t saved = *snap;
    nlinks = 0;
    boot_error_discover();
    assert(snap == boot_error_snapshot() && !memcmp(snap, &saved, sizeof(saved)));
    assert(calls == !!requested && releases == (requested && !AT("no-map")));
    printf("PASS %s\n", test);
    return 0;
}
