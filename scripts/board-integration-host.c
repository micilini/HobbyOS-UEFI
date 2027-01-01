/* Feed retained ACPI tables to the real board, AML, registry and power code.
 * Each process has one discovery and an immutable boot/command publication. */
#include "../kernel/src/acpi/board.h"
#include "../kernel/src/acpi/madt.h"
#include "../kernel/src/acpi/sleep.h"
#include "../kernel/src/drivers/device_registry.h"
#include "../kernel/src/drivers/serial.h"
#include "../kernel/src/graphics/console.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "failed: %s\n", #expr); exit(97); \
} } while (0)

static AcpiTableEntry dsdt, entries[ACPI_ROOT_ENTRY_LIMIT];
static AcpiFadt fadt;
static unsigned links, observations, resolutions;
static bool discovering;
static char serial[65536], console[65536];
static size_t serial_len, console_len;

static void append(char *dst, size_t *used, const char *message)
{
    size_t len = strlen(message);
    CHECK(len && message[len-1] == '\n' && len < sizeof(serial) - *used);
    memcpy(dst + *used, message, len + 1);
    *used += len;
}

void serial_write_all(const char *message)
{
    append(serial, &serial_len, message);
}

void console_write(const char *message)
{
    append(console, &console_len, message);
}

/* Catch fresh acquisition attempts even if the frozen registry refuses them. */
bool __real_device_registry_begin(uint32_t id);
bool __wrap_device_registry_begin(uint32_t id)
{
    CHECK(discovering);
    return __real_device_registry_begin(id);
}

bool __real_device_registry_request(uint32_t, device_resource_kind_t, uint64_t, uint64_t);
bool __wrap_device_registry_request(uint32_t id, device_resource_kind_t kind,
                                    uint64_t first, uint64_t bytes)
{
    CHECK(discovering);
    return __real_device_registry_request(id, kind, first, bytes);
}

bool madt_resolve_isa_irq(uint8_t irq, uint32_t *gsi, irq_polarity_t *polarity,
                          irq_trigger_t *trigger)
{
    CHECK(discovering && irq < 16 && gsi && polarity && trigger);
    ++resolutions;
    if (irq == 3)
        return false;
    *gsi = irq == 1 ? 9 : irq;
    *polarity = IRQ_POLARITY_HIGH;
    *trigger = IRQ_TRIGGER_EDGE;
    return true;
}

unsigned acpi_retained_observe(const char *tag, const void **ptr, uint64_t *pa, uint64_t *bytes)
{
    CHECK(discovering && ptr && pa && bytes);
    ++observations;
    if (!strcmp(tag, "DSDT")) {
        *ptr = dsdt.table;
        *pa = dsdt.physical;
        *bytes = dsdt.length;
    } else {
        CHECK(!strcmp(tag, ACPI_SIG_FADT));
        *ptr = dsdt.table ? &fadt : NULL;
        *pa = dsdt.table ? 0xf0000 : 0;
        *bytes = dsdt.table ? sizeof(fadt) : 0;
    }
    return *ptr ? 1 : 0;
}

unsigned acpi_inventory_count(void)
{
    CHECK(discovering);
    return links;
}

const AcpiTableEntry *acpi_inventory_at(unsigned index)
{
    CHECK(discovering && index < links);
    return entries + index;
}

static void init_fadt(bool alias)
{
    fadt.header.length = sizeof(fadt);
    fadt.header.revision = 3;
    memcpy(fadt.header.signature, "FACP", 4);
    fadt.dsdt = fadt.x_dsdt = dsdt.physical;
    fadt.flags = 1u << 10;
    fadt.reset_reg = (AcpiGas){1, 8, 0, 1, alias ? 0x605 : 0xcf9};
    fadt.reset_value = 15;
    fadt.pm1_cnt_len = 2;
    fadt.pm1a_cnt_blk = 0x604;
    fadt.x_pm1a_cnt_blk = (AcpiGas){1, 16, 0, 2, 0x604};
    uint8_t sum = 0;
    for (size_t i = 0; i < sizeof(fadt); ++i)
        sum += ((const uint8_t *)&fadt)[i];
    fadt.header.checksum = -sum;
}

