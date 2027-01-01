#include "pci_ecam.h"
#include "pci.h"
#include "../libc/memory.h"
#include "../memory/physical_internal.h"

_Static_assert(sizeof(McfgHeader) == 44 && sizeof(McfgDeviceConfig) == 16, "MCFG wire format");
_Static_assert(PCI_ECAM_RECORD_LIMIT >= ACPI_ROOT_ENTRY_LIMIT, "one refusal per MCFG link");

#define ECAM_BUS_BYTES (UINT64_C(1) << 20)

/* Original allocation bytes share their index with the public record.
 * A later origin check can compare the entire retained table without a
 * new mapping or trusting a length loaded from mutable firmware. */
typedef struct
{
    const AcpiSdtHeader *view;
    McfgHeader header;
    uint32_t first_record, entries;
} ecam_table_t;

enum { ECAM_NEW, ECAM_BUILDING, ECAM_PUBLISHED };
static unsigned ecam_state, ecam_count;
static ecam_table_t ecam_tables[ACPI_ROOT_ENTRY_LIMIT];
static McfgDeviceConfig ecam_allocations[PCI_ECAM_RECORD_LIMIT];
static pci_ecam_record_t ecam_records[PCI_ECAM_RECORD_LIMIT];

static pci_ecam_status_t ecam_table_check(const AcpiTableEntry *link, ecam_table_t *table)
{
    if (link->status != ACPI_TABLE_OK)
        return PCI_ECAM_ACPI_REJECTED;

    uint32_t bytes = link->length;
    if (!link->table || !link->physical || bytes > ACPI_TABLE_BYTE_LIMIT ||
        bytes < sizeof(McfgHeader) + sizeof(McfgDeviceConfig) ||
        (bytes - sizeof(McfgHeader)) % sizeof(McfgDeviceConfig) ||
        link->physical > PHYSICAL_ADDRESS_LIMIT - bytes)
        return PCI_ECAM_INVALID_TABLE;

    memcpy(&table->header, link->table, sizeof(table->header));
    const AcpiSdtHeader *header = &table->header.Header;
    if (memcmp(header->signature, ACPI_SIG_MCFG, 4) || header->length != bytes ||
        header->revision != link->revision)
        return PCI_ECAM_INVALID_TABLE;
    uint8_t sum = 0;
    const uint8_t *raw = (const uint8_t *)link->table;
    for (uint32_t i = 0; i < bytes; ++i)
        sum += raw[i];
    if (sum)
        return PCI_ECAM_INVALID_TABLE;
    if (header->revision != 1)
        return PCI_ECAM_UNSUPPORTED_REVISION;
    if (table->header.Reserved)
        return PCI_ECAM_TABLE_RESERVED;

    table->view = link->table;
    table->entries = (bytes - sizeof(McfgHeader)) / sizeof(McfgDeviceConfig);
    return PCI_ECAM_READY;
}

static pci_ecam_status_t ecam_window(pci_ecam_record_t *record, const McfgDeviceConfig *raw)
{
    record->segment = raw->PciSegmentGroupNumber;
    record->base = raw->BaseAddress;
    record->start_bus = raw->StartBus;
    record->end_bus = raw->EndBus;
    if (raw->Reserved)
        return PCI_ECAM_ENTRY_RESERVED;
    if (record->start_bus > record->end_bus)
        return PCI_ECAM_BUS_RANGE;
    if (record->base & (ECAM_BUS_BYTES - 1))
        return PCI_ECAM_ALIGNMENT;

    /* EndBus is inclusive even at 255. The base always describes bus 0. */
    uint64_t begin = record->start_bus * ECAM_BUS_BYTES;
    uint64_t end = (record->end_bus + 1u) * ECAM_BUS_BYTES;
    if (!record->base || record->base > PHYSICAL_ADDRESS_LIMIT - end)
        return PCI_ECAM_ADDRESS_RANGE;
    record->first = record->base + begin;
    record->bytes = end - begin;
    if (!physical_device_extent_allowed(record->first, record->bytes))
        return PCI_ECAM_PROTECTED;

    record->canonical_source = record->source;
    record->copies = 1;
    return record->segment ? PCI_ECAM_UNSUPPORTED_SEGMENT : PCI_ECAM_READY;
}

static unsigned ecam_table_copies(const ecam_table_t *table, unsigned links)
{
    unsigned copies = 0;
    uint32_t bytes = table->header.Header.length;
    for (unsigned i = 0; i < links; ++i)
    {
        const ecam_table_t *other = &ecam_tables[i];
        if (other->view && other->header.Header.length == bytes &&
            !memcmp(table->view, other->view, bytes))
            ++copies;
    }
    return copies;
}

/* A shared prefix translates every common bus to the same physical address.
 * Only segment zero can supply a live window. */
