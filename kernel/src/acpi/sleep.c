#include "sleep.h"
#include "../power/wake_status.h"
#include <stddef.h>

#define RESET_REGISTER_SUPPORTED (1u << 10)
#define HARDWARE_REDUCED (1u << 20)
#define IAPC_8042 (1u << 1)

_Static_assert(offsetof(AcpiFadt, smi_cmd) == 48 &&
               offsetof(AcpiFadt, acpi_enable) == 52 &&
               offsetof(AcpiFadt, iapc_boot_arch) == 109 &&
               offsetof(AcpiFadt, flags) == 112 &&
               offsetof(AcpiFadt, reset_value) == 128 &&
               offsetof(AcpiFadt, sleep_control_reg) == 244 &&
               offsetof(AcpiFadt, sleep_status_reg) == 256 &&
               sizeof(AcpiGas) == 12, "FADT power fields");

static acpi_power_plan_t plan;
static unsigned published;

const char *acpi_power_status_name(acpi_power_status_t status)
{
    static const char *const names[] = {
        "ok", "absent", "truncated", "conflict", "unsupported", "not_advertised",
        "bad_port", "bad_width", "bad_access", "bad_address"
    };
    return (unsigned)status < sizeof(names) / sizeof(names[0]) ? names[status] : "unknown";
}

static acpi_power_status_t gas_port(const AcpiGas *gas, unsigned bytes)
{
    if (gas->address_space_id != 1)
        return ACPI_POWER_UNSUPPORTED;
    if (!gas->address || gas->address > 0x10000u - bytes)
        return ACPI_POWER_BAD_PORT;
    if (gas->register_bit_offset || gas->register_bit_width != bytes * 8u)
        return ACPI_POWER_BAD_WIDTH;
    /* AccessSize encodes byte and word as 1 and 2 respectively. */
    if (gas->access_size && gas->access_size != bytes)
        return ACPI_POWER_BAD_ACCESS;
    return ACPI_POWER_OK;
}

static bool register_alias(const AcpiFadt *f, const AcpiGas *target);

static acpi_power_status_t reset_register(const AcpiFadt *f, acpi_power_plan_t *out)
{
    if (!(f->flags & RESET_REGISTER_SUPPORTED))
        return ACPI_POWER_NOT_ADVERTISED;
    if (f->header.revision < 2)
        return ACPI_POWER_UNSUPPORTED;
    if (f->header.length <= offsetof(AcpiFadt, reset_value))
        return ACPI_POWER_TRUNCATED;
    const AcpiGas *g = &f->reset_reg;
    if (g->address_space_id == 1) {
        acpi_power_status_t status = gas_port(g, 1);
        if (status != ACPI_POWER_OK) return status;
        out->reset_port = (uint16_t)g->address;
    } else {
        if (g->address_space_id != 0 && g->address_space_id != 2)
            return ACPI_POWER_UNSUPPORTED;
        if (g->register_bit_width != 8 || g->register_bit_offset)
            return ACPI_POWER_BAD_WIDTH;
        if (g->access_size > 1) return ACPI_POWER_BAD_ACCESS;
        /* PCI GAS names a device, function and register on segment 0,
         * bus 0. Never truncate a reserved bit into a different target. */
        const uint64_t pci_mask = (UINT64_C(31) << 32) | (7u << 16) | 0xfffu;
        if (!g->address || (g->address_space_id == 2 ?
            (g->address & ~pci_mask) != 0 : (g->address >> 52) != 0))
            return ACPI_POWER_BAD_ADDRESS;
        if (register_alias(f, g)) return ACPI_POWER_CONFLICT;
        out->reset_kind = g->address_space_id == 2 ? ACPI_RESET_PCI : ACPI_RESET_MMIO;
        out->reset_address = g->address;
    }
    out->reset_value = f->reset_value;
    return ACPI_POWER_OK;
}

static bool in_block(uint64_t port, uint64_t first, unsigned bytes)
{
    return first && port >= first && port - first < bytes;
}

