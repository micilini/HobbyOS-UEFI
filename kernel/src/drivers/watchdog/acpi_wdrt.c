#include "acpi_wdrt.h"

#include "../../acpi/acpi.h"
#include "../../core/io.h"
#include "../../graphics/console.h"

static uint32_t gas_read_u32(const AcpiGas *gas)
{
    if (!gas)
        return 0;

    if (gas->address_space_id != 1)
        return 0;

    uint16_t port = (uint16_t)(gas->address);

    uint8_t w = gas->register_bit_width;

    if (w <= 8)
        return (uint32_t)inb(port);
    if (w <= 16)
        return (uint32_t)inw(port);
    return inl(port);
}

static void gas_write_u32(const AcpiGas *gas, uint32_t value)
{
    if (!gas)
        return;

    if (gas->address_space_id != 1)
        return;

    uint16_t port = (uint16_t)(gas->address);
    uint8_t w = gas->register_bit_width;

    if (w <= 8)
    {
        outb(port, (uint8_t)value);
        return;
    }
    if (w <= 16)
    {
        outw(port, (uint16_t)value);
        return;
    }
    outl(port, value);
}

/* The first GAS after the 36-byte SDT header describes control. The next
 * one describes the counter and must never receive the stop operation. */
static const AcpiGas *wdrt_control(const AcpiSdtHeader *table)
{
    enum { WDRT_BASE_SIZE = 71 };
    if (!table || table->length < WDRT_BASE_SIZE) return NULL;
    const AcpiGas *control = (const void *)((const uint8_t *)table + sizeof(*table));
    if (control->address_space_id != 1 || control->register_bit_offset ||
        !control->address) return NULL;
    unsigned width = control->register_bit_width;
    if (width != 8 && width != 16 && width != 32) return NULL;
    unsigned bytes = width / 8;
    if ((control->access_size && control->access_size != (bytes == 4 ? 3 : bytes)) ||
        control->address > 0x10000u - bytes || (control->address & (bytes - 1))) return NULL;
    return control;
}

int acpi_wdrt_disable(void)
{
    const void *tbl = acpi_find_table("WDRT");
    if (!tbl)
    {
        console_write_debug("[WATCHDOG] ACPI WDRT: not present.\n");
        return 0;
    }

    const AcpiSdtHeader *wdrt = tbl;
    const AcpiGas *control = wdrt_control(wdrt);

    console_write_debug("[WATCHDOG] ACPI WDRT: present at 0x");
    console_print_hex((uint64_t)wdrt);
    console_write_debug(" len=");
    console_print_dec((uint64_t)wdrt->length);
    console_write_debug(" rev=");
    console_print_dec((uint64_t)wdrt->revision);
    console_write_debug("\n");

    if (!control)
    {
        console_write_debug("[WATCHDOG] ACPI WDRT: invalid or unsupported control register, skipping.\n");
        return 1;
    }

    console_write_debug("[WATCHDOG] ACPI WDRT: control GAS port=0x");
    console_print_hex((uint64_t)control->address);
    console_write_debug(" width=");
    console_print_dec((uint64_t)control->register_bit_width);
    console_write_debug("\n");

    uint32_t ctrl = gas_read_u32(control);
    uint32_t new_ctrl = (ctrl & ~1u);

    gas_write_u32(control, new_ctrl);

    console_write_debug("[WATCHDOG] ACPI WDRT: ctrl old=0x");
    console_print_hex((uint64_t)ctrl);
    console_write_debug(" new=0x");
    console_print_hex((uint64_t)new_ctrl);
    console_write_debug("\n");

    console_write_debug("[WATCHDOG] ACPI WDRT: disable attempt done.\n");
    return 1;
}
