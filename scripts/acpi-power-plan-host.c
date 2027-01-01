/* One boot per process. Only the retained FADT view is synthetic. The AML
 * catalog and power plan are linked from their production translation units. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/acpi/sleep.h"

_Static_assert(ACPI_PM1_SCI_EN == 1, "SCI_EN is bit zero of PM1 control");
static unsigned calls;
static uint32_t copies, bytes;
static const void *view;

unsigned acpi_retained_observe(const char *tag, const void **data, uint64_t *physical,
                               uint64_t *mapped_bytes)
{
    assert(!calls++ && !strcmp(tag, "FACP"));
    *data = view;
    *physical = copies ? 0x100000 : 0;
    *mapped_bytes = bytes;
    return copies;
}

static uint32_t number(void)
{
    uint32_t n;
    assert(fread(&n, sizeof(n), 1, stdin) == 1);
    return n;
}

static void *blob(uint32_t size)
{
    assert(size <= ACPI_TABLE_BYTE_LIMIT);
    void *buffer = malloc(size ? size : 1);
    assert(buffer && fread(buffer, 1, size, stdin) == size);
    return buffer;
}

int main(int argc, char **argv)
{
    bool snapshot = argc == 2 && !strcmp(argv[1], "--snapshot");
    assert(argc == 1 || snapshot);
    copies = number();
    bytes = number();
    unsigned count = number(), incomplete = number();
    assert(copies <= 2 && bytes <= 4096 && count <= ACPI_ROOT_ENTRY_LIMIT + 1 && incomplete <= 1);
    if (snapshot) assert(copies == 1 && count && !incomplete);
    void *fadt = blob(bytes);
    uint8_t saved[4096];
    memcpy(saved, fadt, bytes);
    view = copies ? fadt : NULL;
    aml_static_begin();
    for (unsigned i = 0; i < count; ++i) {
        uint32_t size = number();
        void *body = blob(size);
        aml_static_status_t state = aml_static_feed(body, size, 0x200000 + i * ACPI_TABLE_BYTE_LIMIT);
        if (snapshot) {
            printf("block=%u result=%s\n", i, aml_static_status_name(state));
            if (state != AML_STATIC_OK) incomplete = 1;
        }
        free(body);
    }
    aml_static_finish();
    assert(getchar() == EOF);
    uint8_t a = 255, b = 255;
    assert(!acpi_power_plan() && !acpi_get_s5_sleep_types(&a, &b) && !a && !b);
    acpi_power_discover(incomplete);
    const acpi_power_plan_t *p = acpi_power_plan();
    assert(p && calls == 1 && !memcmp(saved, fadt, bytes));
    if (snapshot) {
        assert(acpi_power_registers_match(view, p));
        printf("restart_preference=%s\n", p->warm_restart ? "hardware-reduced" : "classic");
    }
    bool matches = acpi_reduced_ports_match(view, p);
    assert(matches == (p->reduced && p->control == ACPI_POWER_OK));
    assert(calls == 1 && !memcmp(saved, fadt, bytes));
    acpi_power_plan_t frozen = *p;
    free(fadt);
    view = NULL;
    acpi_power_discover(!incomplete);
    assert(calls == 1 && acpi_power_plan() == p && !memcmp(&frozen, p, sizeof(frozen)));
    bool available = p->control == ACPI_POWER_OK && p->sleep == AML_STATIC_OK;
    a = b = 255;
    bool classic = acpi_get_s5_sleep_types(&a, &b);
    assert(classic == (!p->reduced && available));
    assert(a == (classic ? p->type_a : 0) && b == (classic ? p->type_b : 0));
    printf("reset=%s:%04x:%02x control=%s:%04x:%04x smi=%s:%04x:%02x i8042=%s "
           "reduced=%u:%04x:%04x memory=%016llx:%016llx s5=%s:%u:%u usable=%u\n",
           acpi_power_status_name(p->reset), p->reset_port,
           p->reset_value, acpi_power_status_name(p->control), p->pm1a, p->pm1b,
           acpi_power_status_name(p->smi), p->smi_port, p->acpi_enable,
           acpi_power_status_name(p->i8042), (unsigned)p->reduced, p->sleep_control,
           p->sleep_status, (unsigned long long)p->sleep_control_address,
           (unsigned long long)p->sleep_status_address, aml_static_status_name(p->sleep), p->type_a,
           p->type_b, (unsigned)available);
    return 0;
}
