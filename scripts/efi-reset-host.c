/* Exercise the production validator and private page builder. Numeric frames
 * have separate backing storage. The final firmware call is a recorder. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <zlib.h>
#include "../kernel/src/power/efi_reset.c"

#define DATA_BASE UINT64_C(0x200000)
#define TABLE (DATA_BASE + 0x100)
#define MAT (DATA_BASE + PAGE_SIZE)
#define CODE_BASE UINT64_C(0x500000)
#define RESET_ENTRY (CODE_BASE + 0x128)
#define STACK_BASE UINT64_C(0x800000)
#define ROOT_BASE UINT64_C(0x1000000)
#define POOL_BASE UINT64_C(0x2000000)
#define MMIO_BASE UINT64_C(0x100000000)
#define AUX_BASE (MMIO_BASE + 0x200000)
#define AUX_MAT (AUX_BASE + PAGE_SIZE - 8)
#define REGIONS g_physical_contract.regions

physical_contract_t g_physical_contract;
static ram_map_plan_t map;
static PageTable kernel_root, pool[TABLE_LIMIT];
static uint8_t data[2 * PAGE_SIZE], aux[3 * PAGE_SIZE];
static runtime_prefix_t header;
static unsigned cases, live, allocated, freed, deny_alloc, deny_view;
static unsigned table_reads, deny_table, calls;
static bool deny_root, deny_stack, terminal, change_header;
static uint64_t stack_origin, attributes;
static uint32_t expected_type;
static const efi_reset_kind_t kinds[] = {EFI_RESET_COLD, EFI_RESET_WARM, EFI_RESET_SHUTDOWN};

void *pmm_alloc_frame(void)
{
    assert(!terminal && live < TABLE_LIMIT);
    if (live + 1 == deny_alloc) return NULL;
    memset(&pool[live], 0xa5, PAGE_SIZE);
    ++allocated;
    return (void *)(uintptr_t)(POOL_BASE + PAGE_SIZE * live++);
}

void pmm_free_frame(void *frame)
{
    assert(!terminal && live && (uintptr_t)frame == POOL_BASE + PAGE_SIZE * (live - 1));
    --live;
    ++freed;
}

uint64_t paging_kernel_root_physical(void)
{
    assert(!terminal);
    return ROOT_BASE;
}

bool physical_image_address_range(uint64_t address, size_t bytes, uint64_t *physical)
{
    assert(!terminal && address == (uintptr_t)firmware_stack && bytes == STACK_BYTES);
    if (deny_stack) return false;
    *physical = stack_origin;
    return true;
}

bool physical_pointer_range(uint64_t address, size_t bytes, physical_kind_t kind, void **view)
{
    assert(kind == PHYSICAL_RAM && bytes);
    if (address == AUX_MAT) {
        assert(!terminal && bytes <= sizeof(aux) - (AUX_MAT - AUX_BASE));
        uint8_t *p = aux + (AUX_MAT - AUX_BASE);
        if (change_header && bytes > sizeof(attributes_header_t)) p[4] ^= 1;
        *view = p;
        return true;
    }
    assert(bytes <= PAGE_SIZE);
    if (address >= DATA_BASE && address <= DATA_BASE + sizeof(data) - bytes) {
        if (++table_reads == deny_table) return false;
        *view = data + (address - DATA_BASE);
        return true;
    }
    assert(!terminal && bytes == PAGE_SIZE && address % PAGE_SIZE == 0);
    if (address == ROOT_BASE) {
        if (deny_root) return false;
        *view = &kernel_root;
        return true;
    }
    assert(live && address == POOL_BASE + PAGE_SIZE * (live - 1));
    if (live == deny_view) return false;
    *view = &pool[live - 1];
    return true;
}

void efi_reset_call(uint64_t root, uint64_t stack, uint64_t entry, uint32_t type)
{
    assert(terminal && root == POOL_BASE && stack == STACK_BASE + STACK_BYTES);
    assert(entry == header.reset && type == expected_type);
    for (unsigned i = 256; i < 512; ++i)
        assert(pool[0].entries[i] == kernel_root.entries[i]);
    ++calls;
}

/* CRC calculated independently, including bytes after ResetSystem. */
static void seal(uint64_t address)
{
    assert(address >= DATA_BASE && address <= DATA_BASE + sizeof(data) - sizeof(header));
    assert(header.bytes <= DATA_BASE + sizeof(data) - address);
    uint8_t *p = data + (address - DATA_BASE);
    header.crc = 0;
    memcpy(p, &header, sizeof(header));
    header.crc = crc32(0, p, header.bytes);
    memcpy(p, &header, sizeof(header));
}