static bool ecam_same_prefix(const pci_ecam_record_t *a, const pci_ecam_record_t *b)
{
    return !a->segment && !b->segment && a->base == b->base &&
           a->start_bus == b->start_bus;
}

/* Compare each usable definition to every peer, even when that peer already
 * conflicts. A third entry must reject every member of a duplicate group.
 * Nonzero segments cannot grant access but still occupy physical space. */
static void ecam_resolve(unsigned index)
{
    pci_ecam_record_t *r = &ecam_records[index];
    if (!r->copies)
        return;
    bool logical = false, physical = false;
    unsigned canonical = index;
    for (unsigned i = 0; i < ecam_count; ++i)
    {
        const pci_ecam_record_t *peer = &ecam_records[i];
        if (i == index || !peer->copies)
            continue;
        if (!memcmp(&ecam_allocations[index], &ecam_allocations[i], sizeof(McfgDeviceConfig)))
        {
            ++r->copies;
            if (peer->source < r->canonical_source ||
                (peer->source == r->canonical_source && i < canonical))
            {
                r->canonical_source = peer->source;
                canonical = i;
            }
            continue;
        }
        /* Separate tables may publish different inclusive limits. Overlapping
         * nonidentical entries within a single MCFG remain a conflict. */
        if (r->table_physical != peer->table_physical && ecam_same_prefix(r, peer))
            continue;
        if (r->segment == peer->segment && r->start_bus <= peer->end_bus &&
            peer->start_bus <= r->end_bus)
            logical = true;
        if (r->first < peer->first + peer->bytes && peer->first < r->first + r->bytes)
            physical = true;
    }
    /* Never splice a range or extend an allocation beyond its recorded end. */
    if (r->segment)
        return;
    if (logical && physical)
        r->status = PCI_ECAM_BOTH_CONFLICTS;
    else if (logical)
        r->status = PCI_ECAM_LOGICAL_CONFLICT;
    else if (physical)
        r->status = PCI_ECAM_PHYSICAL_CONFLICT;
    else if (index != canonical)
        r->status = PCI_ECAM_DUPLICATE;
}

/* Run after every direct conflict and exact-copy count is known. A conflict
 * anywhere in the widest window also blocks its shorter prefixes. In
 * particular, a shorter entry cannot rescue a disputed tail by changing
 * which table appeared first. */
static void ecam_resolve_prefix(unsigned index)
{
    pci_ecam_record_t *r = &ecam_records[index];
    if (!r->copies || r->segment)
        return;
    const pci_ecam_record_t *widest = r;
    bool logical = false, physical = false;
    for (unsigned i = 0; i < ecam_count; ++i)
    {
        const pci_ecam_record_t *peer = &ecam_records[i];
        if (!peer->copies || !ecam_same_prefix(r, peer))
            continue;
        if (peer->status == PCI_ECAM_LOGICAL_CONFLICT || peer->status == PCI_ECAM_BOTH_CONFLICTS)
            logical = true;
        if (peer->status == PCI_ECAM_PHYSICAL_CONFLICT || peer->status == PCI_ECAM_BOTH_CONFLICTS)
            physical = true;
        if (peer->end_bus > widest->end_bus ||
            (peer->end_bus == widest->end_bus && peer->source < widest->source))
            widest = peer;
    }
    if (logical || physical)
        r->status = logical && physical ? PCI_ECAM_BOTH_CONFLICTS :
                    logical ? PCI_ECAM_LOGICAL_CONFLICT : PCI_ECAM_PHYSICAL_CONFLICT;
    else if (r->end_bus < widest->end_bus)
    {
        r->canonical_source = widest->source;
        r->status = PCI_ECAM_CONTAINED;
    }
}

