/* Feed raw AML bodies through the boot API. Every input buffer is released
 * before publication. Only copied metadata may survive discovery. */
#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/acpi/aml_static.h"

static void unpublished(void)
{
    uint8_t a = 9, b = 9;
    assert(!aml_static_count() && !aml_static_at(0));
    assert(aml_static_s5(&a, &b) == AML_STATIC_INCOMPLETE && !a && !b);
}

static void show_device(const aml_static_device_t *dev)
{
    static const char *const kinds[] = {"mmio", "io", "irq", "isa_irq"};
    assert(dev && dev->path[0] == '\\');
    assert(dev->resource_count <= AML_STATIC_RESOURCE_LIMIT);
    assert(dev->dependency_count <= AML_STATIC_DEPENDENCY_LIMIT);
    if (dev->status != AML_STATIC_OK) {
        assert(!dev->resource_count && !dev->dependency_count);
        for (unsigned i = 0; i < AML_STATIC_RESOURCE_LIMIT; ++i)
            assert(!dev->resources[i].first && !dev->resources[i].bytes);
        for (unsigned i = 0; i < AML_STATIC_DEPENDENCY_LIMIT; ++i)
            assert(!dev->dependencies[i][0]);
    }
    printf("DEVICE|%s|%s|%" PRIu64 "|%" PRIu64 "|%s|%s|%u|%" PRIu64 "|%u|%u\n",
           dev->path, aml_static_status_name(dev->status), dev->source, dev->last_source,
           dev->hid, dev->uid, dev->has_address, dev->address,
           dev->resource_count, dev->dependency_count);
    for (unsigned i = 0; i < dev->resource_count; ++i) {
        const aml_static_resource_t *r = &dev->resources[i];
        assert(r->kind <= AML_STATIC_ISA_IRQ && r->bytes);
        printf("RESOURCE|%s|%" PRIu64 "|%" PRIu64 "\n", kinds[r->kind], r->first, r->bytes);
    }
    for (unsigned i = 0; i < dev->dependency_count; ++i)
        printf("DEP|%s\n", dev->dependencies[i]);
}

int main(void)
{
    unpublished();
    assert(aml_static_feed(NULL, 0, 1) == AML_STATIC_INCOMPLETE);
    aml_static_begin();
    unsigned tables = 0;
    uint64_t source;
    while (fread(&source, sizeof(source), 1, stdin) == 1) {
        uint32_t length;
        assert(fread(&length, sizeof(length), 1, stdin) == 1);
        assert(length <= 1024*1024 + 1 || length == UINT32_MAX);
        uint8_t *body = NULL;
        if (length && length != UINT32_MAX) {
            body = malloc(length);
            assert(body && fread(body, 1, length, stdin) == length);
        }
        aml_static_status_t status = aml_static_feed(body, length, source);
        free(body);
        printf("TABLE|%u|%s\n", ++tables, aml_static_status_name(status));
        unpublished();
    }
    assert(feof(stdin) && !ferror(stdin));
    aml_static_finish();
    unsigned count = aml_static_count();
    assert(count <= AML_STATIC_DEVICE_LIMIT && !aml_static_at(count) && !aml_static_at(UINT32_MAX));
    uint8_t a = 99, b = 99;
    aml_static_status_t sleep = aml_static_s5(&a, &b);
    if (sleep != AML_STATIC_OK) assert(!a && !b);
    assert(!strcmp(aml_static_status_name((aml_static_status_t)99), "invalid"));
    assert(aml_static_s5(NULL, &b) == AML_STATIC_INVALID);
    assert(aml_static_s5(&a, NULL) == AML_STATIC_INVALID);
    printf("S5|%s|%u|%u\n", aml_static_status_name(sleep), a, b);
    aml_static_begin();
    assert(aml_static_feed(NULL, 0, 1) == AML_STATIC_INCOMPLETE);
    aml_static_finish();
    assert(count == aml_static_count());
    for (unsigned i = 0; i < count; ++i) show_device(aml_static_at(i));
    printf("DONE|%u|%u\n", tables, count);
    return 0;
}
