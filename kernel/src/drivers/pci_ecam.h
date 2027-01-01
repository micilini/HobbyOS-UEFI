#ifndef PCI_ECAM_H
#define PCI_ECAM_H

#include "../acpi/acpi.h"

#define PCI_ECAM_RECORD_LIMIT 512u
#define PCI_ECAM_WINDOW_LIMIT 256u
#define PCI_ECAM_NO_ENTRY UINT32_MAX

typedef enum
{
    PCI_ECAM_READY,
    PCI_ECAM_DUPLICATE,
    PCI_ECAM_ACPI_REJECTED,
    PCI_ECAM_INVALID_TABLE,
    PCI_ECAM_TABLE_RESERVED,
    PCI_ECAM_UNSUPPORTED_REVISION,
    PCI_ECAM_NO_SPACE,
    PCI_ECAM_ENTRY_RESERVED,
    PCI_ECAM_BUS_RANGE,
    PCI_ECAM_ALIGNMENT,
    PCI_ECAM_ADDRESS_RANGE,
    PCI_ECAM_PROTECTED,
    PCI_ECAM_UNSUPPORTED_SEGMENT,
    PCI_ECAM_LOGICAL_CONFLICT,
    PCI_ECAM_PHYSICAL_CONFLICT,
    PCI_ECAM_BOTH_CONFLICTS,
    PCI_ECAM_CONTAINED
} pci_ecam_status_t;

/* Root order, then entry order. A table refusal has PCI_ECAM_NO_ENTRY
 * and no source. Otherwise source is the physical address of the 16-byte
 * allocation record. Base is relative to bus zero, first to start_bus.
 * Copy counts include only exact matches, including the row itself.
 * A contained row points to the widest accepted source without granting
 * a second mapping or changing that row's original bus bounds. */
typedef struct
{
    uint64_t table_physical, source, base, first, bytes, canonical_source;
    uint32_t table_index, table_bytes, entry_index, table_copies, copies;
    uint16_t segment;
    uint8_t start_bus, end_bus;
    AcpiTableStatus acpi_status;
    pci_ecam_status_t status;
} pci_ecam_record_t;

/* Call once after init_acpi. Readers never build or modify the catalog. */
void pci_ecam_init(void);
unsigned pci_ecam_count(void);
const pci_ecam_record_t *pci_ecam_at(unsigned index);
const char *pci_ecam_status_name(pci_ecam_status_t status);
/* Only a retained, unchanged, canonical READY source authorizes MMIO. */
bool pci_ecam_extent(uint64_t source, uint64_t *first, uint64_t *bytes);

#endif