/* A rejected GAS can still alias another register. Check its full declared
 * I/O span without narrowing a 64-bit address or wrapping the end. */
static bool gas_span_covers(const AcpiGas *g, unsigned bytes, uint64_t address)
{
    bytes = power_register_span(g, bytes);
    return in_block(address, g->address, bytes);
}

static bool gas_covers(const AcpiGas *g, unsigned bytes, uint64_t port)
{
    return g->address_space_id == 1 && gas_span_covers(g, bytes, port);
}

/* Compare only like address spaces. Even an unsupported control block
 * reserves its declared extent. A partial descriptor cannot be inspected. */
static bool alias_at(const AcpiFadt *f, const AcpiGas *target, uint64_t address)
{
    if (target != &f->reset_reg && (f->flags & RESET_REGISTER_SUPPORTED) &&
        f->reset_reg.address_space_id == target->address_space_id &&
        gas_span_covers(&f->reset_reg, 1, address)) return true;
    const struct { size_t offset; unsigned bytes, minimum; } blocks[] = {
        {offsetof(AcpiFadt, x_pm1a_evt_blk), f->pm1_evt_len, 4},
        {offsetof(AcpiFadt, x_pm1b_evt_blk), f->pm1_evt_len, 4},
        {offsetof(AcpiFadt, x_pm1a_cnt_blk), f->pm1_cnt_len, 2},
        {offsetof(AcpiFadt, x_pm1b_cnt_blk), f->pm1_cnt_len, 2},
        {offsetof(AcpiFadt, x_pm2_cnt_blk), f->pm2_cnt_len, 1},
        {offsetof(AcpiFadt, x_pm_tmr_blk), f->pm_tmr_len, 4},
        {offsetof(AcpiFadt, x_gpe0_blk), f->gpe0_blk_len, 2},
        {offsetof(AcpiFadt, x_gpe1_blk), f->gpe1_blk_len, 2},
        {offsetof(AcpiFadt, sleep_control_reg), 1, 1},
        {offsetof(AcpiFadt, sleep_status_reg), 1, 1}
    };
    for (unsigned i = 0; i < sizeof(blocks) / sizeof(blocks[0]); ++i) {
        size_t offset = blocks[i].offset;
        if (f->header.length <= offset) break;
        if (f->header.length < offset + sizeof(AcpiGas)) return true;
        const AcpiGas *g = (const void *)((const uint8_t *)f + offset);
        unsigned bytes = blocks[i].bytes;
        if (bytes < blocks[i].minimum) bytes = blocks[i].minimum;
        if (g != target && g->address_space_id == target->address_space_id &&
            gas_span_covers(g, bytes, address)) return true;
    }
    return false;
}

static bool register_alias(const AcpiFadt *f, const AcpiGas *target)
{
    return alias_at(f, target, target->address);
}

/* An extended memory block has no legacy port alias. A 32-bit event
 * descriptor covers the status word and the adjacent enable word. */
static acpi_power_status_t memory_block(const AcpiFadt *f, const AcpiGas *g,
                                        uint32_t legacy, unsigned bytes, uint64_t *address)
{
    if (f->header.revision < 2) return ACPI_POWER_UNSUPPORTED;
    if (legacy) return ACPI_POWER_CONFLICT;
    if (g->register_bit_width != bytes * 8u || g->register_bit_offset)
        return ACPI_POWER_BAD_WIDTH;
    if (g->access_size && g->access_size != 2) return ACPI_POWER_BAD_ACCESS;
    if ((g->address >> 52) || (g->address & (bytes - 1u))) return ACPI_POWER_BAD_ADDRESS;
    for (unsigned i = 0; i < bytes; ++i)
        if (alias_at(f, g, g->address + i)) return ACPI_POWER_CONFLICT;
    *address = g->address;
    return ACPI_POWER_OK;
}