static void fixture(void)
{
    ++cases;
    /* A successful private root lives until the next simulated boot. */
    memset(&runtime, 0, sizeof(runtime));
    memset(&kernel_root, 0, sizeof(kernel_root));
    memset(data, 0x5a, sizeof(data));
    memset(&map, 0, sizeof(map));
    memset(&g_physical_contract, 0, sizeof(g_physical_contract));
    table_reads = deny_table = calls = live = allocated = freed = deny_alloc = deny_view = 0;
    deny_root = deny_stack = terminal = change_header = false;
    stack_origin = STACK_BASE;
    attributes = 0;
    g_physical_contract.ready = g_physical_contract.identity_retired = true;
    g_physical_contract.direct_map = &map;
    g_physical_contract.count = 5;
    REGIONS[0] = (physical_region_t){PAGE_SIZE, 2 * PAGE_SIZE, WRITE_BACK, EFI_CONVENTIONAL_MEMORY, 0};
    REGIONS[1] = (physical_region_t){DATA_BASE, DATA_BASE + PAGE_SIZE,
        RUNTIME | WRITE_BACK | READ_ONLY | EXECUTE_PROTECT, EFI_RUNTIME_SERVICES_DATA, 0};
    REGIONS[2] = (physical_region_t){DATA_BASE + PAGE_SIZE, DATA_BASE + 2 * PAGE_SIZE,
        RUNTIME | WRITE_BACK, EFI_RUNTIME_SERVICES_DATA, 0};
    REGIONS[3] = (physical_region_t){CODE_BASE, CODE_BASE + PAGE_SIZE,
        RUNTIME | WRITE_BACK | READ_ONLY, EFI_RUNTIME_SERVICES_CODE, 0};
    REGIONS[4] = (physical_region_t){MMIO_BASE, MMIO_BASE + PAGE_SIZE,
        RUNTIME | UNCACHED, EFI_MEMORY_MAPPED_IO, 0};
    map.ready = map.features.nx = true;
    map.features.physical_bits = 48;
    map.count = 2;
    map.intervals[0] = (ram_interval_t){.first = DATA_BASE, .end = DATA_BASE + sizeof(data)};
    map.intervals[1] = (ram_interval_t){.first = CODE_BASE, .end = CODE_BASE + PAGE_SIZE};
    header = (runtime_prefix_t){.revision = 0x20064, .bytes = 136, .reset = RESET_ENTRY};
    memcpy(&header.signature, "RUNTSERV", 8);
    seal(TABLE);
}

static void expect(uint64_t table, const char *result)
{
    const char *actual = efi_reset_init(table, attributes);
    if (strcmp(actual, result))
        fprintf(stderr, "case %u expected %s got %s\n", cases, result, actual);
    assert(!strcmp(actual, result) && !calls);
    if (!strcmp(result, "ready")) {
        assert(runtime.count && live == runtime.count && allocated == live && !freed);
        assert(runtime.table == table && runtime.entry == header.reset && efi_reset_ready());
        return;
    }
    assert(!runtime.count && !runtime.entry && !live && allocated == freed);
    efi_reset_summary_t s = efi_reset_summary();
    assert(!s.leaves_4k && !s.leaves_2m);
    assert(!efi_reset_ready());
    for (unsigned i = 0; i < 3; ++i) efi_reset_invoke(kinds[i]);
    assert(!calls);
}

/* Walk every low-half leaf independently of the builder. Exact counts and
 * addresses rule out leaked mappings of ordinary RAM or page zero. */
