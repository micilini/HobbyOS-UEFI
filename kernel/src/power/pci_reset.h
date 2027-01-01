#ifndef POWER_PCI_RESET_H
#define POWER_PCI_RESET_H

#include <stdbool.h>
#include <stdint.h>

/* The caller validates the live FADT against the retained plan. Availability
 * is a read-only check after PCI initialization. A successful terminal write
 * means that one byte was issued, not that the machine restarted. */
bool power_pci_reset_ready(uint64_t gas);
bool power_pci_reset_write(uint64_t gas, uint8_t value);

#endif
