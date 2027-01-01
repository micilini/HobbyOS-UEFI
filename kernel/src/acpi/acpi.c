#include "acpi.h"
#include "../graphics/console.h"
#include "../libc/memory.h"
#include "../libc/string.h"
#include "../memory/boot_address.h"
#include "../memory/firmware_mapping.h"
#include "../memory/physical_layout.h"

#include <stddef.h>

_Static_assert(sizeof(AcpiSdtHeader) == 36 && sizeof(AcpiRsdp) == 36, "ACPI headers");
_Static_assert(offsetof(AcpiFadt, reset_reg) == 116, "ACPI legacy FADT size");

/* A single BSP writer retains validated firmware views for the entire boot.
 * Readers, including panic diagnostics, never wait for discovery. */
enum { ACPI_NEW, ACPI_DISCOVERING, ACPI_PUBLISHED };
static unsigned g_state;
static struct
{
    mapping_view_t rsdp;
    AcpiTableStatus rsdp_status;
    AcpiTableEntry xsdt, rsdt, dsdt;
    const AcpiTableEntry *root, *fadt;
    unsigned count;
    AcpiTableEntry entries[ACPI_ROOT_ENTRY_LIMIT];
} g_acpi;

static bool published(void)
{
    return __atomic_load_n(&g_state, __ATOMIC_ACQUIRE) == ACPI_PUBLISHED;
}

static bool signature_is(const char *a, const char *b)
{
    return memcmp(a, b, 4) == 0;
}

static bool printable(const char *signature)
{
    for (unsigned i = 0; i < 4; ++i)
        if ((uint8_t)signature[i] < 0x20 || (uint8_t)signature[i] > 0x7e)
            return false;
    return true;
}

static bool checksum_valid(const uint8_t *data, size_t bytes)
{
    uint8_t sum = 0;
    for (size_t i = 0; i < bytes; ++i)
        sum += data[i];
    return sum == 0;
}

static bool valid_extent(uint64_t physical, size_t bytes)
{
    return physical && physical < PHYSICAL_ADDRESS_LIMIT &&
           bytes && bytes <= PHYSICAL_ADDRESS_LIMIT - physical;
}

static AcpiTableStatus release_view(mapping_view_t view, AcpiTableStatus status)
{
    return owned_mapping_release(view.handle) == MAPPING_OK ? status : ACPI_TABLE_UNMAPPED;
}

static AcpiTableStatus map_view(uint64_t physical, size_t bytes, mapping_view_t *view)
{
    if (!valid_extent(physical, bytes))
        return ACPI_TABLE_INVALID;
    switch (firmware_mapping_acquire(physical, bytes, view))
    {
        case MAPPING_OK:
            if (!view->cpu || view->bytes != bytes || view->physical != physical)
                return release_view(*view, ACPI_TABLE_INVALID);
            return ACPI_TABLE_OK;
        case MAPPING_EXHAUSTED:
        case MAPPING_NO_MEMORY:
            return ACPI_TABLE_NO_SPACE;
        case MAPPING_UNSUPPORTED:
            return ACPI_TABLE_UNSUPPORTED;
        default:
            return ACPI_TABLE_UNMAPPED;
    }
}

static AcpiTableStatus retain_rsdp(const boot_physical_objects_t *boot)
{
    if (!boot)
        return ACPI_TABLE_ABSENT;
    if (boot->rsdp_bytes < 20 || boot->rsdp_bytes > 4096)
        return ACPI_TABLE_INVALID;

    mapping_view_t view;
    AcpiTableStatus status = map_view(boot->rsdp, boot->rsdp_bytes, &view);
    if (status != ACPI_TABLE_OK)
        return status;

    const AcpiRsdp *rsdp = view.cpu;
    if (memcmp(rsdp->signature, ACPI_SIG_RSDP, 8))
        return release_view(view, ACPI_TABLE_INVALID);
    if (!checksum_valid(view.cpu, 20))
        return release_view(view, ACPI_TABLE_CHECKSUM);
    if (rsdp->revision == 1)
        return release_view(view, ACPI_TABLE_UNSUPPORTED);
    if (rsdp->revision == 0)
    {
        if (view.bytes != 20)
            return release_view(view, ACPI_TABLE_INVALID);
    }
    else
    {
        if (view.bytes < sizeof(*rsdp) || rsdp->length != view.bytes)
            return release_view(view, ACPI_TABLE_INVALID);
        if (!checksum_valid(view.cpu, view.bytes))
            return release_view(view, ACPI_TABLE_CHECKSUM);
    }
    g_acpi.rsdp = view;
    return ACPI_TABLE_OK;
}

