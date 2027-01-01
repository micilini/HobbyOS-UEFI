#include "board.h"
#include "acpi.h"
#include "aml_static.h"
#include "madt.h"
#include "sleep.h"
#include "../drivers/device_registry.h"
#include "../drivers/serial.h"
#include "../graphics/console.h"
#include "../libc/string.h"

typedef struct {
    uint64_t source;
    aml_static_status_t status;
} definition_block_t;

static struct {
    definition_block_t blocks[1 + ACPI_ROOT_ENTRY_LIMIT];
    unsigned count, repeats;
    bool incomplete;
} board;

static void load_block(const AcpiSdtHeader *table, uint64_t physical, uint64_t mapped)
{
    if (table) {
        for (unsigned i = 0; i < board.count; ++i) {
            if (board.blocks[i].source == physical) {
                ++board.repeats;
                return;
            }
        }
    }
    definition_block_t *block = &board.blocks[board.count++];
    block->source = physical;
    block->status = AML_STATIC_INVALID;
    if (table && mapped >= sizeof(*table) && table->length == mapped &&
        mapped <= ACPI_TABLE_BYTE_LIMIT)
        block->status = aml_static_feed((const uint8_t *)(table + 1),
                                        (uint32_t)(mapped - sizeof(*table)), physical);
    if (block->status != AML_STATIC_OK)
        board.incomplete = true;
}

static uint32_t supplier(const char *path)
{
    for (unsigned i = 0; i < aml_static_count(); ++i)
        if (!strcmp(aml_static_at(i)->path, path))
            return DEVICE_ACPI_ID(i);
    return DEVICE_MISSING_ID;
}

static void request_resources(unsigned index)
{
    const aml_static_device_t *d = aml_static_at(index);
    uint32_t id = DEVICE_ACPI_ID(index);
    if (d->status != AML_STATIC_OK) {
        device_registry_refuse(id, DEVICE_UNSUPPORTED);
        return;
    }
    for (unsigned i = 0; i < d->resource_count; ++i) {
        const aml_static_resource_t *r = d->resources + i;
        device_resource_kind_t kind;
        uint64_t first = r->first;
        switch (r->kind) {
        case AML_STATIC_MMIO: kind = DEVICE_MMIO; break;
        case AML_STATIC_IO: kind = DEVICE_IO; break;
        case AML_STATIC_IRQ: kind = DEVICE_GSI; break;
        case AML_STATIC_ISA_IRQ: {
            uint32_t gsi;
            irq_polarity_t polarity;
            irq_trigger_t trigger;
            if (first >= 16 || r->bytes != 1 ||
                !madt_resolve_isa_irq((uint8_t)first, &gsi, &polarity, &trigger)) {
                device_registry_refuse(id, DEVICE_INVALID_RESOURCE);
                return;
            }
            first = gsi;
            kind = DEVICE_GSI;
            break;
        }
        default: device_registry_refuse(id, DEVICE_INVALID_RESOURCE); return;
        }
        if (!device_registry_request(id, kind, first, r->bytes)) {
            device_registry_refuse(id, DEVICE_INVALID_RESOURCE);
            return;
        }
    }
    for (unsigned i = 0; i < d->dependency_count; ++i) {
        if (!device_registry_depend(id, supplier(d->dependencies[i]))) {
            device_registry_refuse(id, DEVICE_INVALID_DEPENDENCY);
            return;
        }
    }
}

void acpi_board_discover(void)
{
    if (board.count || device_registry_frozen())
        return;
    aml_static_begin();
    const void *dsdt;
    uint64_t physical, bytes;
    acpi_retained_observe("DSDT", &dsdt, &physical, &bytes);
    load_block(dsdt, physical, bytes);
    for (unsigned i = 0; i < acpi_inventory_count(); ++i) {
        const AcpiTableEntry *e = acpi_inventory_at(i);
        if (!strncmp(e->signature, "SSDT", 4))
            load_block(e->status == ACPI_TABLE_OK ? e->table : NULL, e->physical, e->length);
    }
    aml_static_finish();
    acpi_power_discover(board.incomplete);

    /* A ready firmware reservation describes a fixed resource. It does not
     * bind a driver, execute a control method, read a BAR or touch the bus. */
    unsigned count = aml_static_count();
    for (unsigned i = 0; i < count; ++i)
        device_registry_add(DEVICE_ACPI_ID(i));
    for (unsigned i = 0; i < count; ++i)
        request_resources(i);
    for (unsigned pass = 0; pass < count; ++pass) {
        bool progress = false;
        device_registry_refresh();
        for (unsigned i = 0; i < count; ++i) {
            uint32_t id = DEVICE_ACPI_ID(i);
            const device_instance_t *device = device_registry_find(id);
            if (device && device->state == DEVICE_FOUND && device_registry_begin(id)) {
                device_registry_finish(id, true);
                progress = true;
            }
        }
        if (!progress)
            break;
    }
}

