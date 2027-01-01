/* Exercise the retained NUMA inputs through the real discovery entry point. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/acpi/acpi.c"

static uint8_t rsdp[20], root[56], short_prefix[3], short_body[36];
static uint8_t first[48], slit[44], second[48];
static const boot_physical_objects_t boot = {.rsdp = 0x1000, .rsdp_bytes = sizeof(rsdp)};
static bool frozen;
static unsigned issued, released;

const boot_physical_objects_t *physical_boot_objects(void)
{
    assert(!frozen);
    return &boot;
}

mapping_status_t firmware_mapping_acquire(uint64_t physical, size_t bytes, mapping_view_t *out)
{
    static const struct { void *data; size_t length; } images[] = {
        {rsdp, sizeof(rsdp)}, {root, sizeof(root)}, {short_prefix, sizeof(short_prefix)},
        {short_body, sizeof(short_body)}, {first, sizeof(first)}, {slit, sizeof(slit)},
        {second, sizeof(second)}
    };
    assert(!frozen && physical >= 4096 && !(physical % 4096));
    unsigned i = physical / 4096 - 1;
    assert(i < sizeof(images) / sizeof(images[0]));
    assert(!acpi_inventory_count() && !acpi_find_table("SRAT"));
    if (bytes > images[i].length) {
        if (images[i].data != short_prefix) return MAPPING_INVALID;
        /* Simulate a mapper that mistakenly returns success with a short view. */
        bytes = images[i].length;
    }
    *out = (mapping_view_t){.handle = {.generation = ++issued}, .cpu = images[i].data,
                            .physical = physical, .bytes = bytes};
    return MAPPING_OK;
}

mapping_status_t owned_mapping_release(mapping_handle_t handle)
{
    assert(!frozen && handle.generation == issued && released < issued);
    ++released;
    return MAPPING_OK;
}

static void seal(uint8_t *data, unsigned size, unsigned offset)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < size; ++i) sum += data[i];
    data[offset] = (uint8_t)(0 - sum);
}

static void table(uint8_t *data, const char *sig, unsigned size)
{
    memcpy(data, sig, 4);
    data[4] = size;
    seal(data, size, 9);
}

int main(void)
{
    const void *address = (void *)1;
    uint64_t physical = 1, bytes = 1;
    assert(!acpi_retained_observe("SRAT", &address, &physical, &bytes));
    assert(!address && !physical && !bytes);

    memcpy(rsdp, "RSD PTR ", 8);
    rsdp[17] = 0x20;
    seal(rsdp, sizeof(rsdp), 8);
    for (unsigned i = 0; i < 5; ++i) root[37 + i * 4] = 0x30 + i * 0x10;
    table(root, "RSDT", sizeof(root));
    memcpy(short_prefix, "SRA", 3);
    table(first, "SRAT", sizeof(first));
    memcpy(short_body, first, sizeof(short_body));
    table(slit, "SLIT", sizeof(slit));
    table(second, "SRAT", sizeof(second));
    init_acpi(rsdp);
    frozen = true;
    assert(acpi_inventory_count() == 5 && issued - released == 5);
    assert(acpi_inventory_at(0)->status == ACPI_TABLE_INVALID && !acpi_inventory_at(0)->table);
    assert(acpi_inventory_at(1)->status == ACPI_TABLE_UNMAPPED && !acpi_inventory_at(1)->table);
    assert(acpi_table_status("SRAT") == ACPI_TABLE_OK);
    assert(acpi_retained_observe("SRAT", &address, &physical, &bytes) == 2);
    assert(address == first && physical == 0x5000 && bytes == sizeof(first));
    assert(acpi_inventory_at(4)->table == (const void *)second);
    assert(acpi_retained_observe("SLIT", &address, &physical, &bytes) == 1);
    assert(address == slit && physical == 0x6000 && bytes == sizeof(slit));
    assert(!acpi_retained_observe("APIC", &address, &physical, &bytes));
    assert(!address && !physical && !bytes);
    assert(!acpi_retained_observe(NULL, &address, &physical, &bytes));
    puts("PASS actual_acpi_retained_observe duplicates_counted=1 bounded_mappings=1 truncated_refused=2");
    return 0;
}
