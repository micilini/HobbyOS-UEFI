/* Hosted bus-window test. The kernel owns discovery, the EFI memory contract,
 * conflict decisions and origin checks. Only mapping firmware is simulated. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/drivers/pci_ecam.h"
#include "../kernel/src/memory/boot_address.h"
#include "../kernel/src/memory/firmware_mapping.h"
#include "../kernel/src/memory/physical_internal.h"

typedef struct {
    uint64_t physical;
    uint32_t bytes;
    uint8_t *data;
} region_t;

static region_t regions[ACPI_ROOT_ENTRY_LIMIT + 2];
static boot_physical_objects_t boot;
static uint32_t region_count;
static unsigned grants, releases, probes;
static bool frozen;

static void read_bytes(void *data, size_t bytes)
{
    assert(fread(data, 1, bytes, stdin) == bytes);
}

static void load_firmware(void)
{
    read_bytes(&region_count, sizeof(region_count));
    assert(region_count >= 2 && region_count <= ACPI_ROOT_ENTRY_LIMIT + 2);
    for (unsigned i = 0; i < region_count; ++i) {
        region_t *r = &regions[i];
        read_bytes(&r->physical, sizeof(r->physical));
        read_bytes(&r->bytes, sizeof(r->bytes));
        assert(r->physical && r->bytes && r->bytes <= ACPI_TABLE_BYTE_LIMIT);
        for (unsigned k = 0; k < i; ++k) assert(regions[k].physical != r->physical);
        r->data = malloc(r->bytes);
        assert(r->data);
        read_bytes(r->data, r->bytes);
    }
    assert(getchar() == EOF && !ferror(stdin));
    boot.rsdp = regions[0].physical;
    boot.rsdp_bytes = regions[0].bytes;
}

const boot_physical_objects_t *physical_boot_objects(void)
{
    assert(!frozen);
    return &boot;
}

mapping_status_t firmware_mapping_acquire(uint64_t physical, size_t bytes, mapping_view_t *out)
{
    assert(!frozen && out && bytes);
    for (unsigned i = 0; i < region_count; ++i) {
        const region_t *r = &regions[i];
        if (r->physical != physical || r->bytes < bytes) continue;
        *out = (mapping_view_t){.physical = physical, .bytes = bytes, .cpu = r->data,
                                .handle = {.generation = ++grants}};
        return MAPPING_OK;
    }
    return MAPPING_INVALID;
}

mapping_status_t owned_mapping_release(mapping_handle_t handle)
{
    assert(!frozen && handle.generation && handle.generation <= grants && releases < grants);
    ++releases;
    return MAPPING_OK;
}

static void load_memory(void)
{
    EfiMemoryDescriptor descriptors[] = {
        {.Type = EFI_BOOT_SERVICES_DATA, .PhysicalStart = 0xa35ff000, .NumberOfPages = 1},
        {.Type = EFI_CONVENTIONAL_MEMORY, .PhysicalStart = 0x04000000, .NumberOfPages = 256},
        {.Type = EFI_MEMORY_MAPPED_IO, .PhysicalStart = 0xe0000000, .NumberOfPages = 65536},
    };
    MemoryMap map = {.Base = descriptors, .Size = sizeof(descriptors),
                     .DescriptorSize = sizeof(descriptors[0])};
    assert(physical_contract_init(&g_physical_contract, &map,
                                  KERNEL_IMAGE_OFFSET + 0x02000000,
                                  KERNEL_IMAGE_OFFSET + 0x02400000, 1));
}

static void refuse(uint64_t source)
{
    uint64_t first = 31, bytes = 47;
    assert(!pci_ecam_extent(source, &first, &bytes));
    assert(first == 31 && bytes == 47);
}

static void check_source(const pci_ecam_record_t *r)
{
    uint64_t first, bytes;
    assert(pci_ecam_extent(r->source, &first, &bytes));
    assert(first == r->first && bytes == r->bytes && r->source == r->canonical_source);
    assert(!pci_ecam_extent(r->source, NULL, &bytes));
    assert(!pci_ecam_extent(r->source, &first, NULL));
    refuse(r->source + 1);
    refuse(r->table_physical);

    /* Each mutation preserves the original table checksum. Include a change
     * to a different allocation in the same table when one is available. */
    const AcpiTableEntry *link = acpi_inventory_at(r->table_index);
    uint8_t *data = (void *)link->table;
    uint32_t count = (link->length - 44) / 16;
    unsigned offsets[] = {10, 44 + 16 * r->entry_index + 2,
                         44 + 16 * ((r->entry_index + 1) % count) + 2};
    for (unsigned k = 0; k < (count > 1 ? 3u : 2u); ++k) {
        uint8_t *p = data + offsets[k];
        ++p[0]; --p[1];
        refuse(r->source);
        --p[0]; ++p[1];
        ++probes;
    }
    g_physical_contract.ready = false;
    refuse(r->source);
    g_physical_contract.ready = true;
    assert(pci_ecam_extent(r->source, &first, &bytes));
}

int main(void)
{
    load_memory();
    load_firmware();
    init_acpi(regions[0].data);
    frozen = true;
    assert(acpi_inventory_count() && !pci_ecam_count() && !pci_ecam_at(0));
    refuse(regions[2].physical + 44);
    pci_ecam_init();
    unsigned count = pci_ecam_count(), ready = 0;
    assert(count <= PCI_ECAM_RECORD_LIMIT);
    assert(!pci_ecam_at(count) && !pci_ecam_at(UINT32_MAX));
    refuse(0);
    refuse(UINT64_MAX);
    assert(!strcmp(pci_ecam_status_name((pci_ecam_status_t)999), "invalid"));
    pci_ecam_init();
    assert(pci_ecam_count() == count);

    for (unsigned i = 0; i < count; ++i) {
        const pci_ecam_record_t *r = pci_ecam_at(i);
        assert(r);
        if (r->status == PCI_ECAM_READY) {
            check_source(r);
            ++ready;
        } else {
            /* A repeated ACPI link may describe the very same source. */
            bool alias = false;
            for (unsigned k = 0; k < count; ++k) {
                const pci_ecam_record_t *other = pci_ecam_at(k);
                if (other->source == r->source && other->status == PCI_ECAM_READY)
                    alias = true;
            }
            if (alias) assert(r->status == PCI_ECAM_DUPLICATE);
            else refuse(r->source);
        }
        printf("ROW %u %" PRIu64 " %u %u %u %" PRIu64 " %u %u %u %" PRIu64
               " %" PRIu64 " %" PRIu64 " %u %" PRIu64 " %s %s\n",
               r->table_index, r->table_physical, r->table_bytes, r->table_copies,
               r->entry_index, r->source, r->segment, r->start_bus, r->end_bus,
               r->base, r->first, r->bytes, r->copies, r->canonical_source,
               acpi_table_status_name(r->acpi_status), pci_ecam_status_name(r->status));
    }
    assert(ready <= PCI_ECAM_WINDOW_LIMIT);
    printf("DONE %u %u %u %u %u\n", acpi_inventory_count(), count, ready, probes, grants - releases);
    for (unsigned i = 0; i < region_count; ++i) free(regions[i].data);
    return 0;
}