static unsigned walk(unsigned index, unsigned level, uint64_t prefix)
{
    assert(index < live && level >= 1 && level <= 4);
    unsigned count = 0;
    for (unsigned i = 0; i < (level == 4 ? 256u : 512u); ++i) {
        uint64_t bits = pool[index].entries[i];
        if (!bits) continue;
        uint64_t address = prefix | ((uint64_t)i << (12 + (level - 1) * 9));
        uint64_t physical = bits & PAGE_ADDR_MASK;
        if (level > 1) {
            assert((bits & ~PAGE_ADDR_MASK) == (PAGE_PRESENT | PAGE_RW));
            assert(physical > POOL_BASE && physical < POOL_BASE + live * PAGE_SIZE);
            count += walk((physical - POOL_BASE) / PAGE_SIZE, level - 1, address);
            continue;
        }
        assert(physical == address);
        uint64_t flags = PAGE_PRESENT;
        if (address == DATA_BASE) flags |= PAGE_NX;
        else if (address == DATA_BASE + PAGE_SIZE ||
                 (address >= STACK_BASE && address < STACK_BASE + STACK_BYTES))
            flags |= PAGE_NX | PAGE_RW;
        else if (address == MMIO_BASE) flags |= PAGE_NX | PAGE_RW | PAGE_PCD | PAGE_PWT;
        else if (attributes && address == CODE_BASE) flags |= PAGE_NX;
        else if (attributes && address == CODE_BASE + 2 * PAGE_SIZE) flags |= PAGE_NX | PAGE_RW;
        else assert(address == CODE_BASE + (attributes ? PAGE_SIZE : 0));
        assert(bits == (physical | flags));
        ++count;
    }
    return count;
}

static unsigned success(void)
{
    fixture();
    kernel_root.entries[1] = 0xdead0003;
    kernel_root.entries[256] = 0x11111003;
    expect(TABLE, "ready");
    assert(!strcmp(efi_reset_init(TABLE, 0), "already-prepared"));
    assert(!pool[0].entries[256] && !pool[0].entries[1]);
    assert(walk(0, 4, 0) == 8);
    terminal = true;
    static const uint32_t invalid[] = {3, 4, 256, 0x80000000u, UINT32_MAX};
    unsigned before = table_reads;
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        efi_reset_invoke((efi_reset_kind_t)invalid[i]);
        assert(!calls && !pool[0].entries[256] && table_reads == before);
    }
    for (unsigned i = 0; i < 3; ++i) {
        kernel_root.entries[256] += 0x1000;
        kernel_root.entries[511] = 0xabcde003;
        expected_type = i;
        efi_reset_invoke(kinds[i]);
        assert(calls == i + 1 && !pool[0].entries[1] && walk(0, 4, 0) == 8);
    }
    data[TABLE - DATA_BASE + 135] ^= 1;
    assert(!efi_reset_ready());
    efi_reset_invoke(EFI_RESET_COLD);
    header.reset += 8;
    seal(TABLE);
    assert(!efi_reset_ready());
    efi_reset_invoke(EFI_RESET_WARM);
    efi_reset_invoke(EFI_RESET_SHUTDOWN);
    assert(calls == 3);
    return live;
}

static void tables(void)
{
    fixture(); expect(0, "unavailable");
    fixture(); expect(TABLE + 1, "invalid-table");
    fixture(); expect(UINT64_MAX - 7, "invalid-table");
    fixture(); expect(CODE_BASE, "invalid-table");
    fixture(); expect(DATA_BASE + sizeof(data) - 8, "invalid-table");
    fixture(); deny_table = 1; expect(TABLE, "invalid-table");
    fixture(); deny_table = 2; expect(TABLE, "invalid-table");
    fixture(); deny_root = true; expect(TABLE, "kernel-root");
    for (unsigned i = 0; i < 136; ++i) {
        fixture(); data[TABLE - DATA_BASE + i] ^= 1; expect(TABLE, "invalid-table");
    }
#define INVALID(change) do { fixture(); change; seal(TABLE); expect(TABLE, "invalid-table"); } while (0)
    INVALID(header.signature ^= 1);
    INVALID(header.revision = 0);
    INVALID(header.reserved = 1);
    INVALID(header.bytes = sizeof(header) - 1);
    INVALID(header.bytes = PAGE_SIZE + 1);
    INVALID(REGIONS[1].attributes |= READ_PROTECT);
    INVALID(REGIONS[1].attributes &= ~RUNTIME);
#undef INVALID
    fixture(); header.reset = 0; seal(TABLE); expect(TABLE, "runtime-entry-null");
#define RANGE(change) do { fixture(); change; seal(TABLE); expect(TABLE, "runtime-entry-range"); } while (0)
    RANGE(header.reset = DATA_BASE);
    RANGE(header.reset = MMIO_BASE);
    RANGE(header.reset = CODE_BASE + PAGE_SIZE);
    RANGE(header.reset = UINT64_MAX);
    RANGE(REGIONS[3].attributes |= READ_PROTECT);
    RANGE(REGIONS[3].attributes &= ~RUNTIME);
#undef RANGE
    fixture(); header.bytes = sizeof(header); seal(TABLE); expect(TABLE, "ready");
    fixture(); header.bytes = PAGE_SIZE; seal(TABLE); expect(TABLE, "ready");
    uint64_t crossing = DATA_BASE + PAGE_SIZE - 64;
    fixture(); seal(crossing); expect(crossing, "ready");
    fixture(); seal(crossing); g_physical_contract.count = 2; expect(crossing, "invalid-table");
    fixture(); seal(crossing); REGIONS[2].type = EFI_CONVENTIONAL_MEMORY; expect(crossing, "invalid-table");
    fixture(); seal(crossing); REGIONS[2].attributes |= READ_PROTECT; expect(crossing, "invalid-table");
}