static void load(AcpiTableEntry *entry, const char *path, unsigned index)
{
    FILE *f = fopen(path, "rb");
    CHECK(f && !fseek(f, 0, SEEK_END));
    long len = ftell(f);
    CHECK(len >= (long)sizeof(AcpiSdtHeader) && len <= ACPI_TABLE_BYTE_LIMIT);
    rewind(f);
    uint8_t *data = malloc((size_t)len);
    CHECK(data && fread(data, 1, len, f) == (size_t)len && !fclose(f));
    entry->physical = 0x100000u + index * 0x10000u;
    entry->length = len;
    entry->table = (const AcpiSdtHeader *)data;
    memcpy(entry->signature, data, 4);
    CHECK(entry->table->length == entry->length);
    uint8_t sum = 0;
    for (long i = 0; i < len; ++i)
        sum += data[i];
    if (!sum)
        entry->status = ACPI_TABLE_OK;
    else {
        entry->status = ACPI_TABLE_CHECKSUM;
        entry->table = NULL;
        free(data);
    }
}

int main(int argc, char **argv)
{
    CHECK(argc >= 3 && (unsigned)(argc-3) <= ACPI_ROOT_ENTRY_LIMIT);
    const char *role = argv[1];
    if (strcmp(argv[2], "-"))
        load(&dsdt, argv[2], 0);
    init_fadt(!strcmp(role, "reset-overlap"));
    for (int i = 3; i < argc; ++i) {
        /* Repeated path = another root link to the same physical table. */
        int previous = 3;
        while (previous < i && strcmp(argv[previous], argv[i]))
            ++previous;
        if (previous == i)
            load(entries + links, argv[i], links + 1);
        else
            entries[links] = entries[previous - 3];
        entries[links].index = links;
        ++links;
    }
    uint8_t a = 99, b = 99;
    CHECK(!acpi_power_plan() && !acpi_get_s5_sleep_types(&a, &b) && !a && !b);
    acpi_board_report(false);
    acpi_board_report(true);
    CHECK(!serial_len && !console_len && !device_registry_count());
    if (!strcmp(role, "frozen-first")) {
        CHECK(device_registry_freeze());
        acpi_board_discover();
        acpi_board_report(false);
        CHECK(!acpi_power_plan() && !device_registry_count() && !serial_len);
    } else {
        discovering = true;
        if (!strcmp(role, "prior-owner")) {
            uint32_t id = DEVICE_PCI_ID(0);
            CHECK(device_registry_add(id) && device_registry_request(id, DEVICE_IO, 0x400, 4));
            CHECK(device_registry_begin(id) && device_registry_finish(id, true));
        }
        acpi_board_discover();
        discovering = false;
        CHECK(observations == 2);
        acpi_board_discover();
        acpi_board_report(false);
        acpi_board_report(true);
        CHECK(!serial_len && !console_len);
        CHECK(device_registry_freeze());
        const acpi_power_plan_t *p = acpi_power_plan();
        CHECK(p);
        bool available = acpi_get_s5_sleep_types(&a, &b);
        printf("S5 %u %u %u resolves=%u\n", (unsigned)available, a, b, resolutions);
    }
    /* Querying published data must not depend on firmware memory. */
    free((void *)dsdt.table);
    for (unsigned i = 0; i < links; ++i)
        if (entries[i].physical == 0x100000u + (i+1) * 0x10000u)
            free((void *)entries[i].table);
    if (!strcmp(role, "frozen-first")) {
        puts("FROZEN");
        return 0;
    }
    unsigned count = device_registry_count();
    for (unsigned pass = 0; pass < 3; ++pass) {
        serial_len = console_len = 0;
        acpi_board_discover();
        acpi_board_report(pass != 0);
        CHECK(device_registry_count() == count);
        if (!pass)
            CHECK(serial_len && !console_len);
        else {
            CHECK(console_len);
#ifdef HOBBYOS_SERIAL_CONSOLE
            CHECK(!serial_len);
#else
            CHECK(serial_len == console_len && !strcmp(serial, console));
#endif
        }
        puts("===report===");
        fputs(pass ? console : serial, stdout);
    }
    return 0;
}