/* Legacy blocks are inside the validated fixed prefix. Form an extended
 * descriptor pointer only when the complete GAS is inside this FADT. */
static bool fixed_covers(const AcpiFadt *f, uint64_t port, uint32_t legacy,
                         size_t offset, unsigned length, unsigned minimum)
{
    unsigned bytes = length < minimum ? minimum : length;
    if (in_block(port, legacy, bytes)) return true;
    if (f->header.length < offset + sizeof(AcpiGas)) return false;
    const AcpiGas *gas = (const void *)((const uint8_t *)f + offset);
    return gas_covers(gas, bytes, port);
}

/* Neither declaration of a fixed block authorizes another operation to
 * alias it, even when the legacy and extended addresses disagree. */
static bool other_fixed_covers(const AcpiFadt *f, uint64_t port)
{
    return fixed_covers(f, port, f->pm1a_evt_blk, offsetof(AcpiFadt, x_pm1a_evt_blk), f->pm1_evt_len, 4) ||
           fixed_covers(f, port, f->pm1b_evt_blk, offsetof(AcpiFadt, x_pm1b_evt_blk), f->pm1_evt_len, 4) ||
           fixed_covers(f, port, f->pm2_cnt_blk, offsetof(AcpiFadt, x_pm2_cnt_blk), f->pm2_cnt_len, 1) ||
           fixed_covers(f, port, f->pm_tmr_blk, offsetof(AcpiFadt, x_pm_tmr_blk), f->pm_tmr_len, 4) ||
           fixed_covers(f, port, f->gpe0_blk, offsetof(AcpiFadt, x_gpe0_blk), f->gpe0_blk_len, 2) ||
           fixed_covers(f, port, f->gpe1_blk, offsetof(AcpiFadt, x_gpe1_blk), f->gpe1_blk_len, 2);
}

static bool pm1_covers(const AcpiFadt *f, uint64_t port)
{
    return fixed_covers(f, port, f->pm1a_cnt_blk, offsetof(AcpiFadt, x_pm1a_cnt_blk), f->pm1_cnt_len, 2) ||
           fixed_covers(f, port, f->pm1b_cnt_blk, offsetof(AcpiFadt, x_pm1b_cnt_blk), f->pm1_cnt_len, 2);
}

static bool reserved_port(const AcpiFadt *f, uint64_t port)
{
    return port == 0x60 || port == 0x64 || port == f->smi_cmd ||
           gas_covers(&f->reset_reg, 1, port) || pm1_covers(f, port) ||
           other_fixed_covers(f, port);
}

/* ACPI 5.0 introduced this pair of byte registers. A hardware-reduced
 * platform never falls through to PM1. Keep memory addresses full-width. */
