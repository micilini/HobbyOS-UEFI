/* Real GNU-EFI handoff code. The mock supplies only firmware, UART and entry. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <string.h>
#include "../bootloader/src/mem.c"
#include "../bootloader/src/starter.c"
#include "../bootloader/src/legacy_bios.h"

typedef union {
    struct {
        Framebuffer fb;
        Psf1_Font font;
        Psf1_Header header;
        SimpleImage logo;
        UINT8 glyphs[8192], pixels[256];
    };
    UINT8 bytes[4 * EFI_PAGE_SIZE];
} Inputs;

#define ARENA_PAGES 96u
static _Alignas(EFI_PAGE_SIZE) UINT8 arena[ARENA_PAGES][EFI_PAGE_SIZE];
static _Alignas(EFI_PAGE_SIZE) Inputs inputs;
static _Alignas(EFI_PAGE_SIZE) UINT8 rsdp[2*EFI_PAGE_SIZE]; /* second page absent from the map */
typedef union {
    struct {
        EFI_SYSTEM_TABLE system;
        EFI_RUNTIME_SERVICES runtime;
        EFI_CONFIGURATION_TABLE entries[3];
        RuntimeProperties properties[2];
        UINT64 attributes[2];
        UINT8 entry3[24], entry2[31], records[512];
    };
    UINT8 bytes[EFI_PAGE_SIZE];
} FirmwarePage;
static FirmwarePage *firmware;
EFI_SYSTEM_TABLE *SystemTable;
static Inputs *high;
static UINT8 *high_rsdp;
static BootInfo source;
static EFI_HANDLE image = &source;
static jmp_buf done;
static unsigned checks;

enum Fault {
    OK, ZERO_PAGES, UNALIGNED, WRAP_PAGES, OVERLAP, ABOVE_CEILING, EXACT_CEILING,
    WRONG_ARENA_TYPE, WRONG_PAYLOAD_TYPE, WRONG_RSDP_TYPE, SHORT_LAST,
    EXCESS_SIZE, EMPTY_MAP, STALE_RESIZE, STALE_OVERLAP, STALE_ALL, EXIT_ERROR,
    READ_ERROR, READ_WARNING, FAIL_ALLOC, FAIL_FREE, CORRUPT_COPY, CORRUPT_HEADER
};
static struct {
    enum Fault fault;
    UINTN stride, count, last_key, used;
    UINT32 version, rsdp_type;
    UINT32 runtime_type;
    BOOLEAN runtime_flag, withdraw_on_retry, remove_config_on_retry;
    EFI_PHYSICAL_ADDRESS forced_page;
    BOOLEAN force_page, current, entered;
    unsigned attempts, reads, releases, allocations, gop, writes;
    EFI_STATUS reported;
    char trace[128];
    UINTN events;
} mock;

static void event(char op)
{
    assert(!mock.entered && mock.events+1 < sizeof(mock.trace));
    mock.trace[mock.events++] = op;
    mock.trace[mock.events] = 0;
}

