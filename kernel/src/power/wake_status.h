#ifndef HOBBYOS_POWER_WAKE_STATUS_H
#define HOBBYOS_POWER_WAKE_STATUS_H

#include <stddef.h>
#include "../acpi/acpi.h"

/* Both PM1 event (status + enable) and control blocks use word I/O here.
 * A nonzero GAS must agree with any legacy port before either is trusted. */
static inline bool power_wake_block(const AcpiFadt *f, uint32_t legacy, size_t offset,
                                    unsigned bytes, uint16_t *port)
{
    uint64_t address = legacy;
    if (f->header.length > offset) {
        if (f->header.length - offset < sizeof(AcpiGas)) return false;
        const AcpiGas *gas = (const void *)((const uint8_t *)f + offset);
        if (gas->address) {
            if (gas->address_space_id != 1 || gas->register_bit_offset ||
                gas->register_bit_width != bytes * 8u ||
                (gas->access_size && gas->access_size != 2) ||
                (legacy && legacy != gas->address)) return false;
            address = gas->address;
        }
    }
    if (address > 0x10000u - bytes || (address & (bytes - 1u))) return false;
    *port = (uint16_t)address;
    return true;
}

static inline bool power_wake_overlap(uint16_t event, uint64_t port, unsigned bytes)
{
    return port && port < event + 4u && event < port + bytes;
}

/* A rejected descriptor still reserves the whole transfer that its
 * declared width, bit offset and access size could cover. */
static inline unsigned power_register_span(const AcpiGas *g, unsigned bytes)
{
    unsigned span = (g->register_bit_offset + g->register_bit_width + 7u) / 8u;
    if (g->access_size && g->access_size <= 4) {
        unsigned access = 1u << (g->access_size - 1);
        span = span ? (span + access - 1u) & ~(access - 1u) : access;
    }
    if (span > bytes) bytes = span;
    return bytes;
}

/* Account for both declarations of each other fixed register block, even
 * when its legacy and extended addresses disagree. Never access those ports. */
static inline bool power_wake_disjoint(const AcpiFadt *f, uint16_t event, uint32_t legacy,
                                       size_t offset, unsigned bytes, unsigned minimum)
{
    if (bytes < minimum) bytes = minimum;
    if (power_wake_overlap(event, legacy, bytes)) return false;
    if (f->header.length <= offset) return true;
    if (f->header.length - offset < sizeof(AcpiGas)) return false;
    const AcpiGas *gas = (const void *)((const uint8_t *)f + offset);
    return gas->address_space_id != 1 ||
           !power_wake_overlap(event, gas->address, power_register_span(gas, bytes));
}

static inline bool power_wake_safe(const AcpiFadt *f, uint16_t event, uint16_t ca, uint16_t cb)
{
    if (power_wake_overlap(event, ca, 2) || power_wake_overlap(event, cb, 2) ||
        power_wake_overlap(event, 0x60, 1) || power_wake_overlap(event, 0x64, 1) ||
        power_wake_overlap(event, f->smi_cmd, 1)) return false;
    return power_wake_disjoint(f, event, 0, offsetof(AcpiFadt, reset_reg), 1, 1) &&
           power_wake_disjoint(f, event, f->pm2_cnt_blk, offsetof(AcpiFadt, x_pm2_cnt_blk), f->pm2_cnt_len, 1) &&
           power_wake_disjoint(f, event, f->pm_tmr_blk, offsetof(AcpiFadt, x_pm_tmr_blk), f->pm_tmr_len, 4) &&
           power_wake_disjoint(f, event, f->gpe0_blk, offsetof(AcpiFadt, x_gpe0_blk), f->gpe0_blk_len, 2) &&
           power_wake_disjoint(f, event, f->gpe1_blk, offsetof(AcpiFadt, x_gpe1_blk), f->gpe1_blk_len, 2);
}

/* The caller supplies the checksum-verified, retained FADT. Validate both
 * blocks before exposing any write. A missing PM1b is allowed. */
static inline bool power_wake_ports(const AcpiFadt *f, uint16_t *a, uint16_t *b)
{
    if (!f || f->header.length < offsetof(AcpiFadt, reset_reg) ||
        f->header.length > ACPI_TABLE_BYTE_LIMIT || f->header.signature[0] != 'F' ||
        f->header.signature[1] != 'A' || f->header.signature[2] != 'C' ||
        f->header.signature[3] != 'P' || (f->flags & (1u << 20)) ||
        ((f->flags & (1u << 10)) && f->header.length <= offsetof(AcpiFadt, reset_value)) ||
        f->pm1_evt_len != 4 || f->pm1_cnt_len != 2) return false;

    uint16_t ea, eb, ca, cb;
    if (!power_wake_block(f, f->pm1a_evt_blk, offsetof(AcpiFadt, x_pm1a_evt_blk), 4, &ea) ||
        !power_wake_block(f, f->pm1b_evt_blk, offsetof(AcpiFadt, x_pm1b_evt_blk), 4, &eb) ||
        !power_wake_block(f, f->pm1a_cnt_blk, offsetof(AcpiFadt, x_pm1a_cnt_blk), 2, &ca) ||
        !power_wake_block(f, f->pm1b_cnt_blk, offsetof(AcpiFadt, x_pm1b_cnt_blk), 2, &cb) ||
        !ea || !ca || ea == eb || ca == cb ||
        !power_wake_safe(f, ea, ca, cb) ||
        (eb && !power_wake_safe(f, eb, ca, cb))) return false;
    *a = ea;
    *b = eb;
    return true;
}

static inline void power_clear_wake(const AcpiFadt *f, uint16_t expected_a, uint16_t expected_b,
                                    void (*write16)(uint16_t, uint16_t))
{
    uint16_t a, b;
    if (!write16 || !power_wake_ports(f, &a, &b) || a != expected_a || b != expected_b) return;
    /* ACPI PM1_STS is write-one-to-clear. Never echo unrelated status bits
     * or write the enable word in the upper half of the event block. */
    const uint16_t wak_sts = 1u << 15;
    write16(a, wak_sts);
    if (b) write16(b, wak_sts);
}

#endif
