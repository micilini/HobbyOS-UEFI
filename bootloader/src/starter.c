#include "starter.h"
#include "mem.h"
#include "gop.h"
#include "serial.h"
#include "utils.h"
#include "smbios.h"

typedef void (*KernelStartFunc)(BootInfo *);

/* Own the descriptors even when the originals are already low. Relocating a
 * nested pointer must never rewrite the caller's descriptor in place. */
typedef struct {
    BootInfo info;
    Framebuffer framebuffer;
    Psf1_Font font;
    Psf1_Header font_header;
    SimpleImage logo;
} HandoffRecords;

typedef enum {
    LOADER_DATA, FIRMWARE_SOURCE, RETAINED_RSDP, CONFIG_SOURCE, RUNTIME_TABLE, FIRMWARE_DATA
} RangeKind;

static BOOLEAN low_range(const void *address, UINTN bytes)
{
    UINTN start = (UINTN)address;
    return start >= EFI_PAGE_SIZE && start < UINT64_C(0x100000000) &&
           bytes && bytes <= UINT64_C(0x100000000) - start;
}

static BOOLEAN permitted(UINT32 type, RangeKind kind)
{
    if (kind == RUNTIME_TABLE) return type == EFI_RUNTIME_SERVICES_DATA;
    if (kind == FIRMWARE_DATA)
        return type == EFI_LOADER_DATA || type == EFI_BOOT_SERVICES_DATA ||
               type == EFI_RUNTIME_SERVICES_DATA || type == EFI_ACPI_RECLAIM_MEMORY ||
               type == EFI_ACPI_MEMORY_NVS;
    if (kind == CONFIG_SOURCE)
        return (type >= EFI_LOADER_CODE && type <= EFI_RUNTIME_SERVICES_DATA) ||
               type == EFI_ACPI_RECLAIM_MEMORY || type == EFI_ACPI_MEMORY_NVS;
    if (type == EFI_LOADER_DATA) return TRUE;
    if (kind == LOADER_DATA) return FALSE;
    if (kind == FIRMWARE_SOURCE)
        return type == EFI_RESERVED_MEMORY_TYPE || mmap_is_ram(type);
    return type == EFI_RESERVED_MEMORY_TYPE || type == EFI_ACPI_RECLAIM_MEMORY ||
           type == EFI_ACPI_MEMORY_NVS || type == EFI_RUNTIME_SERVICES_DATA ||
           type == EFI_BOOT_SERVICES_DATA;
}

/* refresh_memory_map has checked all spans for overflow and intersections.
 * Summing their intersections works for unsorted, adjacent descriptors. */
static BOOLEAN covered(MemoryMap *map, const void *address, UINTN bytes, RangeKind kind)
{
    UINTN start = (UINTN)address;
    const UINTN limit = UINT64_C(1) << 47;
    if (!bytes || start < EFI_PAGE_SIZE || start >= limit || bytes > limit - start)
        return FALSE;
    UINTN end = start + bytes, total = 0;
    UINTN count = mmap_get_entry_count(map);
    for (UINTN i = 0; i < count; ++i) {
        const EfiMemoryDescriptor *d = mmap_get_descriptor(map, i);
        if (!permitted(d->Type, kind)) continue;
        if (kind == RUNTIME_TABLE && !(d->Attribute & EFI_MEMORY_RUNTIME)) continue;
        UINTN first = d->PhysicalStart;
        UINTN last = first + d->NumberOfPages * EFI_PAGE_SIZE;
        if (first < start) first = start;
        if (last > end) last = end;
        if (first < last) total += last - first;
    }
    return total == bytes;
}

static const EFI_SYSTEM_TABLE *configuration_root(MemoryMap *map)
{
    enum { MAX_CONFIG_TABLES = 1024 };
    const EFI_SYSTEM_TABLE *system = SystemTable;
    if ((UINTN)system % _Alignof(EFI_SYSTEM_TABLE) ||
        !covered(map, system, sizeof(*system), CONFIG_SOURCE) ||
        system->Hdr.Signature != EFI_SYSTEM_TABLE_SIGNATURE ||
        system->Hdr.HeaderSize < sizeof(*system) || system->Hdr.Reserved)
        return NULL;
    const EFI_CONFIGURATION_TABLE *entries = system->ConfigurationTable;
    UINTN count = system->NumberOfTableEntries;
    if (count > MAX_CONFIG_TABLES || (count &&
        ((UINTN)entries % _Alignof(EFI_CONFIGURATION_TABLE) ||
         !covered(map, entries, count * sizeof(*entries), CONFIG_SOURCE)))) return NULL;
    return system;
}