static EFI_STATUS EFIAPI allocate(EFI_ALLOCATE_TYPE type, EFI_MEMORY_TYPE pool,
                                 UINTN pages, EFI_PHYSICAL_ADDRESS *address)
{
    event('A');
    assert(type == AllocateMaxAddress && pool == EfiLoaderData && *address == UINT32_MAX);
    ++mock.allocations;
    mock.current = FALSE;
    if (mock.fault == FAIL_ALLOC) return EFI_OUT_OF_RESOURCES;
    if (mock.force_page) {
        *address = mock.forced_page;
        return EFI_SUCCESS;
    }
    assert(pages && pages <= ARENA_PAGES - mock.used);
    *address = (UINTN)arena[mock.used];
    mock.used += pages;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI release(EFI_PHYSICAL_ADDRESS address, UINTN pages)
{
    event('F');
    assert(!(address & EFI_PAGE_MASK) && pages);
    ++mock.releases;
    mock.current = FALSE;
    if (mock.force_page) {
        assert(address == mock.forced_page);
    } else if (mock.fault == FAIL_FREE && mock.releases == 2) {
        assert(address == (UINTN)arena[mock.used-pages]);
    } else {
        assert(address == (UINTN)storage && pages == EFI_SIZE_TO_PAGES(capacity));
        if (mock.fault == FAIL_FREE) return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

static void descriptor(UINT8 *data, UINTN i, UINT32 type, UINTN address, UINTN pages)
{
    assert(i < mock.count);
    EfiMemoryDescriptor d = {.Type=type, .PhysicalStart=address, .NumberOfPages=pages};
    memcpy(data+i*mock.stride, &d, sizeof(d));
}

static EFI_STATUS EFIAPI get_map(UINTN *size, EFI_MEMORY_DESCRIPTOR *buffer,
                                UINTN *key, UINTN *stride, UINT32 *version)
{
    event('G');
    assert(*size == capacity && buffer == storage);
    ++mock.reads;
    mock.current = FALSE;
    *key = 0x4000 + mock.reads;
    *stride = mock.stride;
    *version = mock.version;
    if (mock.fault == READ_ERROR) return EFI_DEVICE_ERROR;
    if (mock.fault == READ_WARNING) return EFI_WARN_BUFFER_TOO_SMALL;
    *size = mock.count * mock.stride;
    if (*size > capacity) return EFI_BUFFER_TOO_SMALL;
    if (mock.fault == EXCESS_SIZE) { *size = capacity+1; return EFI_SUCCESS; }
    if (mock.fault == EMPTY_MAP) { *size = 0; return EFI_SUCCESS; }
    if (*stride < sizeof(EfiMemoryDescriptor)) return EFI_SUCCESS;
    assert(buffer && mock.count >= 8);
    UINT8 *data = (UINT8 *)buffer;
    memset(data, 0xa5, *size);
    /* Unsorted. The glyph payload crosses an adjacent descriptor boundary. */
    descriptor(data, 0, EfiLoaderData, (UINTN)arena[2], ARENA_PAGES-2);
    descriptor(data, 1, mock.rsdp_type, (UINTN)rsdp, 1);
    descriptor(data, 2, EfiLoaderData, (UINTN)high, 4);
    descriptor(data, 3, EfiLoaderData, (UINTN)inputs.bytes+EFI_PAGE_SIZE, 3);
    descriptor(data, 4, EfiLoaderData, (UINTN)arena[0], 2);
    descriptor(data, 5, EfiLoaderData, (UINTN)&inputs, 1);
    descriptor(data, 6, EfiACPIReclaimMemory, (UINTN)high_rsdp, 1);
    for (UINTN i = 7; i < mock.count; ++i)
        descriptor(data, i, EfiReservedMemoryType, (UINT64_C(1)<<40)+i*EFI_PAGE_SIZE, 1);
    if (SystemTable) {
        descriptor(data, 7, mock.runtime_type, (UINTN)firmware, 1);
        if (mock.runtime_flag && !(mock.withdraw_on_retry && mock.attempts))
            ((EfiMemoryDescriptor *)(data + 7*mock.stride))->Attribute = EFI_MEMORY_RUNTIME;
    }
    switch (mock.fault) {
        case ZERO_PAGES: descriptor(data, 7, 0, 0, 0); break;
        case UNALIGNED: descriptor(data, 7, 0, 42, 1); break;
        case WRAP_PAGES: descriptor(data, 7, 0, 0, UINT64_MAX); break;
        case OVERLAP: descriptor(data, 7, 0, (UINTN)arena[1], 2); break;
        case ABOVE_CEILING: descriptor(data, 7, 0, (UINT64_C(1)<<48)-4096, 2); break;
        case EXACT_CEILING: descriptor(data, 7, 0, (UINT64_C(1)<<48)-4096, 1); break;
        case WRONG_ARENA_TYPE: descriptor(data, 4, EfiConventionalMemory, (UINTN)arena[0], 2); break;
        case WRONG_PAYLOAD_TYPE:
            descriptor(data, 3, EfiBootServicesData, (UINTN)inputs.bytes+EFI_PAGE_SIZE, 3);
            break;
        case WRONG_RSDP_TYPE: descriptor(data, 1, EfiConventionalMemory, (UINTN)rsdp, 1); break;
        case SHORT_LAST: --*size; break;
        default: break;
    }
    mock.current = TRUE;
    mock.last_key = *key;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI exit_services(EFI_HANDLE handle, UINTN key)
{
    assert(mock.current && key == mock.last_key && handle == image);
    assert(mock.events && mock.trace[mock.events-1] == 'G');
    event('X');
    ++mock.attempts;
    mock.current = FALSE;
    if (mock.fault == EXIT_ERROR) return EFI_DEVICE_ERROR;
    if (mock.fault == STALE_ALL) return EFI_INVALID_PARAMETER;
    if (mock.fault == STALE_RESIZE || mock.fault == STALE_OVERLAP) {
        if (mock.remove_config_on_retry) SystemTable->NumberOfTableEntries = 0;
        mock.stride = 256;
        mock.count = HOBBYOS_EFI_DESCRIPTORS;
        mock.fault = mock.fault == STALE_OVERLAP ? OVERLAP : OK;
        return EFI_INVALID_PARAMETER;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI watchdog(UINTN timeout, UINT64 code, UINTN size, CHAR16 *data)
{
    assert(!mock.attempts && !timeout && !code && !size && !data);
    event('W');
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES services = {.AllocatePages=allocate, .FreePages=release,
    .GetMemoryMap=get_map, .ExitBootServices=exit_services, .SetWatchdogTimer=watchdog};
EFI_BOOT_SERVICES *BS = &services;

void CopyMem(void *dst, const void *src, UINTN bytes)
{
    assert(!mock.gop && !mock.attempts);
    memcpy(dst, src, bytes);
    if (mock.fault == CORRUPT_COPY && bytes == sizeof(HandoffRecords))
        ((HandoffRecords *)dst)->info.header.magic ^= 1;
}
INTN CompareMem(const void *a, const void *b, UINTN bytes)
{
    assert(!mock.gop && !mock.attempts);
    return memcmp(a,b,bytes);
}
UINTN Print(const CHAR16 *fmt, ...)
{
    assert(fmt && !mock.gop && !mock.attempts);
    event('P');
    return 0;
}
void gop_begin_handoff(void)
{
    assert(!mock.gop && !mock.attempts);
    event('D');
    ++mock.gop;
    if (mock.fault == CORRUPT_HEADER)
        ((HandoffRecords *)arena[2])->info.header.total_bytes--;
}
void serial_write_all(const BootInfo *info, const char *text)
{
    assert(info == &source && text);
    event('S');
    if (mock.writes++ == 0)
        assert(strstr(text, mock.gop ? "final memory map/exit" : "low handoff"));
    else {
        assert(mock.writes == 2 && !strcmp(text, "\n") && mock.reported != EFI_SUCCESS);
        longjmp(done, 2);
    }
}
void serial_write_hex64_all(const BootInfo *info, uint64_t status)
{
    assert(info == &source && mock.writes == 1 && status != EFI_SUCCESS);
    event('H');
    mock.reported = status;
}

static void enter(BootInfo *info)
{
    assert(mock.gop == 1 && mock.attempts && info->memory_map->MapKey == mock.last_key);
    assert(valid_handoff(info, info->memory_map) && !mock.writes);
    event('K');
    mock.entered = TRUE;
    longjmp(done, 1);
}

static void reset(void)
{
    owner = NULL;
    SystemTable = NULL;
    capacity = 0;
    storage = NULL;
    memset(&mock, 0, sizeof(mock));
    mock.count = 8;
    mock.stride = 48;
    mock.version = EFI_MEMORY_DESCRIPTOR_VERSION;
    mock.rsdp_type = EfiACPIReclaimMemory;
    memset(arena, 0, sizeof(arena));
    memset(&inputs, 0, sizeof(inputs));
    inputs.fb = (Framebuffer){(void *)(UINT64_C(1)<<36), 1024*768*4, 1024, 768, 1024};
    inputs.font = (Psf1_Font){&inputs.header, inputs.glyphs};
    inputs.header = (Psf1_Header){{0x36,0x04}, 3, 16};
    inputs.logo = (SimpleImage){8, 8, sizeof(inputs.pixels), inputs.pixels};
    memset(inputs.glyphs, 0xbe, sizeof(inputs.glyphs));
    memset(inputs.pixels, 0xfa, sizeof(inputs.pixels));
    memcpy(high, &inputs, sizeof(inputs));
    memset(rsdp, 0, sizeof(rsdp));
    memcpy(rsdp, "RSD PTR ", 8);
    rsdp[15] = 2;
    rsdp[20] = 36;
    memcpy(high_rsdp, rsdp, EFI_PAGE_SIZE);
    source = (BootInfo){.header=HOBBYOS_BOOT_HEADER_INIT, .framebuffer=&inputs.fb,
        .font=&inputs.font, .logo=&inputs.logo, .rsdp=rsdp, .memory_map=get_memory_map()};
    assert(source.memory_map && mock.reads == 2 && mock.used == 2);
    mock.events = 0;
    mock.trace[0] = 0;
}

static BootInfo *prepare(void)
{
    BootInfo *out = NULL;
    assert(prepare_low(&source, &out) == EFI_SUCCESS && out && out != &source);
    assert(out->memory_map == source.memory_map && out->framebuffer != source.framebuffer);
    assert(out->framebuffer->BaseAddress == source.framebuffer->BaseAddress);
    assert(!memcmp(&out->header, &source.header, sizeof(source.header)));
    mock.events = 0;
    mock.trace[0] = 0;
    return out;
}

static void expect_preparation(EFI_STATUS expected)
{
    BootInfo *out = NULL;
    EFI_STATUS status = prepare_low(&source, &out);
    if (status != expected)
        fprintf(stderr, "prepare case %u returned %lx expected %lx\n", checks+1, status, expected);
    assert(status == expected && !out && !mock.attempts);
    ++checks;
}

static void expect_exit(BootInfo *low, EFI_STATUS expected, unsigned attempts)
{
    EFI_STATUS status = exit_with_map(image, low);
    if (status != expected || mock.attempts != attempts)
        fprintf(stderr, "exit case %u returned %lx expected %lx log %s\n", checks+1, status, expected, mock.trace);
    assert(status == expected && mock.attempts == attempts);
    if (expected == EFI_SUCCESS)
        assert(low->memory_map->MapKey == mock.last_key && mock.reads >= 4);
    ++checks;
}

static unsigned protocol_case;

static EFI_STATUS EFIAPI locate_legacy(EFI_GUID *guid, void *registration, void **interface)
{
    const unsigned char expected[] = {0x3d,0x1e,0x9a,0xdb,0xcb,0x45,0xbb,0x4a,
                                      0x85,0x3b,0xe5,0x38,0x7f,0xdb,0x2e,0x2d};
    assert(!memcmp(guid, expected, sizeof(expected)) && !registration && !*interface);
    if (protocol_case & 1) *interface = &protocol_case;
    return protocol_case & 2 ? EFI_NOT_FOUND : EFI_SUCCESS;
}

static void legacy_handoff(void)
{
    EFI_BOOT_SERVICES services = {0};
    assert(!legacy_bios_present(NULL) && !legacy_bios_present(&services));
    services.LocateProtocol = locate_legacy;
    for (protocol_case = 0; protocol_case < 4; ++protocol_case) {
        reset();
        if (legacy_bios_present(&services)) source.header.required_flags |= BOOT_INFO_LEGACY_BIOS_PRESENT;
        BootInfo *low = prepare();
        expect_exit(low, EFI_SUCCESS, 1);
        assert(low->header.required_flags == (protocol_case == 1 ? 2u : 0u));
    }
    for (unsigned bit = 0; bit < 32; ++bit) {
        BootInfoHeader h = HOBBYOS_BOOT_HEADER_INIT;
        h.required_flags = UINT32_C(1) << bit;
        assert(hobbyos_boot_header_valid(&h) == (bit == 1));
        h.required_flags |= BOOT_INFO_LEGACY_BIOS_PRESENT;
        assert(hobbyos_boot_header_valid(&h) == (bit == 1));
    }
    puts("PASS CSM discovery, header flags and copy across ExitBootServices");
}

static void runtime_handoff(void)
{
    const EFI_GUID guid = {
        0xeb66918a, 0x7eef, 0x402a, {0x84, 0x2e, 0x93, 0x1d, 0x21, 0xc3, 0x8a, 0xe9}
    };
    enum { SUPPORTED, NO_PROPERTIES, NO_ENTRIES, RESIZED, WITHDRAWN, NO_TABLE,
           BAD_SIGNATURE, SHORT_HEADER, RESERVED, NO_RUNTIME, NOT_RUNTIME, WRONG_TYPE,
           SHORT_RUNTIME, MISALIGNED, TOO_MANY, SHORT_CONFIG, NULL_PROPERTIES,
           SHORT_PROPERTIES, BAD_VERSION, BAD_LENGTH, UNKNOWN_BITS, NO_RESET,
           DUPLICATE, CONFLICT };
    reset();
    assert(source.header.version == 2 && source.header.total_bytes == 656);
    source.header.version = 1;
    source.header.total_bytes = 320;
    expect_preparation(EFI_INCOMPATIBLE_VERSION);
    for (int test = SUPPORTED; test <= CONFLICT; ++test) {
        reset();
        source.efi_runtime_table = UINT64_MAX; /* Ignore an unverified caller value. */
        source.efi_memory_attributes = UINT64_MAX;
        *firmware = (FirmwarePage){0};
        SystemTable = &firmware->system;
        SystemTable->Hdr.Signature = EFI_SYSTEM_TABLE_SIGNATURE;
        SystemTable->Hdr.HeaderSize = sizeof(*SystemTable);
        SystemTable->RuntimeServices = &firmware->runtime;
        SystemTable->NumberOfTableEntries = 2;
        SystemTable->ConfigurationTable = firmware->entries;
        firmware->properties[0] = (RuntimeProperties){1, 8, 0x0400};
        firmware->properties[1] = (RuntimeProperties){1, 8, 0x3bff};
        firmware->entries[0] = (EFI_CONFIGURATION_TABLE){guid, NULL};
        firmware->entries[0].VendorGuid.Data4[7] ^= 1;
        firmware->entries[1] = (EFI_CONFIGURATION_TABLE){guid, &firmware->properties[0]};
        mock.runtime_type = EfiRuntimeServicesData;
        mock.runtime_flag = TRUE;
        unsigned attempts = 1;
        switch (test) {
            case SUPPORTED: firmware->properties[0].supported = 0x3fff; break;
            case NO_PROPERTIES: SystemTable->NumberOfTableEntries = 1; break;
            case NO_ENTRIES: SystemTable->NumberOfTableEntries = 0; SystemTable->ConfigurationTable = NULL; break;
            case RESIZED: case WITHDRAWN:
                mock.fault = STALE_RESIZE;
                mock.withdraw_on_retry = test == WITHDRAWN;
                attempts = 2;
                break;
            case NO_TABLE: SystemTable = NULL; break;
            case BAD_SIGNATURE: SystemTable->Hdr.Signature ^= 1; break;
            case SHORT_HEADER: --SystemTable->Hdr.HeaderSize; break;
            case RESERVED: SystemTable->Hdr.Reserved = 1; break;
            case NO_RUNTIME: SystemTable->RuntimeServices = NULL; break;
            case NOT_RUNTIME: mock.runtime_flag = FALSE; break;
            case WRONG_TYPE: mock.runtime_type = EfiBootServicesData; break;
            case SHORT_RUNTIME: SystemTable->RuntimeServices = (void *)(firmware->bytes + EFI_PAGE_SIZE - 8); break;
            case MISALIGNED: SystemTable->RuntimeServices = (void *)(firmware->bytes + 1); break;
            case TOO_MANY: SystemTable->NumberOfTableEntries = UINTPTR_MAX; break;
            case SHORT_CONFIG: SystemTable->ConfigurationTable = (void *)(rsdp + EFI_PAGE_SIZE - 8); break;
            case NULL_PROPERTIES: firmware->entries[1].VendorTable = NULL; break;
            case SHORT_PROPERTIES: firmware->entries[1].VendorTable = rsdp + EFI_PAGE_SIZE - 4; break;
            case BAD_VERSION: firmware->properties[0].version = 2; break;
            case BAD_LENGTH: firmware->properties[0].length = 7; break;
            case UNKNOWN_BITS: firmware->properties[0].supported |= 0x4000; break;
            case NO_RESET: firmware->entries[1].VendorTable = &firmware->properties[1]; break;
            case DUPLICATE: case CONFLICT:
                SystemTable->NumberOfTableEntries = 3;
                firmware->entries[2] = (EFI_CONFIGURATION_TABLE){guid, &firmware->properties[test == CONFLICT]};
                break;
        }
        BootInfo *low = prepare();
        expect_exit(low, EFI_SUCCESS, attempts);
        UINT64 expected = test <= RESIZED ? (UINTN)&firmware->runtime : 0;
        if (low->efi_runtime_table != expected)
            fprintf(stderr, "runtime handoff case %d returned %lx expected %lx\n",
                    test, low->efi_runtime_table, expected);
        assert(low->efi_runtime_table == expected);
        assert(!low->efi_memory_attributes);
        assert(!memcmp(&low->platform, &(HobbyOSPlatformId){0}, sizeof(low->platform)));
        assert(!strcmp(mock.trace, attempts == 2 ? "GXGAFGX" : "GX"));
    }
    puts("PASS BootInfo v2, high runtime table, reset capability, malformed metadata and stale retry");
}

static void attributes_handoff(void)
{
    static const EFI_GUID guid = {
        0xdcfa911d, 0x26eb, 0x469f, {0xa2, 0x20, 0x38, 0xb7, 0xdc, 0x46, 0x12, 0x20}
    };
    static const EFI_GUID properties = {
        0xeb66918a, 0x7eef, 0x402a, {0x84, 0x2e, 0x93, 0x1d, 0x21, 0xc3, 0x8a, 0xe9}
    };
    enum { HIGH, LOW, AT_END, STALE, REMOVED, UNKNOWN, MISSING, NULL_MAT, BAD_ALIGNMENT,
           SHORT, WRAPPED, BAD_MAPPING, SECOND, DIFFERENT, RESET_DISABLED };
    for (int test = HIGH; test <= RESET_DISABLED; ++test) {
        reset();
        source.efi_memory_attributes = UINT64_MAX;
        *firmware = (FirmwarePage){0};
        SystemTable = &firmware->system;
        SystemTable->Hdr.Signature = EFI_SYSTEM_TABLE_SIGNATURE;
        SystemTable->Hdr.HeaderSize = sizeof(*SystemTable);
        SystemTable->RuntimeServices = &firmware->runtime;
        SystemTable->ConfigurationTable = firmware->entries;
        SystemTable->NumberOfTableEntries = 2;
        firmware->properties[0] = (RuntimeProperties){1,8,0x0400};
        firmware->entries[0] = (EFI_CONFIGURATION_TABLE){guid, firmware->attributes};
        firmware->entries[1] = (EFI_CONFIGURATION_TABLE){properties, &firmware->properties[0]};
        mock.runtime_type = EfiRuntimeServicesData;
        mock.runtime_flag = TRUE;
        unsigned attempts = 1;
        switch (test) {
            case HIGH: break;
            case LOW: firmware->entries[0].VendorTable = inputs.bytes + 3*EFI_PAGE_SIZE; break;
            case AT_END: firmware->entries[0].VendorTable = rsdp + EFI_PAGE_SIZE - 16; break;
            case STALE: case REMOVED:
                mock.fault = STALE_RESIZE;
                mock.remove_config_on_retry = test == REMOVED;
                attempts = 2;
                break;
            case UNKNOWN: firmware->entries[0].VendorGuid.Data4[7] ^= 1; break;
            case MISSING: SystemTable->NumberOfTableEntries = 0; break;
            case NULL_MAT: firmware->entries[0].VendorTable = NULL; break;
            case BAD_ALIGNMENT: firmware->entries[0].VendorTable = firmware->bytes + 1; break;
            case SHORT: firmware->entries[0].VendorTable = rsdp + EFI_PAGE_SIZE - 8; break;
            case WRAPPED: firmware->entries[0].VendorTable = (void *)(UINTPTR_MAX-7); break;
            case BAD_MAPPING:
                firmware->entries[0].VendorTable = rsdp + 112;
                mock.rsdp_type = EfiConventionalMemory;
                break;
            case SECOND: case DIFFERENT:
                SystemTable->NumberOfTableEntries = 3;
                firmware->entries[2] = firmware->entries[0];
                if (test == DIFFERENT) firmware->entries[2].VendorTable = rsdp + 112;
                break;
            case RESET_DISABLED: firmware->properties[0].supported = 0; break;
        }
        BootInfo *low = prepare();
        expect_exit(low, EFI_SUCCESS, attempts);
        assert(low->efi_runtime_table == (test <= MISSING ? (UINTN)&firmware->runtime : 0));
        assert(low->efi_memory_attributes == (test <= STALE ? (UINTN)firmware->entries[0].VendorTable : 0));
        assert(!strcmp(mock.trace, attempts == 2 ? "GXGAFGX" : "GX"));
    }
    puts("PASS EFI attributes header extent, optionality, ambiguity, retry and runtime veto");
}

static void checksum(UINT8 *bytes, UINTN size, UINTN index)
{
    UINT8 sum = 0;
    bytes[index] = 0;
    for (UINTN i = 0; i < size; ++i) sum += bytes[i];
    bytes[index] = (UINT8)-sum;
}

static void write_number(UINT8 *dest, UINTN width, UINT64 value)
{
    for (UINTN i = 0; i < width; ++i) dest[i] = (UINT8)(value >> (8*i));
}

/* Synthetic records are deliberately unaligned. The extra strings and UUID
 * bytes must not reach any byte of the handed-off model identity. */
static UINTN model_table(UINT8 *data, const char *product, UINTN *system, UINTN *board)
{
    static const UINT8 bios[18] = {0,18,0,0,1,2};
    static const UINT8 machine[27] = {1,27,1,0,1,2,0,3,[8 ... 23]=0x5a};
    static const UINT8 base[15] = {2,15,2,0,1,2,0,3,4,[13]=10};
    static const UINT8 end[] = {127,4,3,0,0,0};
    static const char version[] = "Firmware\0R1.02\0";
    static const char manufacturer[] = "Acme Systems";
    static const char serial[] = "not-for-export\0";
    static const char model[] = "Acme Boards\0Rev B\0hidden-serial\0hidden-asset\0";
    UINTN n = 0;
#define PUT(item) do { memcpy(data+n, (item), sizeof(item)); n += sizeof(item); } while (0)
    PUT(bios);
    PUT(version);
    *system = n;
    PUT(machine);
    PUT(manufacturer);
    memcpy(data+n, product, strlen(product)+1);
    n += strlen(product)+1;
    PUT(serial);
    *board = n;
    PUT(base);
    PUT(model);
    PUT(end);
#undef PUT
    assert(n < 512);
    return n;
}

static void model_handoff(void)
{
    static const EFI_GUID v2 = SMBIOS_TABLE_GUID, v3 = SMBIOS3_TABLE_GUID;
    enum { WIDE, LEGACY, BOTH, REVERSED, RUNTIME_MISSING, LONGEST, OVERLONG,
           CONTROL_CHAR, BLANK, NO_INDEX, SERIAL_ALIAS, ASSET_ALIAS, MANY_BOARDS,
           NO_BIOS, NO_RECORDS, TABLE_MAXIMUM, LAST_BYTE, RESIZE, REMOVED,
           NO_GUID, DUP_GUID, CONFLICTING_MODELS, BAD_SECOND_TABLE, NO_ENTRY,
           SHORT_ENTRY, WRONG_GUID, ANCHOR3, LENGTH3, MAJOR3, REVISION3, RESERVED3,
           CHECKSUM3, ANCHOR2, LENGTH2, MAJOR2, CHECKSUM2, INTERMEDIATE_ANCHOR,
           INTERMEDIATE_CHECKSUM, COUNT_LOW, COUNT_HIGH, RECORD_TOO_LARGE, LEGACY_WRAP,
           ZERO_SIZE, OVERSIZE, NULL_BASE, HIGH_BASE, MAP_END, WRONG_MEMORY,
           SHORT_TABLE, BAD_INDEX, SHORT_BIOS, SHORT_SYSTEM, SHORT_BOARD, BAD_RECORD,
           NO_TERMINATOR, NO_END, BAD_END, END_STRINGS, EXTRA_BYTES, DUP_SYSTEM };
    for (int test = WIDE; test <= DUP_SYSTEM; ++test) {
        reset();
        memset(&source.platform, 0x75, sizeof(source.platform));
        *firmware = (FirmwarePage){0};
        SystemTable = &firmware->system;
        SystemTable->Hdr.Signature = EFI_SYSTEM_TABLE_SIGNATURE;
        SystemTable->Hdr.HeaderSize = sizeof(*SystemTable);
        SystemTable->ConfigurationTable = firmware->entries;
        SystemTable->NumberOfTableEntries = 1;
        SystemTable->RuntimeServices = &firmware->runtime;
        mock.runtime_type = EfiRuntimeServicesData;
        mock.runtime_flag = TRUE;
        HobbyOSPlatformId expected = {"Acme Systems","Workstation","Acme Boards","Rev B","R1.02"};
        UINT8 *data = firmware->records+1, *small = inputs.bytes+3*EFI_PAGE_SIZE+1;
        UINT8 *ep3 = firmware->entry3, *ep2 = firmware->entry2;
        char full[66];
        memset(full, 'A', sizeof(full));
        full[test == LONGEST ? 63 : 64] = 0;
        const char *product = test == LONGEST || test == OVERLONG ? full :
                              test == CONTROL_CHAR ? "test\nmodel" : test == BLANK ? "   " : "Workstation";
        UINTN sys, board, size = model_table(data, product, &sys, &board);
        memcpy(small, data, size);
        memcpy(ep3, "_SM3_", 5);
        ep3[6] = 24; ep3[7] = 3; ep3[8] = 5; ep3[10] = 1;
        write_number(ep3+12, 4, size);
        write_number(ep3+16, 8, (UINTN)data);
        memcpy(ep2, "_SM_", 4);
        ep2[5] = 31; ep2[6] = 2; ep2[7] = 8;
        write_number(ep2+8, 2, size);
        memcpy(ep2+16, "_DMI_", 5);
        write_number(ep2+22, 2, size);
        write_number(ep2+24, 4, (UINTN)small);
        ep2[28] = 4; ep2[30] = 0x28;
        EFI_CONFIGURATION_TABLE a = {v3,ep3}, b = {v2,ep2};
        BOOLEAN legacy = test == LEGACY || (test >= ANCHOR2 && test <= LEGACY_WRAP) ||
                         test == EXTRA_BYTES;
        firmware->entries[0] = legacy ? b : a;
        if (test == BOTH || test == REVERSED || test == CONFLICTING_MODELS || test == BAD_SECOND_TABLE) {
            SystemTable->NumberOfTableEntries = 2;
            firmware->entries[0] = test == REVERSED ? b : a;
            firmware->entries[1] = test == REVERSED ? a : b;
        }
        unsigned attempts = 1;
        switch (test) {
            case WIDE: case LEGACY: case BOTH: case REVERSED: break;
            case RUNTIME_MISSING: SystemTable->RuntimeServices = NULL; break;
            case LONGEST: memcpy(expected.product, full, 64); break;
            case NO_INDEX: data[sys+5] = 0; break;
            case SERIAL_ALIAS: data[sys+5] = 3; break;
            case ASSET_ALIAS: data[board+5] = 4; memset(expected.board, 0, 64); break;
            case OVERLONG: case CONTROL_CHAR: case BLANK: break;
            case MANY_BOARDS:
                memmove(data+size-6, data+board, size-board);
                write_number(ep3+12, 4, 2*size-board-6);
                memset(expected.board, 0, 64);
                memset(expected.board_vendor, 0, 64);
                break;
            case NO_BIOS: data[0] = 126; memset(expected.bios_version, 0, 64); break;
            case NO_RECORDS: write_number(ep3+16, 8, (UINTN)(data+size-6)); break;
            case TABLE_MAXIMUM: write_number(ep3+12, 4, 500); break;
            case LAST_BYTE:
                memmove(firmware->bytes + EFI_PAGE_SIZE - size, data, size);
                write_number(ep3+16, 8, (UINTN)(firmware->bytes + EFI_PAGE_SIZE - size));
                break;
            case RESIZE: case REMOVED:
                mock.fault = STALE_RESIZE;
                mock.remove_config_on_retry = test == REMOVED;
                attempts = 2;
                break;
            case NO_GUID: firmware->entries[0].VendorGuid.Data1 ^= 1; break;
            case DUP_GUID: firmware->entries[1] = a; SystemTable->NumberOfTableEntries = 2; break;
            case CONFLICTING_MODELS: small[sys+27] ^= 1; break;
            case BAD_SECOND_TABLE: case CHECKSUM3: case CHECKSUM2: case INTERMEDIATE_CHECKSUM: break;
            case NO_ENTRY: firmware->entries[0].VendorTable = NULL; break;
            case SHORT_ENTRY: firmware->entries[0].VendorTable = rsdp + EFI_PAGE_SIZE - 23; break;
            case WRONG_GUID: firmware->entries[0].VendorGuid = v2; break;
            case ANCHOR3: ep3[3] ^= 1; break;
            case LENGTH3: ep3[6] = 23; break;
            case MAJOR3: ep3[7] = 2; break;
            case REVISION3: ep3[10] = 2; break;
            case RESERVED3: ep3[11] = 1; break;
            case ANCHOR2: ep2[2] ^= 1; break;
            case LENGTH2: ep2[5] = 30; break;
            case MAJOR2: ep2[6] = 0; break;
            case INTERMEDIATE_ANCHOR: ep2[17] ^= 1; break;
            case COUNT_LOW: ep2[28]--; break;
            case COUNT_HIGH: ep2[28]++; break;
            case RECORD_TOO_LARGE: write_number(ep2+8, 2, 6); break;
            case LEGACY_WRAP: write_number(ep2+24, 4, UINT32_MAX-1); break;
            case ZERO_SIZE: write_number(ep3+12, 4, 0); break;
            case OVERSIZE: write_number(ep3+12, 4, 1024*1024+1); break;
            case NULL_BASE: write_number(ep3+16, 8, 0); break;
            case HIGH_BASE: write_number(ep3+16, 8, UINT64_MAX-1); break;
            case MAP_END: write_number(ep3+16, 8, (UINTN)(rsdp + EFI_PAGE_SIZE - size + 1)); break;
            case WRONG_MEMORY:
                memcpy(rsdp+100, data, size);
                write_number(ep3+16, 8, (UINTN)(rsdp+100));
                mock.rsdp_type = EfiConventionalMemory;
                break;
            case SHORT_TABLE: write_number(ep3+12, 4, size-1); break;
            case BAD_INDEX: data[sys+5] = 255; break;
            case SHORT_BIOS: data[1] = 17; break;
            case SHORT_SYSTEM: data[sys+1] = 7; break;
            case SHORT_BOARD: data[board+1] = 7; break;
            case BAD_RECORD: data[board+1] = 255; break;
            case NO_TERMINATOR: data[size-1] = 1; break;
            case NO_END: data[size-6] = 126; break;
            case BAD_END: data[size-5] = 5; break;
            case END_STRINGS: data[size-2] = 1; write_number(ep3+12, 4, size+1); break;
            case EXTRA_BYTES: write_number(ep2+22, 2, size+1); break;
            case DUP_SYSTEM: data[board] = 1; break;
        }
        checksum(ep3, 24, 5);
        checksum(ep2+16, 15, 5);
        if (test == INTERMEDIATE_CHECKSUM) ep2[21] ^= 1;
        checksum(ep2, 31, 4);
        if (test == CHECKSUM3) ep3[5] ^= 1;
        if (test == CHECKSUM2 || test == BAD_SECOND_TABLE) ep2[4] ^= 1;
        if (test >= OVERLONG && test <= SERIAL_ALIAS) memset(expected.product, 0, 64);
        if (test >= REMOVED || test == NO_RECORDS) expected = (HobbyOSPlatformId){0};
        BootInfo *low = prepare();
        expect_exit(low, EFI_SUCCESS, attempts);
        if (memcmp(&low->platform, &expected, sizeof(expected)))
            fprintf(stderr, "SMBIOS identity mismatch in case %d\n", test);
        assert(!memcmp(&low->platform, &expected, sizeof(expected)));
        assert(low->efi_runtime_table == (test == RUNTIME_MISSING ? 0 : (UINTN)&firmware->runtime));
        assert(!strcmp(mock.trace, attempts == 2 ? "GXGAFGX" : "GX"));
    }
    printf("PASS SMBIOS model fields, checksums, bounds, privacy and fresh retry cases=%u\n",
           DUP_SYSTEM + 1u);
}

static void full_start(enum Fault fault, EFI_STATUS expected, const char *trace)
{
    reset();
    mock.fault = fault;
    switch (setjmp(done)) {
        case 0:
            start_kernel(image, (void *)enter, &source);
            assert(0);
        case 1: assert(expected == EFI_SUCCESS); break;
        case 2: assert(expected != EFI_SUCCESS); break;
        default: assert(0);
    }
    assert(mock.reported == expected && !strcmp(mock.trace, trace));
    ++checks;
}

static void copies(void)
{
    reset();
    source.font = NULL;
    source.logo = NULL;
    rsdp[15] = 0;
    BootInfo *low = prepare();
    assert(!low->font && !low->logo && low->rsdp == rsdp);
    expect_exit(low, EFI_SUCCESS, 1);
    reset();
    inputs.font.psf_header = &high->header;
    inputs.font.glyph_buffer = high->glyphs;
    inputs.logo.PixelBuffer = high->pixels;
    source.framebuffer = &high->fb;
    source.rsdp = high_rsdp;
    high_rsdp[20] = 0;
    high_rsdp[21] = 16; /* greatest admitted RSDP length */
    high_rsdp[4095] = 0x6a;
    low = prepare();
    assert(low->font != source.font && low->logo != source.logo);
    assert(inputs.font.psf_header == &high->header && inputs.font.glyph_buffer == high->glyphs);
    assert(inputs.logo.PixelBuffer == high->pixels);
    assert(low->font->psf_header != inputs.font.psf_header);
    assert(!memcmp(low->rsdp, high_rsdp, EFI_PAGE_SIZE));
    assert(!memcmp(low->font->glyph_buffer, high->glyphs, sizeof(high->glyphs)));
    assert(!memcmp(low->logo->PixelBuffer, high->pixels, sizeof(high->pixels)));
    expect_exit(low, EFI_SUCCESS, 1);
    static const UINT32 types[] = {EfiReservedMemoryType, EfiLoaderData, EfiBootServicesData,
        EfiRuntimeServicesData, EfiACPIReclaimMemory, EfiACPIMemoryNVS, EfiConventionalMemory};
    for (UINTN i = 0; i < sizeof(types)/sizeof(types[0]); ++i) {
        reset();
        mock.rsdp_type = types[i];
        low = prepare();
        assert((low->rsdp == rsdp) == (types[i] != EfiConventionalMemory));
        assert(low->font->glyph_buffer == inputs.glyphs && low->logo->PixelBuffer == inputs.pixels);
        expect_exit(low, EFI_SUCCESS, 1);
    }
    puts("PASS low descriptors, retained RSDP, high relocation, optional images");
}

static void malformed_sources(void)
{
    for (unsigned field = 0; field < 5; ++field) {
        reset();
        source.memory_map = (MemoryMap *)1;
        source.framebuffer = (Framebuffer *)1;
        switch (field) {
            case 0: source.header.magic = 0; break;
            case 1: ++source.header.version; break;
            case 2: --source.header.header_bytes; break;
            case 3: ++source.header.total_bytes; break;
            case 4: source.header.required_flags = 1; break;
        }
        expect_preparation(EFI_INCOMPATIBLE_VERSION);
        assert(!mock.events);
    }
    reset(); source.serial.count = HOBBYOS_MAX_SERIAL_PORTS+1; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); source.memory_map = NULL; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); source.memory_map->Base = NULL; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); source.framebuffer = NULL; expect_preparation(EFI_NO_MAPPING);
    reset(); inputs.fb.Width++; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); inputs.fb.BufferSize--; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); inputs.fb.BaseAddress = (void *)(UINTPTR_MAX-4095); expect_preparation(EFI_INVALID_PARAMETER);
    reset(); source.rsdp = NULL; expect_preparation(EFI_NO_MAPPING);
    reset(); source.rsdp = rsdp+4096-19; expect_preparation(EFI_NO_MAPPING);
    reset(); rsdp[20] = 35; expect_preparation(EFI_NO_MAPPING);
    reset(); rsdp[21] = 16; expect_preparation(EFI_NO_MAPPING);
    reset(); inputs.font.psf_header = NULL; expect_preparation(EFI_NO_MAPPING);
    reset(); inputs.font.glyph_buffer = (void *)UINTPTR_MAX; expect_preparation(EFI_NO_MAPPING);
    reset(); inputs.header.magic[0] = 0; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); inputs.header.mode = 6; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); inputs.header.charsize = 0; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); inputs.logo.Size--; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); inputs.logo.Width = UINT32_MAX; expect_preparation(EFI_INVALID_PARAMETER);
    reset(); mock.fault = WRONG_PAYLOAD_TYPE; expect_preparation(EFI_NO_MAPPING);
    reset(); mock.fault = CORRUPT_COPY; expect_preparation(EFI_COMPROMISED_DATA);
    reset(); mock.fault = FAIL_ALLOC; expect_preparation(EFI_OUT_OF_RESOURCES);
    puts("PASS header before addresses, source ranges, metadata, copy integrity");
}