static void summary_cases(void)
{
    fixture();
    REGIONS[4].first += PAGE_SIZE;
    REGIONS[4].end = MMIO_BASE + 2 * DEVICE_BLOCK_BYTES + 2 * PAGE_SIZE;
    REGIONS[5] = (physical_region_t){REGIONS[4].end, REGIONS[4].end + PAGE_SIZE,
        READ_PROTECT | READ_ONLY, UINT32_MAX, 0};
    ++g_physical_contract.count;
    expect(TABLE, "ready");
    efi_reset_summary_t s = efi_reset_summary();
    assert(s.regions == 6 && s.requested == 4 && s.device == 1 && s.code == 1 &&
           s.data == 2 && !s.other && s.leaves_4k == 3 + 511 + 2 && s.leaves_2m == 1);
    assert(s.read_protected == 1 && s.read_only == 3 && s.execute_protected == 1);
    fixture();
    REGIONS[0].type = UINT32_MAX;
    REGIONS[0].attributes |= RUNTIME;
    expect(TABLE, "runtime-type");
    s = efi_reset_summary();
    assert(s.other == 1 && s.regions == 5 && s.requested == 5);
}

static void mappings(unsigned pages)
{
    fixture(); g_physical_contract.ready = false; expect(TABLE, "address-space");
    fixture(); g_physical_contract.identity_retired = false; expect(TABLE, "address-space");
    fixture(); g_physical_contract.direct_map = NULL; expect(TABLE, "address-space");
    fixture(); map.features.nx = false; expect(TABLE, "address-space");
#define REJECT(reason, change) do { fixture(); change; expect(TABLE, reason); } while (0)
    REJECT("runtime-page-table", map.features.physical_bits = 35);
    REJECT("runtime-ram-range", map.intervals[1].first += PAGE_SIZE);
    REJECT("runtime-type", REGIONS[0].attributes |= RUNTIME);
    REJECT("runtime-ram-cache", REGIONS[1].attributes &= ~(uint64_t)WRITE_BACK);
    REJECT("runtime-flag", REGIONS[2].attributes &= ~RUNTIME);
    REJECT("runtime-read-protect", REGIONS[2].attributes |= READ_PROTECT);
    REJECT("runtime-entry-permission", REGIONS[3].attributes |= EXECUTE_PROTECT);
    REJECT("runtime-ram-cache", REGIONS[3].attributes &= ~(uint64_t)WRITE_BACK);
    REJECT("runtime-entry-no-mat", REGIONS[3].attributes &= ~(uint64_t)READ_ONLY);
    REJECT("runtime-device-cache", REGIONS[4].attributes &= ~(uint64_t)UNCACHED);
    REJECT("runtime-read-protect", REGIONS[4].attributes |= READ_PROTECT);
    REJECT("runtime-framebuffer", map.framebuffer = ((ram_extent_t){MMIO_BASE, MMIO_BASE + PAGE_SIZE}));
    REJECT("runtime-page-table", REGIONS[4].first = UINT64_C(1) << 47; REGIONS[4].end = REGIONS[4].first + PAGE_SIZE);
    REJECT("runtime-leaf-limit", REGIONS[4].end = MMIO_BASE + (LEAF_LIMIT - 2u) * DEVICE_BLOCK_BYTES);
    REJECT("runtime-leaf-limit", REGIONS[3].end = CODE_BASE + LEAF_LIMIT * PAGE_SIZE;
           map.intervals[1].end = REGIONS[3].end);
    REJECT("runtime-stack-map", REGIONS[4].end = MMIO_BASE + DEVICE_BLOCK_BYTES;
           stack_origin = MMIO_BASE + PAGE_SIZE);
    REJECT("runtime-framebuffer", REGIONS[4].end = MMIO_BASE + DEVICE_BLOCK_BYTES;
           map.framebuffer = ((ram_extent_t){MMIO_BASE + PAGE_SIZE, MMIO_BASE + 2 * PAGE_SIZE}));
    REJECT("runtime-stack-address", deny_stack = true);
    REJECT("runtime-stack-map", stack_origin = DATA_BASE);
    REJECT("runtime-stack-map", stack_origin = 0);
    REJECT("runtime-stack-map", stack_origin = STACK_BASE + 1);
#undef REJECT
    fixture();
    REGIONS[4].end = MMIO_BASE + (LEAF_LIMIT - 3u) * DEVICE_BLOCK_BYTES;
    expect(TABLE, "ready");
    fixture();
    REGIONS[4].end = MMIO_BASE + (49152u - 3u) * PAGE_SIZE;
    expect(TABLE, "ready");
    fixture();
    for (unsigned n = 0; n < TABLE_LIMIT; ++n) {
        physical_region_t r = REGIONS[4];
        r.first += (uint64_t)(n + 1) << 21;
        r.end = r.first + PAGE_SIZE;
        REGIONS[g_physical_contract.count++] = r;
    }
    expect(TABLE, "runtime-page-table");
    assert(allocated == TABLE_LIMIT);
    for (unsigned i = 1; i <= pages; ++i) {
        const char *failure = i == 1 ? "runtime-root" :
                              i == pages ? "runtime-stack-map" : "runtime-page-table";
        fixture(); deny_alloc = i; expect(TABLE, failure);
        assert(freed == i - 1);
        fixture(); deny_view = i; expect(TABLE, failure);
        assert(freed == i);
    }
    deny_view = 0;
    allocated = freed = 0;
    expect(TABLE, "ready");
    assert(walk(0, 4, 0) == 8);
}

