#include "acpi.h"
#include "utils.h"

static const EFI_GUID acpi_legacy = ACPI_TABLE_GUID;
static const EFI_GUID acpi_extended = ACPI_20_TABLE_GUID;

/* Only select an address here. The early serial reader uses the EFI map to
 * bound table reads, and the value is retained for the kernel handoff. */
void *find_acpi_rsdp(void)
{
    if (!SystemTable || !SystemTable->ConfigurationTable)
        return NULL;

    void *legacy = NULL;
    for (UINTN i = 0; i < SystemTable->NumberOfTableEntries; ++i) {
        const EFI_CONFIGURATION_TABLE *entry = &SystemTable->ConfigurationTable[i];
        if (!entry->VendorTable)
            continue;
        if (!memcmp(&entry->VendorGuid, &acpi_extended, sizeof(EFI_GUID)))
            return entry->VendorTable;
        if (!legacy && !memcmp(&entry->VendorGuid, &acpi_legacy, sizeof(EFI_GUID)))
            legacy = entry->VendorTable;
    }
    return legacy;
}