static void map_checks(void)
{
    static const struct { enum Fault fault; EFI_STATUS result; } cases[] = {
        {ZERO_PAGES,EFI_COMPROMISED_DATA}, {UNALIGNED,EFI_COMPROMISED_DATA},
        {WRAP_PAGES,EFI_COMPROMISED_DATA}, {OVERLAP,EFI_COMPROMISED_DATA},
        {ABOVE_CEILING,EFI_COMPROMISED_DATA}, {EXACT_CEILING,EFI_SUCCESS},
        {WRONG_ARENA_TYPE,EFI_NO_MAPPING}, {WRONG_PAYLOAD_TYPE,EFI_NO_MAPPING},
        {WRONG_RSDP_TYPE,EFI_NO_MAPPING}, {EMPTY_MAP,EFI_BAD_BUFFER_SIZE},
        {SHORT_LAST,EFI_BAD_BUFFER_SIZE}, {EXCESS_SIZE,EFI_BAD_BUFFER_SIZE},
        {READ_WARNING,EFI_WARN_BUFFER_TOO_SMALL}, {READ_ERROR,EFI_DEVICE_ERROR}
    };
    for (UINTN i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        reset();
        BootInfo *low = prepare();
        mock.fault = cases[i].fault;
        expect_exit(low, cases[i].result, cases[i].result == EFI_SUCCESS);
    }
    static const UINTN strides[] = {0, 32, 40, 41, 44, 48, 64, 256, 264};
    for (UINTN i = 0; i < sizeof(strides)/sizeof(strides[0]); ++i) {
        reset();
        BootInfo *low = prepare();
        mock.stride = strides[i];
        BOOLEAN good = mock.stride == 40 || mock.stride == 48 || mock.stride == 64 || mock.stride == 256;
        expect_exit(low, good ? EFI_SUCCESS : EFI_BAD_BUFFER_SIZE, good);
        if (good) {
            assert(low->memory_map->DescriptorSize == mock.stride);
            assert(low->memory_map->Size == 8*mock.stride);
            if (mock.stride > 40) assert(((UINT8 *)storage)[40] == 0xa5);
        }
    }
    reset(); BootInfo *low = prepare(); mock.version = 2;
    expect_exit(low, EFI_INCOMPATIBLE_VERSION, 0);
    reset(); low = prepare(); mock.count = HOBBYOS_EFI_DESCRIPTORS+1;
    expect_exit(low, EFI_BAD_BUFFER_SIZE, 0);
    reset(); low = prepare(); low->header.version++;
    expect_exit(low, EFI_INCOMPATIBLE_VERSION, 0); assert(!mock.events);
    reset(); low = prepare(); low->font->glyph_buffer = low->logo->PixelBuffer;
    expect_exit(low, EFI_NO_MAPPING, 0);
    reset(); low = prepare(); low->framebuffer->BaseAddress = low;
    expect_exit(low, EFI_NO_MAPPING, 0);
    reset(); low = prepare(); low->logo->PixelBuffer = low->memory_map->Base;
    expect_exit(low, EFI_NO_MAPPING, 0);
    reset(); low = prepare(); mock.count = 128; mock.fault = FAIL_ALLOC;
    expect_exit(low, EFI_OUT_OF_RESOURCES, 0);
    reset(); low = prepare(); mock.count = 128; mock.fault = FAIL_FREE;
    expect_exit(low, EFI_DEVICE_ERROR, 0); assert(mock.releases == 2);
    puts("PASS final descriptor geometry, limits, ownership, alias and resize refusals");
}

