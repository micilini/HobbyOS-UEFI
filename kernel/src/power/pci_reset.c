#include "pci_reset.h"
#include "../acpi/sleep.h"
#include "../cpu/mmio.h"
#include "../drivers/pci.h"
#include <stddef.h>

static void *reset_target(const acpi_power_plan_t *plan, uint64_t gas)
{
    if (!plan || plan->reset != ACPI_POWER_OK || plan->reset_kind != ACPI_RESET_PCI ||
        plan->reset_port || plan->reset_address != gas)
        return NULL;

    /* ACPI GAS uses four 16-bit words. Reject reserved bits and out-of-range
     * fields before narrowing, so a malformed address cannot select a peer. */
    uint64_t slot = gas >> 32;
    uint16_t function = (uint16_t)(gas >> 16);
    if (slot >= 32 || function >= 8) return NULL;
    return pci_root_reset_byte((uint8_t)slot, (uint8_t)function, (uint16_t)gas);
}

bool power_pci_reset_ready(uint64_t gas)
{
    return reset_target(acpi_power_plan(), gas) != NULL;
}

bool power_pci_reset_write(uint64_t gas, uint8_t value)
{
    const acpi_power_plan_t *plan = acpi_power_plan();
    if (!plan || plan->reset_value != value) return false;
    void *target = reset_target(plan, gas);
    if (!target) return false;
    mmio_write8(target, value);
    return true;
}