/* A firmware may publish both entry formats. Require a single table per
 * GUID and agreement on the selected fields. Never merge partial records. */
static HobbyOSPlatformId platform_identity(MemoryMap *map, const EFI_SYSTEM_TABLE *system)
{
    static const EFI_GUID guid[] = {SMBIOS_TABLE_GUID, SMBIOS3_TABLE_GUID};
    HobbyOSPlatformId id = {0};
    if (!system) return id;
    unsigned seen = 0;
    for (UINTN i = 0; i < system->NumberOfTableEntries; ++i) {
        const EFI_CONFIGURATION_TABLE *entry = &system->ConfigurationTable[i];
        BOOLEAN wide = !memcmp(&entry->VendorGuid, &guid[1], sizeof(EFI_GUID));
        if (!wide && memcmp(&entry->VendorGuid, &guid[0], sizeof(EFI_GUID))) continue;
        UINTN bytes = wide ? sizeof(SMBIOS3_STRUCTURE_TABLE) : sizeof(SMBIOS_STRUCTURE_TABLE);
        SmbiosSpan span;
        HobbyOSPlatformId current;
        if ((seen & (1u << wide)) || !covered(map, entry->VendorTable, bytes, FIRMWARE_DATA) ||
            !smbios_entry(entry->VendorTable, wide, &span) ||
            !covered(map, span.table, span.bytes, FIRMWARE_DATA) ||
            !smbios_identity(&span, &current) || (seen && memcmp(&id, &current, sizeof(id))))
            return (HobbyOSPlatformId){0};
        seen |= 1u << wide;
        id = current;
    }
    return id;
}

/* UEFI 2.11, section 4.6.2. A published properties table can withdraw
 * ResetSystem after ExitBootServices. Bad or ambiguous optional metadata
 * disables this method only. No firmware service is called here. */
typedef struct {
    UINT16 version, length;
    UINT32 supported;
} RuntimeProperties;

static UINT64 runtime_reset_table(MemoryMap *map, const EFI_SYSTEM_TABLE *system,
                                  UINT64 *attributes)
{
    static const EFI_GUID properties_guid = {
        0xeb66918a, 0x7eef, 0x402a, {0x84, 0x2e, 0x93, 0x1d, 0x21, 0xc3, 0x8a, 0xe9}
    };
    static const EFI_GUID attributes_guid = {
        0xdcfa911d, 0x26eb, 0x469f, {0xa2, 0x20, 0x38, 0xb7, 0xdc, 0x46, 0x12, 0x20}
    };
    enum { RESET_SYSTEM = 0x0400, KNOWN_SERVICES = 0x3fff };
    *attributes = 0;
    if (!system) return 0;

    const EFI_RUNTIME_SERVICES *runtime = system->RuntimeServices;
    UINTN prefix = offsetof(EFI_RUNTIME_SERVICES, ResetSystem) + sizeof(EFI_RESET_SYSTEM);
    if ((UINTN)runtime % _Alignof(EFI_RUNTIME_SERVICES) ||
        !covered(map, runtime, prefix, RUNTIME_TABLE)) return 0;

    const EFI_CONFIGURATION_TABLE *entries = system->ConfigurationTable;
    UINTN count = system->NumberOfTableEntries;
    const RuntimeProperties *properties = NULL;
    const void *mat = NULL;
    for (UINTN i = 0; i < count; ++i) {
        if (!memcmp(&entries[i].VendorGuid, &attributes_guid, sizeof(attributes_guid))) {
            if (mat) return 0;
            mat = entries[i].VendorTable;
            if ((UINTN)mat % _Alignof(UINT64) || !covered(map, mat, 16, FIRMWARE_DATA)) return 0;
            continue;
        }
        if (memcmp(&entries[i].VendorGuid, &properties_guid, sizeof(properties_guid))) continue;
        if (properties) return 0;
        properties = entries[i].VendorTable;
        if ((UINTN)properties % _Alignof(RuntimeProperties) ||
            !covered(map, properties, sizeof(*properties), CONFIG_SOURCE) ||
            properties->version != 1 || properties->length != sizeof(*properties) ||
            (properties->supported & ~KNOWN_SERVICES) ||
            !(properties->supported & RESET_SYSTEM)) return 0;
    }
    /* Preserve the physical table, including addresses above 4 GiB. The
     * kernel verifies the entire header, CRC and entry in the final map. */
    *attributes = (UINTN)mat;
    return (UINTN)runtime;
}