/* A single coarse code descriptor contains read-only metadata, instructions
 * and writable data in three adjacent pages. */
static attributes_header_t mat;
static EfiMemoryDescriptor part[4];

static void split_fixture(void)
{
    fixture();
    REGIONS[3].end = CODE_BASE + 3 * PAGE_SIZE;
    REGIONS[3].attributes &= ~(uint64_t)READ_ONLY;
    map.intervals[1].end = REGIONS[3].end;
    header.reset += PAGE_SIZE;
    seal(TABLE);
    attributes = MAT;
    mat = (attributes_header_t){2, 3, 48, 0};
    for (unsigned i = 0; i < 4; ++i)
        part[i] = (EfiMemoryDescriptor){.Type = EFI_RUNTIME_SERVICES_CODE,
            .PhysicalStart = CODE_BASE + i * PAGE_SIZE, .NumberOfPages = 1,
            .Attribute = RUNTIME | (i == 2 ? 0 : READ_ONLY) | (i == 1 ? 0 : EXECUTE_PROTECT)};
}

static void check_split(const char *status)
{
    uint8_t *p = data + PAGE_SIZE;
    memcpy(p, &mat, sizeof(mat));
    if (mat.count <= 4 && mat.stride >= sizeof(*part) && mat.stride <= 256)
        for (unsigned i = 0; i < mat.count; ++i)
            memcpy(p + sizeof(mat) + i * mat.stride, &part[i], sizeof(*part));
    expect(TABLE, status);
    if (!strcmp(status, "ready")) {
        assert(walk(0, 4, 0) == 10);
        terminal = true;
        expected_type = 2;
        efi_reset_invoke(EFI_RESET_SHUTDOWN);
        assert(calls == 1);
    }
}

