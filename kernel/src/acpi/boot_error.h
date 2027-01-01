#ifndef ACPI_BOOT_ERROR_H
#define ACPI_BOOT_ERROR_H

#include <stdint.h>

/* The snapshot describes firmware's previous-boot record only. No inference
 * about this boot, no raw data, and no pointers into firmware survive. */
#define BOOT_ERROR_COPY_LIMIT 4096u

typedef enum {
    BOOT_ERROR_NOT_SCANNED,
    BOOT_ERROR_ABSENT,
    BOOT_ERROR_EMPTY,
    BOOT_ERROR_TRUNCATED,
    BOOT_ERROR_INVALID,
    BOOT_ERROR_VALID
} boot_error_status_t;

typedef enum {
    BOOT_ERROR_NONE,
    BOOT_ERROR_AMBIGUOUS,
    BOOT_ERROR_TABLE,
    BOOT_ERROR_TABLE_LENGTH,
    BOOT_ERROR_REGION_LENGTH,
    BOOT_ERROR_RESERVATION,
    BOOT_ERROR_MAPPING,
    BOOT_ERROR_RELEASE,
    BOOT_ERROR_COPY_BOUND,
    BOOT_ERROR_BLOCK,
    BOOT_ERROR_DATA_LENGTH,
    BOOT_ERROR_RAW_RANGE,
    BOOT_ERROR_ENTRY_COUNT,
    BOOT_ERROR_ENTRY,
    BOOT_ERROR_ENTRY_LENGTH
} boot_error_reason_t;

typedef struct {
    boot_error_status_t status;
    boot_error_reason_t reason;
    uint32_t tables, region_bytes, copied_bytes;
    /* Only meaningful for BOOT_ERROR_VALID. */
    uint32_t block_status, severity, entries, data_bytes, raw_bytes;
} boot_error_snapshot_t;

/* One discovery pass on the device initialization thread. Queries never
 * map memory, block, allocate or acknowledge firmware records. */
void boot_error_discover(void);
const boot_error_snapshot_t *boot_error_snapshot(void);
const char *boot_error_status_name(boot_error_status_t status);
const char *boot_error_reason_name(boot_error_reason_t reason);

#endif