static UINTN rsdp_size(MemoryMap *map, const UINT8 *rsdp, RangeKind kind)
{
    if (!covered(map, rsdp, 20, kind)) return 0;
    if (rsdp[15] < 2) return 20;
    if (!covered(map, rsdp, 36, kind)) return 0;
    UINT32 length = 0;
    for (unsigned i = 0; i < 4; ++i)
        length |= (UINT32)rsdp[20+i] << (8*i);
    return length >= 36 && length <= EFI_PAGE_SIZE && covered(map, rsdp, length, kind)
        ? length : 0;
}

static EFI_STATUS copy_low(const void *src, UINTN bytes, void **result)
{
    void *copy = handoff_pages(bytes);
    if (!copy) return EFI_OUT_OF_RESOURCES;
    CopyMem(copy, src, bytes);
    if (CompareMem(copy, src, bytes)) return EFI_COMPROMISED_DATA;
    *result = copy;
    return EFI_SUCCESS;
}

static const char *prepare_reason;

static EFI_STATUS prepare_low(const BootInfo *src, BootInfo **result)
{
    prepare_reason = "handoff-header";
    if (!src || !hobbyos_boot_header_valid(&src->header)) return EFI_INCOMPATIBLE_VERSION;
    if (src->serial.count > HOBBYOS_MAX_SERIAL_PORTS) return EFI_INVALID_PARAMETER;
    prepare_reason = "memory-map";
    MemoryMap *map = src->memory_map;
    EFI_STATUS status = refresh_memory_map(map);
    if (status != EFI_SUCCESS) return status;

    /* Read the source objects before any relocation. Keep physical RSDP
     * provenance where possible. The GOP pixel address is never dereferenced. */
    HandoffRecords source = { .info = *src };
    prepare_reason = "framebuffer";
    if (!covered(map, src->framebuffer, sizeof(source.framebuffer), FIRMWARE_SOURCE))
        return EFI_NO_MAPPING;
    CopyMem(&source.framebuffer, src->framebuffer, sizeof(source.framebuffer));
    if (!valid_framebuffer(&source.framebuffer)) return EFI_INVALID_PARAMETER;
    prepare_reason = "rsdp";
    UINTN rsdp_bytes = rsdp_size(map, src->rsdp, FIRMWARE_SOURCE);
    if (!rsdp_bytes) return EFI_NO_MAPPING;
    BOOLEAN retain_rsdp = low_range(src->rsdp, rsdp_bytes) &&
                          covered(map, src->rsdp, rsdp_bytes, RETAINED_RSDP);
    UINT8 rsdp_copy[EFI_PAGE_SIZE];
    if (!retain_rsdp) CopyMem(rsdp_copy, src->rsdp, rsdp_bytes);

    UINTN glyph_bytes = 0;
    if (src->font) {
        prepare_reason = "font";
        if (!covered(map, src->font, sizeof(source.font), LOADER_DATA)) return EFI_NO_MAPPING;
        CopyMem(&source.font, src->font, sizeof(source.font));
        if (!covered(map, source.font.psf_header, sizeof(source.font_header), LOADER_DATA))
            return EFI_NO_MAPPING;
        CopyMem(&source.font_header, source.font.psf_header, sizeof(source.font_header));
        glyph_bytes = hobbyos_glyph_bytes(&source.font_header);
        if (!glyph_bytes) return EFI_INVALID_PARAMETER;
        if (!covered(map, source.font.glyph_buffer, glyph_bytes, LOADER_DATA))
            return EFI_NO_MAPPING;
    }
    if (src->logo) {
        prepare_reason = "logo";
        if (!covered(map, src->logo, sizeof(source.logo), LOADER_DATA)) return EFI_NO_MAPPING;
        CopyMem(&source.logo, src->logo, sizeof(source.logo));
        if (!hobbyos_image_valid(&source.logo)) return EFI_INVALID_PARAMETER;
        if (!covered(map, source.logo.PixelBuffer, source.logo.Size, LOADER_DATA))
            return EFI_NO_MAPPING;
    }

    void *records;
    prepare_reason = "low-copy";
    status = copy_low(&source, sizeof(source), &records);
    if (status != EFI_SUCCESS) return status;
    HandoffRecords *low = records;
    BootInfo *info = &low->info;
    if (!hobbyos_boot_header_valid(&info->header)) return EFI_INCOMPATIBLE_VERSION;
    info->framebuffer = &low->framebuffer;
    if (!retain_rsdp) {
        status = copy_low(rsdp_copy, rsdp_bytes, &info->rsdp);
        if (status != EFI_SUCCESS) return status;
    }
    if (info->font) {
        info->font = &low->font;
        low->font.psf_header = &low->font_header;
        if (!low_range(low->font.glyph_buffer, glyph_bytes)) {
            status = copy_low(source.font.glyph_buffer, glyph_bytes, &low->font.glyph_buffer);
            if (status != EFI_SUCCESS) return status;
        }
    }
    if (info->logo) {
        info->logo = &low->logo;
        if (!low_range(low->logo.PixelBuffer, low->logo.Size)) {
            status = copy_low(source.logo.PixelBuffer, source.logo.Size, &low->logo.PixelBuffer);
            if (status != EFI_SUCCESS) return status;
        }
    }
    *result = info;
    return EFI_SUCCESS;
}