/* The extent is already checked. Reject links into the parent structures. */
static bool overlaps_parent(uint64_t physical, size_t bytes)
{
    const AcpiTableEntry *root = g_acpi.root, *fadt = g_acpi.fadt;
    return (physical < g_acpi.rsdp.physical + g_acpi.rsdp.bytes &&
            g_acpi.rsdp.physical < physical + bytes) ||
           (root && physical < root->physical + root->length && root->physical < physical + bytes) ||
           (fadt && physical < fadt->physical + fadt->length && fadt->physical < physical + bytes);
}

/* Check fixed prefixes here. Each consumer validates its variable records. */
static size_t minimum_size(const char *sig)
{
    if (signature_is(sig, ACPI_SIG_FADT)) return offsetof(AcpiFadt, reset_reg);
    if (signature_is(sig, "SPCR")) return 80;
    if (signature_is(sig, "WDRT")) return 71;
    if (signature_is(sig, "WDAT")) return 68;
    if (signature_is(sig, ACPI_SIG_HPET)) return 56;
    if (signature_is(sig, "SRAT")) return 48;
    if (signature_is(sig, ACPI_SIG_MADT) || signature_is(sig, ACPI_SIG_MCFG) ||
        signature_is(sig, "SLIT")) return 44;
    return sizeof(AcpiSdtHeader);
}

static AcpiTableStatus validate_header(const AcpiTableEntry *entry, const char *expected)
{
    const char *sig = entry->signature;
    uint32_t bytes = entry->length;
    if (!printable(sig) || bytes < minimum_size(sig))
        return ACPI_TABLE_INVALID;
    if (expected)
    {
        if (!signature_is(sig, expected))
            return ACPI_TABLE_INVALID;
        if (!signature_is(expected, "DSDT"))
        {
            unsigned width = signature_is(expected, "XSDT") ? 8 : 4;
            unsigned links = bytes - sizeof(AcpiSdtHeader);
            if (!links || links % width)
                return ACPI_TABLE_INVALID;
            if (links / width > ACPI_ROOT_ENTRY_LIMIT)
                return ACPI_TABLE_NO_SPACE;
        }
    }
    else if (signature_is(sig, "XSDT") || signature_is(sig, "RSDT") || signature_is(sig, "DSDT"))
        return ACPI_TABLE_INVALID;
    if (bytes > ACPI_TABLE_BYTE_LIMIT)
        return ACPI_TABLE_UNSUPPORTED;
    if (!valid_extent(entry->physical, bytes) || overlaps_parent(entry->physical, bytes))
        return ACPI_TABLE_INVALID;
    return ACPI_TABLE_OK;
}

static AcpiTableStatus retain_sdt(AcpiTableEntry *entry, uint64_t physical, const char *expected)
{
    entry->physical = physical;
    AcpiSdtHeader header;
    if (!valid_extent(physical, sizeof(header)) || overlaps_parent(physical, sizeof(header)))
        return ACPI_TABLE_INVALID;

    mapping_view_t view;
    AcpiTableStatus status = map_view(physical, sizeof(header), &view);
    if (status != ACPI_TABLE_OK)
        return status;
    memcpy(&header, view.cpu, sizeof(header));
    memcpy(entry->signature, header.signature, 4);
    entry->length = header.length;
    entry->revision = header.revision;
    status = validate_header(entry, expected);
    if (status != ACPI_TABLE_OK)
        return release_view(view, status);

    if (header.length > sizeof(header))
    {
        /* Reuse the temporary slot, then require the same complete header. */
        status = release_view(view, ACPI_TABLE_OK);
        if (status != ACPI_TABLE_OK)
            return status;
        status = map_view(physical, header.length, &view);
        if (status != ACPI_TABLE_OK)
            return status;
        if (memcmp(view.cpu, &header, sizeof(header)))
            return release_view(view, ACPI_TABLE_INVALID);
    }
    if (!checksum_valid(view.cpu, view.bytes))
        return release_view(view, ACPI_TABLE_CHECKSUM);
    entry->table = view.cpu;
    return ACPI_TABLE_OK;
}