static void attributes_cases(void)
{
    split_fixture(); check_split("ready");
    split_fixture(); part[0].Attribute = RUNTIME; check_split("ready");
    split_fixture(); mat.version = 1; mat.stride = 40; check_split("ready");
    split_fixture(); mat.flags = 1; mat.stride = 256; check_split("ready");
#define BAD_HEADER(change) do { split_fixture(); change; check_split("invalid-attributes"); } while (0)
    BAD_HEADER(attributes++);
    BAD_HEADER(attributes = PAGE_SIZE);
    BAD_HEADER(attributes = MMIO_BASE);
    BAD_HEADER(REGIONS[2].attributes |= READ_PROTECT);
    BAD_HEADER(REGIONS[2].type = EFI_CONVENTIONAL_MEMORY);
    BAD_HEADER(attributes = DATA_BASE + sizeof(data) - sizeof(mat));
    BAD_HEADER(deny_table = 3);
    BAD_HEADER(deny_table = 4);
    BAD_HEADER(mat.version = 0);
    BAD_HEADER(mat.version = 3);
    BAD_HEADER(mat.flags = 2);
    BAD_HEADER(mat.count = 0);
    BAD_HEADER(mat.count = 4097);
    BAD_HEADER(mat.stride = 32);
    BAD_HEADER(mat.stride = 49);
    BAD_HEADER(mat.stride = 264);
#undef BAD_HEADER
#define BAD_SPLIT(reason, change) do { split_fixture(); change; check_split(reason); } while (0)
    BAD_SPLIT("runtime-entry-permission", header.reset = RESET_ENTRY; seal(TABLE));
    BAD_SPLIT("runtime-entry-permission", header.reset += PAGE_SIZE; seal(TABLE));
    BAD_SPLIT("runtime-entry-permission", part[1].Attribute |= EXECUTE_PROTECT);
    BAD_SPLIT("runtime-entry-no-ro", part[1].Attribute &= ~(uint64_t)READ_ONLY);
    BAD_SPLIT("attributes-flags", part[0].Attribute &= ~RUNTIME);
    BAD_SPLIT("attributes-flags", part[2].Attribute |= READ_PROTECT);
    BAD_SPLIT("attributes-type", part[1].Type = EFI_RUNTIME_SERVICES_DATA);
    BAD_SPLIT("attributes-coverage", part[0].PhysicalStart += 8);
    BAD_SPLIT("attributes-coverage", part[1].PhysicalStart = CODE_BASE);
    BAD_SPLIT("attributes-length", part[1].NumberOfPages = 0);
    BAD_SPLIT("attributes-length", part[2].NumberOfPages = UINT64_MAX);
    BAD_SPLIT("attributes-coverage", mat.count = 2);
    BAD_SPLIT("attributes-coverage", mat.count = 4);
    BAD_SPLIT("attributes-outside", mat.count = 4; part[3].PhysicalStart = MMIO_BASE + PAGE_SIZE);
    BAD_SPLIT("runtime-entry-permission", REGIONS[3].attributes |= EXECUTE_PROTECT);
#undef BAD_SPLIT
}

/* A second firmware layout stores the MAT above 4 GiB in non-runtime
 * storage. Its header straddles a boundary. Stride padding is nonzero.
 * Unknown types surround the data and code records and grant no access. */
static EfiMemoryDescriptor mixed[20];

static void mixed_fixture(unsigned version, unsigned stride)
{
    split_fixture();
    attributes = AUX_MAT;
    for (unsigned i = 0; i < 3; ++i) {
        uint64_t start = AUX_BASE + i * PAGE_SIZE;
        REGIONS[5 + i] = (physical_region_t){start, start + PAGE_SIZE,
            WRITE_BACK | EXECUTE_PROTECT, EFI_BOOT_SERVICES_DATA, 0};
    }
    g_physical_contract.count = 8;
    map.intervals[2] = (ram_interval_t){.first = AUX_BASE, .end = AUX_BASE + sizeof(aux)};
    map.count = 3;
    mat = (attributes_header_t){version, 20, stride, version == 2};
    memset(aux, 0xa5, sizeof(aux));
    for (unsigned i = 0; i < 20; ++i) {
        mixed[i] = (EfiMemoryDescriptor){.Type = UINT32_MAX, .PhysicalStart = CODE_BASE + i * PAGE_SIZE,
                                        .NumberOfPages = 1, .Attribute = RUNTIME | READ_ONLY};
    }
    mixed[0].PhysicalStart = PAGE_SIZE;
    mixed[1] = (EfiMemoryDescriptor){.Type = EFI_RUNTIME_SERVICES_DATA, .PhysicalStart = DATA_BASE,
        .NumberOfPages = 1, .Attribute = RUNTIME | READ_ONLY | EXECUTE_PROTECT};
    mixed[2] = (EfiMemoryDescriptor){.Type = EFI_RUNTIME_SERVICES_DATA, .PhysicalStart = MAT,
        .NumberOfPages = 1, .Attribute = RUNTIME | EXECUTE_PROTECT};
    mixed[3].PhysicalStart = DATA_BASE + 2 * PAGE_SIZE;
    for (unsigned i = 0; i < 3; ++i) mixed[4 + i] = part[i];
}