static void report(const char *text, bool command)
{
    if (command)
        console_write(text);
#ifdef HOBBYOS_SERIAL_CONSOLE
    if (command)
        return;
#endif
    serial_write_all(text);
}

/* Keep firmware strings with spaces or punctuation in a single field. */
static const char *identity(char *dest, const char *src)
{
    const char *hex = "0123456789ABCDEF";
    char *p = dest;
    if (!*src)
        return "-";
    while (*src) {
        unsigned char c = *src++;
        if (c == ' ' || c == '=' || c == '%') {
            *p++ = '%';
            *p++ = hex[c >> 4];
            *p++ = hex[c & 15];
        } else
            *p++ = (char)c;
    }
    *p = 0;
    return dest;
}

void acpi_board_report(bool command)
{
    if (!device_registry_frozen())
        return;
    const acpi_power_plan_t *power = acpi_power_plan();
    if (!power)
        return;
    char line[640], hid[3 * AML_STATIC_ID_BYTES], uid[3 * AML_STATIC_ID_BYTES];
    const char *source = command ? "command" : "boot";
    ksnprintf(line, sizeof(line),
              "[BOARD] source=%s tables=%u repeated=%u incomplete=%u reservations=%u\n",
              source, board.count, board.repeats, (unsigned)board.incomplete, aml_static_count());
    report(line, command);
    for (unsigned i = 0; i < board.count; ++i) {
        const definition_block_t *b = &board.blocks[i];
        ksnprintf(line, sizeof(line), "[AML] kind=%s physical=0x%llx status=%s\n",
                  i ? "SSDT" : "DSDT", (unsigned long long)b->source, aml_static_status_name(b->status));
        report(line, command);
    }
    for (unsigned i = 0; i < aml_static_count(); ++i) {
        const aml_static_device_t *d = aml_static_at(i);
        const device_instance_t *instance = device_registry_find(DEVICE_ACPI_ID(i));
        if (!instance) {
            report("[RESERVATION] status=registry_full\n", command);
            continue;
        }
        ksnprintf(line, sizeof(line),
                  "[RESERVATION] id=%u generation=%llu path=%s hid=%s uid=%s adr_valid=%u adr=0x%llx "
                  "first=0x%llx last=0x%llx aml=%s state=%s reason=%s owner=%u supplier=%u "
                  "claimed=%u resources=%u dependencies=%u\n",
                  instance->id, (unsigned long long)instance->generation, d->path,
                  identity(hid, d->hid), identity(uid, d->uid), (unsigned)d->has_address,
                  (unsigned long long)d->address, (unsigned long long)d->source,
                  (unsigned long long)d->last_source, aml_static_status_name(d->status),
                  device_state_name(instance->state), device_reason_name(instance->reason),
                  instance->owner, instance->supplier, (unsigned)instance->claimed,
                  instance->resource_count, d->dependency_count);
        report(line, command);
        for (unsigned n = 0; n < instance->resource_count; ++n) {
            const device_resource_t *r = &instance->resources[n];
            ksnprintf(line, sizeof(line), "[RESOURCE] id=%u kind=%s first=0x%llx bytes=0x%llx\n",
                      instance->id, device_resource_name(r->kind),
                      (unsigned long long)r->first, (unsigned long long)r->bytes);
            report(line, command);
        }
        for (unsigned n = 0; n < d->dependency_count; ++n) {
            ksnprintf(line, sizeof(line), "[DEPENDENCY] id=%u path=%s\n",
                      instance->id, d->dependencies[n]);
            report(line, command);
        }
    }
    report("[MEMORY_SOURCE] map=UEFI smbios_inventory=not_imported spd=not_probed\n", command);
    ksnprintf(line, sizeof(line),
              "[POWER_PLAN] reset=%s port=0x%x value=0x%x control=%s pm1a=0x%x pm1b=0x%x s5=%s a=%u b=%u\n",
              acpi_power_status_name(power->reset), power->reset_port, power->reset_value,
              acpi_power_status_name(power->control), power->pm1a, power->pm1b,
              aml_static_status_name(power->sleep), power->type_a, power->type_b);
    report(line, command);
    if (power->reset_kind != ACPI_RESET_PORT) {
        ksnprintf(line, sizeof(line), "[RESET_REGISTER] space=%s address=0x%llx\n",
                  power->reset_kind == ACPI_RESET_MMIO ? "mmio" : "pci",
                  (unsigned long long)power->reset_address);
        report(line, command);
    }
}