#define FADT_HAS(member) (g_acpi.fadt->length >= offsetof(AcpiFadt, member) + sizeof(((AcpiFadt *)0)->member))

static void discover_tables(void)
{
    const AcpiRsdp *rsdp = g_acpi.rsdp.cpu;
    if (rsdp->revision >= 2 && rsdp->xsdt_address)
        g_acpi.xsdt.status = retain_sdt(&g_acpi.xsdt, rsdp->xsdt_address, "XSDT");
    if (g_acpi.xsdt.table)
        g_acpi.root = &g_acpi.xsdt;
    else if (rsdp->rsdt_address)
    {
        g_acpi.rsdt.status = retain_sdt(&g_acpi.rsdt, rsdp->rsdt_address, "RSDT");
        if (g_acpi.rsdt.table)
            g_acpi.root = &g_acpi.rsdt;
    }
    if (!g_acpi.root)
        return;

    unsigned width = g_acpi.root == &g_acpi.xsdt ? 8 : 4;
    const uint8_t *links = (const uint8_t *)g_acpi.root->table + sizeof(AcpiSdtHeader);
    g_acpi.count = (g_acpi.root->length - sizeof(AcpiSdtHeader)) / width;
    for (unsigned i = 0; i < g_acpi.count; ++i)
    {
        uint64_t physical = 0;
        memcpy(&physical, links + i * width, width);
        AcpiTableEntry *entry = &g_acpi.entries[i];
        unsigned prev = 0;
        while (prev < i && g_acpi.entries[prev].physical != physical)
            ++prev;
        if (prev < i)
            *entry = g_acpi.entries[prev];
        else
            entry->status = retain_sdt(entry, physical, NULL);
        entry->index = i;
        if (!g_acpi.fadt && entry->table && signature_is(entry->signature, ACPI_SIG_FADT))
            g_acpi.fadt = entry;
    }

    if (g_acpi.fadt)
    {
        const AcpiFadt *f = (const AcpiFadt *)g_acpi.fadt->table;
        uint64_t dsdt = FADT_HAS(x_dsdt) && f->x_dsdt ? f->x_dsdt : f->dsdt;
        if (dsdt)
            g_acpi.dsdt.status = retain_sdt(&g_acpi.dsdt, dsdt, "DSDT");
    }
}

