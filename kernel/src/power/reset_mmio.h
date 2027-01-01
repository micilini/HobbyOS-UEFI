#ifndef POWER_RESET_MMIO_H
#define POWER_RESET_MMIO_H

#include <stdbool.h>
#include <stdint.h>

/* Common FADT, EFI device memory and resource checks. Only the individual
 * register providers can bind an address to a mapping origin. */
bool power_mmio_byte_available(uint64_t source, uint64_t address);
/* Resolve only the reset byte declared by the unique retained FADT. */
bool power_reset_mmio_extent(uint64_t source, uint64_t *address, uint64_t *bytes);
/* Single device-initialization owner, after the device registry freezes. */
bool power_reset_mmio_init(void);
/* Run before stopping any CPU. Does not read the hardware register. */
bool power_reset_mmio_ready(uint64_t address, uint8_t value);
/* Terminal operation. No mapping, locking, readback or allocation. */
bool power_reset_mmio_write(uint64_t address, uint8_t value);

#endif