/* Only ordinary memory reads are allowed between GetMemoryMap and exit.
 * A retry can replace the descriptor buffer and change its size and stride. */
static BOOLEAN valid_handoff(BootInfo *info, MemoryMap *map)
{
    HandoffRecords *low = (HandoffRecords *)info;
    if (!low_range(low, sizeof(*low)) || !hobbyos_boot_header_valid(&info->header) ||
        info->memory_map != map || info->serial.count > HOBBYOS_MAX_SERIAL_PORTS ||
        !low_range(info->rsdp, 20) ||
        info->framebuffer != &low->framebuffer || !valid_framebuffer(&low->framebuffer) ||
        (info->font && (info->font != &low->font || low->font.psf_header != &low->font_header)) ||
        (info->logo && (info->logo != &low->logo || !hobbyos_image_valid(&low->logo)))) return FALSE;
    typedef struct { const void *address; UINTN bytes; RangeKind kind; } Region;
    Region regions[6] = {
        {low, sizeof(*low), LOADER_DATA}, {map, sizeof(*map), LOADER_DATA},
        {map->Base, map->Size, LOADER_DATA},
        {info->rsdp, rsdp_size(map, info->rsdp, RETAINED_RSDP), RETAINED_RSDP}
    };
    UINTN count = 4;
    if (info->font)
        regions[count++] = (Region){low->font.glyph_buffer, hobbyos_glyph_bytes(&low->font_header), LOADER_DATA};
    if (info->logo)
        regions[count++] = (Region){low->logo.PixelBuffer, low->logo.Size, LOADER_DATA};
    UINTN fb = (UINTN)low->framebuffer.BaseAddress;
    for (UINTN i = 0; i < count; ++i) {
        Region r = regions[i];
        if (!low_range(r.address, r.bytes) || !covered(map, r.address, r.bytes, r.kind))
            return FALSE;
        UINTN start = (UINTN)r.address, end = start + r.bytes;
        if (start < fb + low->framebuffer.BufferSize && fb < end) return FALSE;
        for (UINTN j = 0; j < i; ++j) {
            UINTN prior = (UINTN)regions[j].address;
            if (start < prior + regions[j].bytes && prior < end) return FALSE;
        }
    }
    return TRUE;
}

static BOOLEAN exit_attempted;
static const char *exit_reason;