void init_acpi(void *rsdp_address)
{
    unsigned expected = ACPI_NEW;
    if (!__atomic_compare_exchange_n(&g_state, &expected, ACPI_DISCOVERING, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    if (rsdp_address)
        g_acpi.rsdp_status = retain_rsdp(physical_boot_objects());
    if (g_acpi.rsdp_status == ACPI_TABLE_OK)
        discover_tables();
    __atomic_store_n(&g_state, ACPI_PUBLISHED, __ATOMIC_RELEASE);
}

unsigned acpi_inventory_count(void)
{
    return published() ? g_acpi.count : 0;
}

const AcpiTableEntry *acpi_inventory_at(unsigned index)
{
    return index < acpi_inventory_count() ? &g_acpi.entries[index] : NULL;
}

static bool has_signature(const char *sig)
{
    return sig && sig[0] && sig[1] && sig[2] && sig[3];
}

AcpiTableStatus acpi_table_status(const char *signature)
{
    if (!published() || !has_signature(signature))
        return ACPI_TABLE_ABSENT;
    if (signature_is(signature, "RSDP")) return g_acpi.rsdp_status;
    if (signature_is(signature, "XSDT")) return g_acpi.xsdt.status;
    if (signature_is(signature, "RSDT")) return g_acpi.rsdt.status;
    if (signature_is(signature, "DSDT")) return g_acpi.dsdt.status;

    AcpiTableStatus status = ACPI_TABLE_ABSENT;
    for (unsigned i = 0; i < g_acpi.count; ++i)
    {
        const AcpiTableEntry *entry = &g_acpi.entries[i];
        if (!signature_is(entry->signature, signature))
            continue;
        if (entry->table)
            return ACPI_TABLE_OK;
        if (status == ACPI_TABLE_ABSENT)
            status = entry->status;
    }
    return status;
}

const char *acpi_table_status_name(AcpiTableStatus status)
{
    switch (status)
    {
        case ACPI_TABLE_OK: return "ok";
        case ACPI_TABLE_ABSENT: return "absent";
        case ACPI_TABLE_CHECKSUM: return "checksum";
        case ACPI_TABLE_UNSUPPORTED: return "unsupported";
        case ACPI_TABLE_NO_SPACE: return "no_space";
        case ACPI_TABLE_UNMAPPED: return "unmapped";
        default: return "invalid";
    }
}

unsigned acpi_retained_observe(const char *signature, const void **address,
                               uint64_t *physical, uint64_t *mapped_bytes)
{
    if (!address || !physical || !mapped_bytes)
        return 0;
    *address = NULL;
    *physical = *mapped_bytes = 0;
    if (!published() || !has_signature(signature))
        return 0;
    unsigned count = 0;
    bool indirect = signature_is(signature, "DSDT");
    unsigned limit = indirect ? 1 : g_acpi.count;
    for (unsigned i = 0; i < limit; ++i)
    {
        const AcpiTableEntry *entry = indirect ? &g_acpi.dsdt : &g_acpi.entries[i];
        if (!entry->table || !signature_is(entry->signature, signature))
            continue;
        if (!count)
        {
            *address = entry->table;
            *physical = entry->physical;
            *mapped_bytes = entry->length;
        }
        ++count;
    }
    return count;
}

const AcpiSdtHeader *acpi_retained_table(const char *signature, uint64_t *physical)
{
    const void *table = NULL;
    uint64_t bytes;
    acpi_retained_observe(signature, &table, physical, &bytes);
    return table;
}

void *acpi_find_table(const char *signature)
{
    uint64_t physical;
    return (void *)acpi_retained_table(signature, &physical);
}

const AcpiFadt *acpi_get_fadt(void)
{
    return published() && g_acpi.fadt ? (const AcpiFadt *)g_acpi.fadt->table : NULL;
}

const AcpiSdtHeader *acpi_get_dsdt(void)
{
    return published() ? g_acpi.dsdt.table : NULL;
}

#ifdef HOBBYOS_SELFTEST
bool acpi_observe_root(unsigned index, const void **address, uint32_t *bytes)
{
    if (!address || !bytes || index > 2 || !published())
        return false;
    if (!index)
    {
        *address = g_acpi.rsdp.cpu;
        *bytes = g_acpi.rsdp.bytes;
    }
    else
    {
        const AcpiTableEntry *root = index == 1 ? &g_acpi.xsdt : &g_acpi.rsdt;
        *address = root->table;
        *bytes = root->table ? root->length : 0;
    }
    return *address != NULL;
}
#endif

/* Format before acquiring the output lock. Each sink receives a complete
 * record, so concurrent task retirement cannot split a table identifier. */
static void __attribute__((format(printf, 2, 3)))
list_line(void (*write)(const char *), const char *format, ...)
{
    char line[128];
    va_list args;
    va_start(args, format);
    int n = kvsnprintf(line, sizeof(line), format, args);
    va_end(args);
    write(n > 0 && (size_t)n < sizeof(line) && line[n - 1] == '\n'
              ? line : "[ACPI] Invalid listing record.\n");
}

static void list_tables(bool debug)
{
    void (*write)(const char *) = debug ? console_write_debug : console_write;
    if (!published() || !g_acpi.root)
    {
        write("[ACPI] No XSDT/RSDT present.\n");
        list_line(write, "[ACPI] RSDP=%s XSDT=%s RSDT=%s\n",
                  acpi_table_status_name(acpi_table_status("RSDP")),
                  acpi_table_status_name(acpi_table_status("XSDT")),
                  acpi_table_status_name(acpi_table_status("RSDT")));
        return;
    }
    if (g_acpi.root == &g_acpi.rsdt && g_acpi.xsdt.status != ACPI_TABLE_ABSENT)
        list_line(write, "[ACPI] XSDT status=%s\n", acpi_table_status_name(g_acpi.xsdt.status));
    list_line(write, "[ACPI] Using %s. Tables: %u\n",
              g_acpi.root == &g_acpi.xsdt ? "XSDT" : "RSDT", g_acpi.count);
    for (unsigned i = 0; i < g_acpi.count; ++i)
    {
        const AcpiTableEntry *entry = &g_acpi.entries[i];
        bool valid = entry->status == ACPI_TABLE_OK;
        list_line(write, "  [%u] %s addr=0x%016llX len=%u rev=%u%s%s\n",
                  entry->index, printable(entry->signature) ? entry->signature : "????",
                  (unsigned long long)entry->physical, entry->length, (unsigned)entry->revision,
                  valid ? "" : " status=", valid ? "" : acpi_table_status_name(entry->status));
    }
    if (g_acpi.dsdt.status != ACPI_TABLE_OK && g_acpi.dsdt.status != ACPI_TABLE_ABSENT)
        list_line(write, "[ACPI] DSDT status=%s\n", acpi_table_status_name(g_acpi.dsdt.status));
}

void acpi_list_tables_debug(void)
{
    list_tables(true);
}

void acpi_list_tables(void)
{
    list_tables(false);
}

static uint16_t io_port(uint64_t address, unsigned bytes)
{
    return address && bytes && address <= UINT16_MAX - (bytes - 1) ? (uint16_t)address : 0;
}

static uint16_t gas_io_port(const AcpiGas *gas, unsigned bytes)
{
    if (gas->address_space_id != 1 || gas->register_bit_offset ||
        gas->register_bit_width != bytes * 8 ||
        (gas->access_size && gas->access_size != (bytes == 4 ? 3 : 2)))
        return 0;
    return io_port(gas->address, bytes);
}

static uint16_t pm1a_control(const AcpiFadt *f)
{
    uint16_t port = f->pm1_cnt_len >= 2 ? io_port(f->pm1a_cnt_blk, f->pm1_cnt_len) : 0;
    if (!port && FADT_HAS(x_pm1a_cnt_blk))
        port = gas_io_port(&f->x_pm1a_cnt_blk, 2);
    return port;
}

uint16_t acpi_get_pmbase(void)
{
    const AcpiFadt *f = acpi_get_fadt();
    if (!f)
        return 0;
    uint16_t base = f->pm1_evt_len >= 4 ? io_port(f->pm1a_evt_blk, f->pm1_evt_len) & 0xff80u : 0;
    if (!base && FADT_HAS(x_pm1a_evt_blk))
        base = gas_io_port(&f->x_pm1a_evt_blk, 4) & 0xff80u;
    if (!base)
        base = pm1a_control(f) & 0xff80u;
    return base;
}

/* Preserve the original port-trace fixture with simulated I/O only. The
 * kernel never writes SMI_CMD during discovery or controller setup. */
#if __STDC_HOSTED__ && defined(ACPI_HOST_IO)
void acpi_enable_mode(void)
{
    const AcpiFadt *f = acpi_get_fadt();
    if (!f)
    {
        console_write_debug("[ACPI] FADT/FACP not found; cannot enable ACPI mode.\n");
        return;
    }
    if (!f->smi_cmd || !f->acpi_enable)
    {
        console_write_debug("[ACPI] SMI_CMD or ACPI_ENABLE is 0; skipping ACPI enable.\n");
        return;
    }
    uint16_t smi = io_port(f->smi_cmd, 1);
    uint16_t pm1a_cnt = pm1a_control(f);
    if (!smi || !pm1a_cnt)
    {
        console_write_debug("[ACPI] Invalid SMI_CMD or PM1a_CNT port. Skipping ACPI enable.\n");
        return;
    }

    console_write_debug("[ACPI] Enabling ACPI mode via SMI_CMD...\n");
    outb(smi, f->acpi_enable);
    for (int i = 0; i < 200000; ++i)
    {
        if (inw(pm1a_cnt) & 1)
        {
            console_write_debug("[ACPI] SCI_EN=1 (ACPI mode enabled)\n");
            return;
        }
        io_wait();
    }
    console_write_debug("[ACPI] SCI_EN did not set (timeout)\n");
}
#endif