static void ecam_collect(unsigned links)
{
    /* Count all rows before granting any window. On overflow retain one
     * diagnostic per MCFG link and refuse the entire potentially partial set. */
    unsigned rows = 0, tables = 0;
    for (unsigned i = 0; i < links; ++i)
    {
        const AcpiTableEntry *link = acpi_inventory_at(i);
        if (!link || link->index != i)
            return;
        if (memcmp(link->signature, ACPI_SIG_MCFG, 4))
            continue;
        ecam_table_t *table = &ecam_tables[i];
        pci_ecam_record_t *r = &ecam_records[tables++];
        r->table_index = i;
        r->table_physical = link->physical;
        r->table_bytes = link->length;
        r->entry_index = PCI_ECAM_NO_ENTRY;
        r->acpi_status = link->status;
        r->status = ecam_table_check(link, table);
        rows += table->entries ? table->entries : 1;
    }
    if (rows > PCI_ECAM_RECORD_LIMIT)
    {
        for (unsigned i = 0; i < tables; ++i)
            if (ecam_records[i].status == PCI_ECAM_READY)
                ecam_records[i].status = PCI_ECAM_NO_SPACE;
        ecam_count = tables;
        return;
    }

    /* Expand the table descriptions in reverse so no unread one is lost. */
    unsigned next = rows;
    for (unsigned i = tables; i > 0; --i)
    {
        pci_ecam_record_t row = ecam_records[i - 1];
        ecam_table_t *table = &ecam_tables[row.table_index];
        if (!table->entries)
        {
            ecam_records[--next] = row;
            continue;
        }
        next -= table->entries;
        table->first_record = next;
        row.table_copies = ecam_table_copies(table, links);
        const uint8_t *data = (const uint8_t *)table->view + sizeof(McfgHeader);
        memcpy(&ecam_allocations[next], data, table->entries * sizeof(McfgDeviceConfig));
        for (unsigned j = 0; j < table->entries; ++j)
        {
            pci_ecam_record_t *r = &ecam_records[next + j];
            *r = row;
            r->entry_index = j;
            r->source = r->table_physical + sizeof(McfgHeader) + j * sizeof(McfgDeviceConfig);
            r->status = ecam_window(r, &ecam_allocations[next + j]);
        }
    }
    ecam_count = rows;
    for (unsigned i = 0; i < ecam_count; ++i)
        ecam_resolve(i);
    for (unsigned i = 0; i < ecam_count; ++i)
        ecam_resolve_prefix(i);
}

void pci_ecam_init(void)
{
    unsigned expected = ECAM_NEW;
    if (!__atomic_compare_exchange_n(&ecam_state, &expected, ECAM_BUILDING, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    unsigned links = acpi_inventory_count();
    if (links <= ACPI_ROOT_ENTRY_LIMIT)
        ecam_collect(links);
    __atomic_store_n(&ecam_state, ECAM_PUBLISHED, __ATOMIC_RELEASE);
}

unsigned pci_ecam_count(void)
{
    return __atomic_load_n(&ecam_state, __ATOMIC_ACQUIRE) == ECAM_PUBLISHED ? ecam_count : 0;
}

const pci_ecam_record_t *pci_ecam_at(unsigned index)
{
    return index < pci_ecam_count() ? &ecam_records[index] : NULL;
}

bool pci_ecam_extent(uint64_t source, uint64_t *first, uint64_t *bytes)
{
    if (!source || !first || !bytes)
        return false;
    unsigned count = pci_ecam_count();
    for (unsigned i = 0; i < count; ++i)
    {
        const pci_ecam_record_t *r = &ecam_records[i];
        if (r->status != PCI_ECAM_READY || r->source != source)
            continue;
        const ecam_table_t *table = &ecam_tables[r->table_index];
        const AcpiTableEntry *link = acpi_inventory_at(r->table_index);
        if (!link || link->index != r->table_index || link->status != ACPI_TABLE_OK ||
            link->physical != r->table_physical || link->length != r->table_bytes ||
            link->revision != table->header.Header.revision || link->table != table->view ||
            memcmp(link->signature, ACPI_SIG_MCFG, 4) ||
            memcmp(link->table, &table->header, sizeof(table->header)) ||
            memcmp((const uint8_t *)link->table + sizeof(McfgHeader),
                   &ecam_allocations[table->first_record], table->entries * sizeof(McfgDeviceConfig)) ||
            !physical_device_extent_allowed(r->first, r->bytes))
            return false;
        *first = r->first;
        *bytes = r->bytes;
        return true;
    }
    return false;
}

const char *pci_ecam_status_name(pci_ecam_status_t status)
{
    switch (status)
    {
        case PCI_ECAM_READY: return "ready";
        case PCI_ECAM_DUPLICATE: return "duplicate";
        case PCI_ECAM_CONTAINED: return "contained";
        case PCI_ECAM_ACPI_REJECTED: return "acpi_rejected";
        case PCI_ECAM_INVALID_TABLE: return "invalid_table";
        case PCI_ECAM_TABLE_RESERVED: return "table_reserved";
        case PCI_ECAM_UNSUPPORTED_REVISION: return "unsupported_revision";
        case PCI_ECAM_NO_SPACE: return "no_space";
        case PCI_ECAM_ENTRY_RESERVED: return "entry_reserved";
        case PCI_ECAM_BUS_RANGE: return "bus_range";
        case PCI_ECAM_ALIGNMENT: return "alignment";
        case PCI_ECAM_ADDRESS_RANGE: return "address_range";
        case PCI_ECAM_PROTECTED: return "protected";
        case PCI_ECAM_UNSUPPORTED_SEGMENT: return "unsupported_segment";
        case PCI_ECAM_LOGICAL_CONFLICT: return "logical_conflict";
        case PCI_ECAM_PHYSICAL_CONFLICT: return "physical_conflict";
        case PCI_ECAM_BOTH_CONFLICTS: return "both_conflicts";
        default: return "invalid";
    }
}