static acpi_power_status_t reduced_registers(const AcpiFadt *f)
{
    if (f->header.length < offsetof(AcpiFadt, reset_reg) ||
        f->header.length > ACPI_TABLE_BYTE_LIMIT)
        return ACPI_POWER_TRUNCATED;
    if (f->header.revision < 5 || !(f->flags & HARDWARE_REDUCED) ||
        f->header.signature[0] != 'F' || f->header.signature[1] != 'A' ||
        f->header.signature[2] != 'C' || f->header.signature[3] != 'P')
        return ACPI_POWER_UNSUPPORTED;
    if (f->header.length < offsetof(AcpiFadt, sleep_status_reg) + sizeof(AcpiGas))
        return ACPI_POWER_TRUNCATED;
    const AcpiGas *control = &f->sleep_control_reg, *status = &f->sleep_status_reg;
    acpi_power_status_t a = gas_port(control, 1), b = gas_port(status, 1);
    /* Validate declared I/O before any other address space. Unsupported or
     * absent peers cannot hide a port conflict or a malformed descriptor. */
    if ((a == ACPI_POWER_OK && reserved_port(f, control->address)) ||
        (b == ACPI_POWER_OK && reserved_port(f, status->address)))
        return ACPI_POWER_CONFLICT;
    if (a != ACPI_POWER_OK && a != ACPI_POWER_UNSUPPORTED) return a;
    if (b != ACPI_POWER_OK && b != ACPI_POWER_UNSUPPORTED) return b;
    if (control->address_space_id > 1 || status->address_space_id > 1)
        return ACPI_POWER_UNSUPPORTED;
    if (a == ACPI_POWER_OK && b == ACPI_POWER_OK)
        return control->address == status->address ? ACPI_POWER_CONFLICT : ACPI_POWER_OK;
    const AcpiGas *pair[] = {control, status};
    for (unsigned i = 0; i < 2; ++i) {
        const AcpiGas *g = pair[i];
        if (g->address_space_id == 1) continue;
        /* An entirely absent peer of an I/O register does not declare MMIO. */
        if ((a == ACPI_POWER_OK || b == ACPI_POWER_OK) && !g->address &&
            !g->register_bit_width && !g->register_bit_offset && !g->access_size)
            return ACPI_POWER_UNSUPPORTED;
        if (!g->address || g->address >> 52) return ACPI_POWER_BAD_ADDRESS;
        if (g->register_bit_width != 8 || g->register_bit_offset) return ACPI_POWER_BAD_WIDTH;
        if (g->access_size > 1) return ACPI_POWER_BAD_ACCESS;
    }
    return ((!control->address_space_id && register_alias(f, control)) ||
            (!status->address_space_id && register_alias(f, status))) ?
           ACPI_POWER_CONFLICT : ACPI_POWER_OK;
}

static bool reduced_byte_matches(const AcpiGas *gas, uint16_t port, uint64_t address,
                                 const acpi_power_plan_t *p)
{
    if (gas->address_space_id == 1)
        return !address && port == gas->address && port != p->reset_port;
    return !port && address == gas->address &&
           (p->reset_kind != ACPI_RESET_MMIO || address != p->reset_address);
}

bool acpi_reduced_ports_match(const AcpiFadt *f, const acpi_power_plan_t *p)
{
    if (!f || !p || !p->reduced || p->control != ACPI_POWER_OK ||
        p->pm1a || p->pm1b || p->smi != ACPI_POWER_UNSUPPORTED ||
        p->smi_port || p->acpi_enable || reduced_registers(f) != ACPI_POWER_OK)
        return false;
    return reduced_byte_matches(&f->sleep_control_reg, p->sleep_control, p->sleep_control_address, p) &&
           reduced_byte_matches(&f->sleep_status_reg, p->sleep_status, p->sleep_status_address, p);
}

/* Preserve the reset and keyboard exclusions even when only the first
 * reduced register is complete, or the other register failed validation. */
static bool reduced_covers(const AcpiFadt *f, uint64_t port)
{
    if (!(f->flags & HARDWARE_REDUCED) || f->header.revision < 5 || !port)
        return false;
    return (f->header.length >= offsetof(AcpiFadt, sleep_control_reg) + sizeof(AcpiGas) &&
            gas_covers(&f->sleep_control_reg, 1, port)) ||
           (f->header.length >= offsetof(AcpiFadt, sleep_status_reg) + sizeof(AcpiGas) &&
            gas_covers(&f->sleep_status_reg, 1, port));
}

static acpi_power_status_t control_word(const AcpiFadt *f, uint32_t legacy,
                                         size_t offset, uint16_t *port, uint64_t *memory)
{
    uint32_t address = legacy;
    if (f->header.length > offset) {
        if (f->header.length - offset < sizeof(AcpiGas))
            return ACPI_POWER_TRUNCATED;
        const AcpiGas *gas = (const void *)((const uint8_t *)f + offset);
        if (gas->address) {
            if (!gas->address_space_id)
                return memory_block(f, gas, legacy, 2, memory);
            acpi_power_status_t status = gas_port(gas, 2);
            if (status != ACPI_POWER_OK)
                return status;
            if (legacy && legacy != gas->address)
                return ACPI_POWER_CONFLICT;
            address = (uint32_t)gas->address;
        }
    }
    if (address > 0xfffeu)
        return ACPI_POWER_BAD_PORT;
    *port = (uint16_t)address;
    return ACPI_POWER_OK;
}

