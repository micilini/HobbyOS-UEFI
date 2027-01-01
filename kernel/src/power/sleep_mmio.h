#ifndef POWER_SLEEP_MMIO_H
#define POWER_SLEEP_MMIO_H

#include <stdbool.h>
#include <stdint.h>

/* Discover a single byte of a reduced-hardware ACPI sleep pair. */
bool power_sleep_mmio_extent(uint64_t source, bool status, uint64_t *address, uint64_t *bytes);
/* Single initialization owner, after firmware and driver discovery. */
bool power_sleep_mmio_init(void);
/* Check the pair before stopping devices and parking processors. The
 * MMIO argument is zero for a port, which comes only from the saved FADT.
 * This backend requires at least one mapped register. */
bool power_sleep_mmio_ready(uint64_t control, uint64_t status);
/* Terminal operation. No mapping, locking, allocation or register reads. */
bool power_sleep_mmio_write(uint64_t control, uint64_t status, uint8_t request);

#endif