static EFI_STATUS exit_with_map(EFI_HANDLE image, BootInfo *info)
{
    exit_attempted = FALSE;
    exit_reason = "handoff-header";
    if (!info || !hobbyos_boot_header_valid(&info->header)) return EFI_INCOMPATIBLE_VERSION;
    MemoryMap *map = info->memory_map;
    for (unsigned retry = 0; retry < 10; ++retry) {
        EFI_STATUS status = refresh_memory_map(map);
        if (status != EFI_SUCCESS) {
            exit_reason = "memory-map";
            return status;
        }
        if (!valid_handoff(info, map)) {
            exit_reason = "handoff-ranges";
            return EFI_NO_MAPPING;
        }
        const EFI_SYSTEM_TABLE *system = configuration_root(map);
        info->efi_runtime_table = runtime_reset_table(map, system, &info->efi_memory_attributes);
        info->platform = platform_identity(map, system);
        status = uefi_call_wrapper(BS->ExitBootServices, 2, image, map->MapKey);
        exit_attempted = TRUE;
        exit_reason = "exit-services";
        if (status != EFI_INVALID_PARAMETER) return status;
    }
    exit_reason = "stale-map-key";
    return EFI_INVALID_PARAMETER;
}

/* This path may run after a partial ExitBootServices or a returned entry.
 * No firmware console, files, allocation, reset or input is safe here. */
static __attribute__((noreturn)) void stop_tx(const BootInfo *boot, const char *phase,
                                            BootFailure failure, const char *services,
                                            EFI_STATUS watchdog)
{
    if (boot && hobbyos_boot_header_valid(&boot->header) &&
        boot->serial.count <= HOBBYOS_MAX_SERIAL_PORTS) {
        serial_write_all(boot, "[UEFI][STOP] source=current phase=");
        serial_write_all(boot, phase);
        serial_write_all(boot, " reason=");
        serial_write_all(boot, failure.reason);
        serial_write_all(boot, " status=0x");
        serial_write_hex64_all(boot, failure.status);
        serial_write_all(boot, " services=");
        serial_write_all(boot, services);
        serial_write_all(boot, watchdog == EFI_SUCCESS ? " watchdog=off" : " watchdog=unknown");
        serial_write_all(boot, " action=halt rx=off\n");
    }
    for (;;) __asm__ volatile("cli; hlt" ::: "memory");
}

void stop_before_handoff(const BootInfo *boot, const char *phase, BootFailure failure)
{
    EFI_STATUS watchdog = uefi_call_wrapper(BS->SetWatchdogTimer, 4, 0, 0, 0, NULL);
    stop_tx(boot, phase, failure, "active", watchdog);
}

void start_kernel(EFI_HANDLE ImageHandle, void *entry_point, BootInfo *prepared_boot_info)
{
    EFI_STATUS watchdog = uefi_call_wrapper(BS->SetWatchdogTimer, 4, 0, 0, 0, NULL);
    if (watchdog != EFI_SUCCESS)
        Print(L"[!] Warning: Failed to disable UEFI Watchdog (SetWatchdogTimer). Status=%r\n", watchdog);
    else
        Print(L"[*] UEFI Watchdog disabled.\n");

    BootInfo *boot_info = NULL;
    EFI_STATUS status = prepare_low(prepared_boot_info, &boot_info);
    if (status != EFI_SUCCESS) {
        Print(L"[-] Cannot prepare kernel handoff. Status=%r\n", status);
        if (prepared_boot_info && hobbyos_boot_header_valid(&prepared_boot_info->header) &&
            prepared_boot_info->serial.count <= HOBBYOS_MAX_SERIAL_PORTS) {
            serial_write_all(prepared_boot_info, "[UEFI] ERROR: low handoff status=0x");
            serial_write_hex64_all(prepared_boot_info, status);
            serial_write_all(prepared_boot_info, "\n");
        }
        stop_tx(prepared_boot_info, "handoff", (BootFailure){prepare_reason, status}, "active", watchdog);
    }
    /* Last use of GOP. On failure firmware can be partially shut down.
     * Serial diagnostics use the loader's original, validated port list. */
    gop_begin_handoff();
    status = exit_with_map(ImageHandle, boot_info);
    if (status != EFI_SUCCESS) {
        serial_write_all(prepared_boot_info, "[UEFI] ERROR: final memory map/exit status=0x");
        serial_write_hex64_all(prepared_boot_info, status);
        serial_write_all(prepared_boot_info, "\n");
        stop_tx(prepared_boot_info, "handoff", (BootFailure){exit_reason, status},
                exit_attempted ? "closing" : "active", watchdog);
    }
    ((KernelStartFunc)entry_point)(boot_info);
    stop_tx(prepared_boot_info, "entry", (BootFailure){"kernel-returned", EFI_ABORTED},
            "exited", watchdog);
}