/* Keep the established all-port wake path separate. A mixed set is
 * used only if every declared event and control has a known destination. */
static acpi_power_status_t pm1_events(const AcpiFadt *f, uint16_t a, uint16_t b,
                                      acpi_pm1_memory_t *m)
{
    size_t offsets[] = {offsetof(AcpiFadt, x_pm1a_evt_blk), offsetof(AcpiFadt, x_pm1b_evt_blk)};
    uint32_t legacy[] = {f->pm1a_evt_blk, f->pm1b_evt_blk};
    const AcpiGas *gas[2] = {0};
    bool needed = acpi_pm1_uses_memory(m);
    for (unsigned i = 0; i < 2; ++i) {
        if (f->header.length < offsets[i] + sizeof(AcpiGas)) continue;
        const AcpiGas *g = (const void *)((const uint8_t *)f + offsets[i]);
        if (g->address && !g->address_space_id) {
            gas[i] = g;
            needed = true;
        }
    }
    if (!needed) return ACPI_POWER_OK;
    for (unsigned i = 0; i < 2; ++i) {
        if (gas[i]) {
            acpi_power_status_t status = memory_block(f, gas[i], legacy[i], 4,
                                                      &m->address[PM1_STATUS_A + i]);
            if (status != ACPI_POWER_OK) return status;
        } else {
            uint16_t port;
            if (!power_wake_block(f, legacy[i], offsets[i], 4, &port) ||
                (port && !power_wake_safe(f, port, a, b))) return ACPI_POWER_CONFLICT;
            m->event_port[i] = port;
        }
    }
    bool ea = m->event_port[0] || gas[0], eb = m->event_port[1] || gas[1];
    if ((ea || eb) && f->pm1_evt_len != 4) return ACPI_POWER_BAD_WIDTH;
    if ((!ea && eb) || (m->event_port[0] && m->event_port[0] == m->event_port[1]))
        return ACPI_POWER_CONFLICT;
    return ACPI_POWER_OK;
}

static acpi_power_status_t controls(const AcpiFadt *f, acpi_power_plan_t *out)
{
    out->reduced = (f->flags & HARDWARE_REDUCED) != 0;
    if (out->reduced) {
        acpi_power_status_t result = reduced_registers(f);
        if (result == ACPI_POWER_OK) {
            if (f->sleep_control_reg.address_space_id == 1)
                out->sleep_control = (uint16_t)f->sleep_control_reg.address;
            else
                out->sleep_control_address = f->sleep_control_reg.address;
            if (f->sleep_status_reg.address_space_id == 1)
                out->sleep_status = (uint16_t)f->sleep_status_reg.address;
            else
                out->sleep_status_address = f->sleep_status_reg.address;
        }
        return result;
    }
    if (f->pm1_cnt_len != 2)
        return ACPI_POWER_BAD_WIDTH;
    uint16_t a = 0, b = 0;
    acpi_pm1_memory_t m = {0};
    acpi_power_status_t status = control_word(f, f->pm1a_cnt_blk,
        offsetof(AcpiFadt, x_pm1a_cnt_blk), &a, &m.address[PM1_CONTROL_A]);
    if (status != ACPI_POWER_OK)
        return status;
    if (!a && !m.address[PM1_CONTROL_A])
        return ACPI_POWER_ABSENT;
    status = control_word(f, f->pm1b_cnt_blk,
        offsetof(AcpiFadt, x_pm1b_cnt_blk), &b, &m.address[PM1_CONTROL_B]);
    if (status != ACPI_POWER_OK)
        return status;
    if (a && b && a < b + 2u && b < a + 2u)
        return ACPI_POWER_CONFLICT;
    status = pm1_events(f, a, b, &m);
    if (status != ACPI_POWER_OK) return status;
    out->pm1 = m;
    out->pm1a = a;
    out->pm1b = b;
    return ACPI_POWER_OK;
}

