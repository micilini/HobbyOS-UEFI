/* Exercise the production decoders. No register reads or writes are linked. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/power/power_ports.h"
#include "../kernel/src/drivers/watchdog/acpi_wdat.c"
#include "../kernel/src/drivers/watchdog/acpi_wdrt.c"

static unsigned checks;
#define CHECK(x) do { ++checks; assert(x); } while (0)

static void fadt_limits(void)
{
    _Static_assert(offsetof(AcpiFadt, reset_reg) == 116, "legacy extent");
    _Static_assert(offsetof(AcpiFadt, reset_value) == 128, "reset byte");
    const size_t gas = offsetof(AcpiFadt, x_pm1a_cnt_blk);
    AcpiFadt f = { .x_pm1a_cnt_blk = {1,16,0,2,0x1000}, .reset_reg = {1,8,0,1,0xcf9} };
    for (unsigned size = 116; size <= sizeof(f); ++size) {
        f.header.length = size;
        void *data = malloc(size);
        assert(data);
        memcpy(data, &f, size);
        CHECK(power_reset_port(data) == (size >= 129 ? 0xcf9 : 0));
        CHECK(power_block(data, 0, gas, 2) == (size >= gas+12 ? 0x1000 : 0));
        CHECK(power_block(data, 0x2000, gas, 2) == 0x2000);
        free(data);
    }
    CHECK(!power_reset_port(NULL));
    f.reset_reg.address += 65536; CHECK(!power_reset_port(&f));
    f.reset_reg.address = 0xcf9;
    f.reset_reg.access_size = 3; CHECK(!power_reset_port(&f));
    f.reset_reg.access_size = 0; CHECK(power_reset_port(&f) == 0xcf9);
    f.reset_reg.register_bit_offset = 1; CHECK(!power_reset_port(&f));
    f.reset_reg.register_bit_offset = 0;
    f.reset_reg.register_bit_width = 16; CHECK(!power_reset_port(&f));
    f.reset_reg.register_bit_width = 8; f.reset_reg.address_space_id = 0;
    CHECK(!power_reset_port(&f));
    CHECK(!power_block(&f, 0x10020, gas, 2));
    CHECK(!power_block(&f, 0xffff, gas, 2));
    CHECK(power_block(&f, 0xfffe, gas, 2) == 0xfffe);
    CHECK(!power_block(&f, 0xff00, gas, 1));
    CHECK(!power_block(&f, 0, SIZE_MAX, 2));
    f.x_pm1a_cnt_blk.address = 0xffff;
    CHECK(!power_block(&f, 0, gas, 2));
    f.x_pm1a_cnt_blk.address = 0x11000;
    CHECK(!power_block(&f, 0, gas, 2));
    f.x_pm1a_cnt_blk.address = 0x1000;
    f.x_pm1a_cnt_blk.address_space_id = 0;
    CHECK(!power_block(&f, 0, gas, 2));
}

static void watchdog_limits(void)
{
    uint8_t bytes[71] = {0};
    AcpiSdtHeader *header = (void *)bytes;
    AcpiGas *control = (void *)(bytes+36);
    AcpiGas *counter = (void *)(bytes+48);
    *control = (AcpiGas){1,32,0,3,0x1800};
    *counter = (AcpiGas){1,32,0,3,0x1804};
    header->length = 70;
    CHECK(!wdrt_control(header));
    header->length++;
    CHECK(wdrt_control(header) == control && wdrt_control(header)->address != counter->address);
    control->address += 65536; CHECK(!wdrt_control(header));
    control->address = 0xffff; CHECK(!wdrt_control(header));
    control->address = 0x1800; control->access_size = 2; CHECK(!wdrt_control(header));
    control->register_bit_width = 16; CHECK(wdrt_control(header) == control);
    control->register_bit_offset = 1; CHECK(!wdrt_control(header));
    control->register_bit_offset = 0; control->address_space_id = 0; CHECK(!wdrt_control(header));
    control->address_space_id = 1; control->address = 0; CHECK(!wdrt_control(header));

    for (unsigned size = 36; size < sizeof(AcpiTableWdat); ++size) {
        AcpiSdtHeader *tiny = calloc(1, size);
        assert(tiny);
        tiny->length = size;
        CHECK(!wdat_entries((const void *)tiny));
        free(tiny);
    }
    struct { AcpiTableWdat table; AcpiWdatEntry entry; } t = {0};
    t.table.header.length = sizeof(t);
    t.table.header_length = sizeof(t.table);
    t.table.entries = 1;
    CHECK(wdat_entries(&t.table) == &t.entry);
    t.table.header.length--; CHECK(!wdat_entries(&t.table));
    t.table.header.length++; t.table.header_length--; CHECK(!wdat_entries(&t.table));
    t.table.header_length = UINT32_MAX; CHECK(!wdat_entries(&t.table));
    t.table.header_length = sizeof(t.table);
    t.table.entries = UINT32_MAX; CHECK(!wdat_entries(&t.table));
    AcpiGenericAddress gas = {1,16,0,2,0xfffe};
    CHECK(wdat_register_valid(&gas));
    gas.address++; CHECK(!wdat_register_valid(&gas));
    gas.address++; CHECK(!wdat_register_valid(&gas));
    gas.address = 0x1800; gas.register_bit_offset = 64; CHECK(!wdat_register_valid(&gas));
    gas.register_bit_offset = 1; CHECK(!wdat_register_valid(&gas));
    gas.register_bit_width = 15; CHECK(wdat_register_valid(&gas));
    gas.register_bit_width = 0; CHECK(!wdat_register_valid(&gas));
    gas = (AcpiGenericAddress){1,64,0,4,0x1800}; CHECK(!wdat_register_valid(&gas));
    gas.address_space_id = 0; CHECK(wdat_register_valid(&gas));
    gas.address = (UINT64_C(1)<<48)-8; CHECK(wdat_register_valid(&gas));
    gas.address += 8; CHECK(!wdat_register_valid(&gas));
    gas.address = UINT64_MAX; CHECK(!wdat_register_valid(&gas));
    gas.address = 0x2000; gas.address_space_id = 2; CHECK(!wdat_register_valid(&gas));
}

int main(void)
{
    fadt_limits();
    watchdog_limits();
    printf("ACPI_CONSUMERS checks=%u status=PASS\n", checks);
}
