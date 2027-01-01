#ifndef AML_STATIC_H
#define AML_STATIC_H

#include <stdbool.h>
#include <stdint.h>

#define AML_STATIC_DEVICE_LIMIT 256u
#define AML_STATIC_RESOURCE_LIMIT 8u
#define AML_STATIC_DEPENDENCY_LIMIT 4u
#define AML_STATIC_PATH_BYTES 64u
#define AML_STATIC_ID_BYTES 32u

typedef enum {
    AML_STATIC_OK, AML_STATIC_ABSENT, AML_STATIC_INVALID, AML_STATIC_UNSUPPORTED,
    AML_STATIC_CONFLICT, AML_STATIC_NO_SPACE, AML_STATIC_DISABLED, AML_STATIC_INCOMPLETE
} aml_static_status_t;

typedef enum {
    /* Extended IRQ carries a GSI. A legacy IRQ still needs MADT routing. */
    AML_STATIC_MMIO, AML_STATIC_IO, AML_STATIC_IRQ, AML_STATIC_ISA_IRQ
} aml_static_kind_t;

typedef struct {
    aml_static_kind_t kind;
    uint64_t first, bytes;
} aml_static_resource_t;

typedef struct {
    char path[AML_STATIC_PATH_BYTES], hid[AML_STATIC_ID_BYTES], uid[AML_STATIC_ID_BYTES];
    uint64_t source, last_source, address;
    bool has_address;
    aml_static_status_t status;
    unsigned resource_count, dependency_count;
    aml_static_resource_t resources[AML_STATIC_RESOURCE_LIMIT];
    char dependencies[AML_STATIC_DEPENDENCY_LIMIT][AML_STATIC_PATH_BYTES];
} aml_static_device_t;

/* One boot writer, then immutable readers. Feed validated AML bodies only,
 * without the ACPI header. Source is the physical table address. */
void aml_static_begin(void);
aml_static_status_t aml_static_feed(const uint8_t *body, uint32_t bytes, uint64_t source);
void aml_static_finish(void);
unsigned aml_static_count(void);
const aml_static_device_t *aml_static_at(unsigned index);
aml_static_status_t aml_static_s5(uint8_t *a, uint8_t *b);
const char *aml_static_status_name(aml_static_status_t status);

#endif
