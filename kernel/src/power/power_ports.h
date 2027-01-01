#ifndef POWER_PORTS_H
#define POWER_PORTS_H

#include <stddef.h>
#include "../acpi/acpi.h"

/* Extended FADT fields may be absent even when the legacy part is valid.
 * Only construct an extended field pointer once the whole GAS is present. */
static inline uint16_t power_block(const AcpiFadt *f, uint32_t legacy, size_t offset, unsigned bytes)
{
    if (bytes < 2 || bytes > UINT8_MAX) return 0;
    uint64_t port = legacy;
    if (!port) {
        if (offset > f->header.length || sizeof(AcpiGas) > f->header.length - offset) return 0;
        const AcpiGas *gas = (const void *)((const uint8_t *)f + offset);
        if (gas->address_space_id != 1 || gas->register_bit_offset) return 0;
        port = gas->address;
    }
    return port <= 0x10000u - bytes ? (uint16_t)port : 0;
}

static inline uint16_t power_reset_port(const AcpiFadt *f)
{
    if (!f || f->header.length <= offsetof(AcpiFadt, reset_value)) return 0;
    const AcpiGas *gas = &f->reset_reg;
    if (gas->address_space_id != 1 || gas->register_bit_offset ||
        gas->register_bit_width != 8 || gas->access_size > 1 ||
        gas->address > UINT16_MAX) return 0;
    return (uint16_t)gas->address;
}

#endif