static acpi_power_status_t smi_command(const AcpiFadt *f)
{
    if (f->flags & HARDWARE_REDUCED)
        return ACPI_POWER_UNSUPPORTED;
    if (!f->smi_cmd && !f->acpi_enable)
        return ACPI_POWER_ABSENT;
    if (!f->smi_cmd || f->smi_cmd > UINT16_MAX)
        return ACPI_POWER_BAD_PORT;
    if (!f->acpi_enable)
        return ACPI_POWER_NOT_ADVERTISED;
    return ACPI_POWER_OK;
}

static bool reset_covers(const AcpiFadt *f, uint64_t port)
{
    return f->header.revision >= 2 && (f->flags & RESET_REGISTER_SUPPORTED) &&
           f->header.length >= offsetof(AcpiFadt, reset_value) &&
           gas_covers(&f->reset_reg, 1, port);
}

static bool control_conflict(const AcpiFadt *f, uint16_t first)
{
    if (!first) return false;
    for (unsigned port = first; port < first + 2u; ++port)
        if (port == 0x60 || port == 0x64 || port == f->smi_cmd ||
            reset_covers(f, port) || other_fixed_covers(f, port)) return true;
    return false;
}

static void discover_registers(const AcpiFadt *f, acpi_power_plan_t *out)
{
    out->reset = reset_register(f, out);
    out->control = controls(f, out);
    out->warm_restart = out->reduced && f->header.revision >= 5;
    out->smi = smi_command(f);
    out->i8042 = f->header.revision < 3 ? ACPI_POWER_UNSUPPORTED :
                 (f->iapc_boot_arch & IAPC_8042) ? ACPI_POWER_OK : ACPI_POWER_NOT_ADVERTISED;

    uint16_t reset = out->reset_port;
    uint32_t smi = f->smi_cmd;
    bool smi_kbd = smi == 0x60 || smi == 0x64;

    /* Reset at 0x64 is the single intentional alias. Only a valid
     * one-byte reset descriptor can share the keyboard command port. */
    if (out->i8042 == ACPI_POWER_OK &&
        (smi_kbd || reset_covers(f, 0x60) || (reset != 0x64 && reset_covers(f, 0x64)) ||
         pm1_covers(f, 0x60) || pm1_covers(f, 0x64) ||
         reduced_covers(f, 0x60) || reduced_covers(f, 0x64) ||
         other_fixed_covers(f, 0x60) || other_fixed_covers(f, 0x64)))
        out->i8042 = ACPI_POWER_CONFLICT;
    if (out->reset == ACPI_POWER_OK && out->reset_kind == ACPI_RESET_PORT) {
        if (reset == smi || reset == 0x60 || pm1_covers(f, reset) ||
            reduced_covers(f, reset) || other_fixed_covers(f, reset))
            out->reset = ACPI_POWER_CONFLICT;
        else if (reset == 0x64)
            out->reset = out->i8042;
    }
    if (!out->reduced && out->control == ACPI_POWER_OK &&
        (control_conflict(f, out->pm1a) || control_conflict(f, out->pm1b)))
        out->control = ACPI_POWER_CONFLICT;
    /* Only issue ACPI_ENABLE when SCI_EN can be confirmed on the same PM1a.
     * Firmware with SCI_EN already set need not supply a usable SMI command. */
    if (out->smi == ACPI_POWER_OK)
        out->smi = (smi_kbd || reset_covers(f, smi) || pm1_covers(f, smi) ||
                    other_fixed_covers(f, smi)) ? ACPI_POWER_CONFLICT : out->control;

    if (out->reset != ACPI_POWER_OK) {
        out->reset_port = 0;
        out->reset_value = 0;
    }
    if (out->control != ACPI_POWER_OK) {
        out->pm1a = out->pm1b = 0;
        out->pm1 = (acpi_pm1_memory_t){0};
    }
    if (out->smi == ACPI_POWER_OK) {
        out->smi_port = (uint16_t)smi;
        out->acpi_enable = f->acpi_enable;
    }
}