static void page_limits(void)
{
    static const struct { UINT64 address, bytes; unsigned releases; } cases[] = {
        {0,1,1}, {0x1001,1,0}, {UINT64_C(1)<<32,1,1},
        {UINT64_C(0xfffff000),4097,1}, {UINT64_MAX-4095,4097,0}
    };
    for (UINTN i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        reset();
        mock.force_page = TRUE;
        mock.forced_page = cases[i].address;
        assert(!handoff_pages(cases[i].bytes) && mock.releases == cases[i].releases);
        ++checks;
    }
    reset();
    mock.force_page = TRUE;
    mock.forced_page = UINT64_C(0xfffff000);
    assert((UINTN)handoff_pages(4096) == mock.forced_page && !mock.releases);
    ++checks;
    puts("PASS low allocation boundaries and representable releases");
}

static void retries(void)
{
    reset(); BootInfo *low = prepare(); void *old = low->memory_map->Base;
    mock.fault = STALE_RESIZE;
    expect_exit(low, EFI_SUCCESS, 2);
    assert(!strcmp(mock.trace,"GXGAFGX") && mock.releases == 1);
    assert(low->memory_map->Base != old && low->memory_map->DescriptorSize == 256);
    assert(low->memory_map->Size == 256*HOBBYOS_EFI_DESCRIPTORS);
    reset(); low = prepare(); mock.fault = STALE_OVERLAP;
    expect_exit(low, EFI_COMPROMISED_DATA, 1); assert(!strcmp(mock.trace,"GXGAFG"));
    reset(); low = prepare(); mock.fault = STALE_ALL;
    expect_exit(low, EFI_INVALID_PARAMETER, 10); assert(!strcmp(mock.trace,"GXGXGXGXGXGXGXGXGXGX"));
    reset(); low = prepare(); mock.fault = EXIT_ERROR;
    expect_exit(low, EFI_DEVICE_ERROR, 1); assert(!strcmp(mock.trace,"GX"));
    full_start(OK, EFI_SUCCESS, "WPGADGXK");
    full_start(STALE_RESIZE, EFI_SUCCESS, "WPGADGXGAFGXK");
    full_start(STALE_OVERLAP, EFI_COMPROMISED_DATA, "WPGADGXGAFGSHS");
    full_start(FAIL_ALLOC, EFI_OUT_OF_RESOURCES, "WPGAPSHS");
    full_start(CORRUPT_HEADER, EFI_INCOMPATIBLE_VERSION, "WPGADSHS");
    puts("PASS fresh map and key after expiry, refusal ceiling, GOP cutoff, entry and TX diagnostics");
}

int main(void)
{
    _Alignas(EFI_PAGE_SIZE) Inputs stack;
    _Alignas(EFI_PAGE_SIZE) UINT8 table[EFI_PAGE_SIZE];
    _Alignas(EFI_PAGE_SIZE) FirmwarePage runtime;
    firmware = &runtime;
    assert(sizeof(runtime) == EFI_PAGE_SIZE && (UINTN)firmware > UINT32_MAX);
    high = &stack;
    high_rsdp = table;
    assert((UINTN)high > UINT32_MAX && (UINTN)high_rsdp > UINT32_MAX);
    assert((UINTN)arena < UINT32_MAX && (UINTN)&inputs < UINT32_MAX && (UINTN)rsdp < UINT32_MAX);
    copies();
    malformed_sources();
    map_checks();
    page_limits();
    retries();
    legacy_handoff();
    runtime_handoff();
    attributes_handoff();
    model_handoff();
    printf("EFI handoff cases=%u status=PASS\n",checks);
}