static void check_mixed(const char *status)
{
    uint8_t *p = aux + (AUX_MAT - AUX_BASE);
    memcpy(p, &mat, sizeof(mat));
    for (unsigned i = 0; i < mat.count; ++i)
        memcpy(p + sizeof(mat) + i * mat.stride, &mixed[i], sizeof(*mixed));
    expect(TABLE, status);
    if (strcmp(status, "ready")) return;
    assert(walk(0, 4, 0) == 10);
    assert(runtime.leaves_4k == 6 && runtime.leaves_2m == 0);
    terminal = true;
    for (unsigned i = 0; i < 3; ++i) {
        expected_type = i;
        efi_reset_invoke(kinds[i]);
        assert(calls == i + 1);
    }
    for (unsigned i = 0; i < 2; ++i) {
        header.reset = i ? DATA_BASE : 0;
        seal(TABLE);
        assert(!efi_reset_ready());
        for (unsigned j = 0; j < 3; ++j) efi_reset_invoke(kinds[j]);
        assert(calls == 3);
    }
}

static void mixed_cases(void)
{
    for (unsigned v = 1; v <= 2; ++v) {
        for (unsigned stride = 40; stride <= 256; stride += 8) {
            mixed_fixture(v, stride);
            check_mixed("ready");
        }
    }
#define MIX(reason, change) do { mixed_fixture(2, 256); change; check_mixed(reason); } while (0)
    MIX("invalid-attributes", change_header = true);
    MIX("invalid-attributes", REGIONS[6].attributes |= READ_PROTECT);
    MIX("invalid-attributes", REGIONS[7].attributes |= READ_PROTECT);
    MIX("invalid-attributes", REGIONS[7].type = EFI_CONVENTIONAL_MEMORY);
    MIX("invalid-attributes", --g_physical_contract.count);
    MIX("attributes-length", mixed[1].NumberOfPages = 2);
    MIX("attributes-coverage", mixed[2].PhysicalStart = DATA_BASE);
    MIX("attributes-coverage", mixed[5].Type = UINT32_MAX);
    MIX("attributes-type", mixed[5].Type = EFI_RUNTIME_SERVICES_DATA);
    MIX("attributes-flags", mixed[5].Attribute = READ_ONLY);
    MIX("attributes-flags", mixed[5].Attribute |= WRITE_BACK);
    MIX("runtime-entry-permission", mixed[5].Attribute |= EXECUTE_PROTECT);
    MIX("runtime-entry-no-ro", mixed[5].Attribute = RUNTIME);
    MIX("runtime-entry-no-ro", mat.count = 4);
    MIX("runtime-entry-no-ro", mat.count = 1);
    MIX("attributes-outside", mixed[19].Type = EFI_RUNTIME_SERVICES_CODE;
         mixed[19].PhysicalStart = AUX_BASE);
    MIX("invalid-table", memset(data + TABLE - DATA_BASE + offsetof(runtime_prefix_t, reset),
                                0, sizeof(header.reset)));
#undef MIX
}

int main(void)
{
    unsigned pages = success();
    tables();
    mappings(pages);
    summary_cases();
    attributes_cases();
    unsigned base_cases = cases;
    mixed_cases();
    printf("EFI_RESET cases=%u private_pages=%u status=PASS\n", base_cases, pages);
    printf("EFI_MAT mixed_cases=%u versions=2 strides=28 status=PASS\n", cases - base_cases);
    return 0;
}