bool acpi_power_registers_match(const AcpiFadt *f, const acpi_power_plan_t *p)
{
    if (!f || !p || f->header.length < offsetof(AcpiFadt, reset_reg) ||
        f->header.length > ACPI_TABLE_BYTE_LIMIT)
        return false;
    acpi_power_plan_t live = {0};
    discover_registers(f, &live);
    for (unsigned i = 0; i < PM1_WORDS; ++i)
        if (live.pm1.address[i] != p->pm1.address[i]) return false;
    for (unsigned i = 0; i < 2; ++i)
        if (live.pm1.event_port[i] != p->pm1.event_port[i]) return false;
    return live.reset == p->reset && live.i8042 == p->i8042 &&
           live.reset_kind == p->reset_kind && live.reset_address == p->reset_address &&
           live.reset_port == p->reset_port && live.reset_value == p->reset_value &&
           live.reduced == p->reduced && live.warm_restart == p->warm_restart &&
           live.control == p->control && live.pm1a == p->pm1a && live.pm1b == p->pm1b &&
           live.smi == p->smi && live.smi_port == p->smi_port && live.acpi_enable == p->acpi_enable &&
           live.sleep_control == p->sleep_control && live.sleep_status == p->sleep_status &&
           live.sleep_control_address == p->sleep_control_address &&
           live.sleep_status_address == p->sleep_status_address;
}

void acpi_power_discover(bool incomplete_aml)
{
    if (__atomic_load_n(&published, __ATOMIC_ACQUIRE))
        return;
    plan = (acpi_power_plan_t){0};
    const void *data = NULL;
    uint64_t physical, bytes;
    unsigned count = acpi_retained_observe(ACPI_SIG_FADT, &data, &physical, &bytes);
    const AcpiFadt *f = data;
    acpi_power_status_t status = ACPI_POWER_OK;
    if (count > 1)
        status = ACPI_POWER_CONFLICT;
    else if (!count || !f)
        status = ACPI_POWER_ABSENT;
    else if (bytes < offsetof(AcpiFadt, reset_reg) ||
             f->header.length < offsetof(AcpiFadt, reset_reg) || f->header.length > bytes)
        status = ACPI_POWER_TRUNCATED;
    if (status != ACPI_POWER_OK)
        plan.reset = plan.control = plan.smi = plan.i8042 = status;
    else
        discover_registers(f, &plan);
    uint8_t a = 0, b = 0;
    plan.sleep = incomplete_aml ? AML_STATIC_INCOMPLETE : aml_static_s5(&a, &b);
    if (plan.sleep == AML_STATIC_OK) {
        if (a > 7 || b > 7)
            plan.sleep = AML_STATIC_INVALID;
        else {
            plan.type_a = a;
            plan.type_b = b;
        }
    }
    __atomic_store_n(&published, 1u, __ATOMIC_RELEASE);
}

const acpi_power_plan_t *acpi_power_plan(void)
{
    return __atomic_load_n(&published, __ATOMIC_ACQUIRE) ? &plan : NULL;
}

bool acpi_get_s5_sleep_types(uint8_t *a, uint8_t *b)
{
    if (!a || !b)
        return false;
    *a = *b = 0;
    const acpi_power_plan_t *p = acpi_power_plan();
    /* The panic consumer uses only the two control ports. */
    if (!p || p->reduced || p->pm1.address[PM1_CONTROL_A] || p->pm1.address[PM1_CONTROL_B] ||
        p->control != ACPI_POWER_OK || p->sleep != AML_STATIC_OK)
        return false;
    *a = p->type_a;
    *b = p->type_b;
    return true;
}
