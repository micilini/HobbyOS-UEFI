#ifndef POWER_SEQUENCE_H
#define POWER_SEQUENCE_H

#include <stdbool.h>
#include <stdint.h>
#include "../acpi/sleep.h"
#include "efi_reset.h"

typedef enum {
    POWER_RESTART,
    POWER_SHUTDOWN
} power_request_t;

typedef enum {
    POWER_ACPI_RESET,
    POWER_ACPI_S5,
    POWER_I8042,
    POWER_UEFI_RESET,
    POWER_UEFI_SHUTDOWN,
    POWER_ACPI_REDUCED,
    POWER_UEFI_WARM,
    POWER_RESET_MMIO,
    POWER_RESET_PCI,
    POWER_CPU_RESET,
    POWER_CHIPSET_RESET,
    POWER_SLEEP_MMIO,
    POWER_LEGACY_RESET,
    POWER_NO_METHOD
} power_method_t;

typedef enum {
    POWER_BUSY, POWER_NO_PLAN, POWER_NO_RESET, POWER_NO_S5, POWER_BAD_CONTROL,
    POWER_NO_MODE, POWER_MODE_TIMEOUT, POWER_KEYBOARD_BUSY, POWER_NO_CPUS,
    POWER_DEVICE_BUSY, POWER_QUEUE_BUSY, POWER_CPUS_BUSY, POWER_RESTORE_FAILED,
    POWER_NO_EFFECT, POWER_INPUT_CHANGED, POWER_PLATFORM_PREFERENCE,
    POWER_TARGET_UNAVAILABLE
} power_reason_t;

typedef enum {
    POWER_PLAN, POWER_MODE, POWER_DRAINED, POWER_PARKED, POWER_EXECUTE,
    POWER_FALLBACK, POWER_REFUSE, POWER_EMERGENCY
} power_event_t;

typedef struct {
    power_request_t request;
    power_method_t method;
    power_event_t event;
    power_reason_t reason;
    uint16_t port;
    uint32_t polls, online, parked;
} power_record_t;

typedef struct {
    uint8_t (*read8)(uint16_t);
    uint16_t (*read16)(uint16_t);
    void (*write8)(uint16_t, uint8_t);
    void (*write16)(uint16_t, uint16_t);
    bool (*ready)(uint32_t *online);
    bool (*stop_devices)(void);
    bool (*drain_work)(void);
    bool (*restore)(void);
    bool (*park)(uint32_t *online, uint32_t *parked);
    void (*report)(const power_record_t *);
    void (*await_effect)(uint32_t polls);
    void (*halt)(void);
    /* Optional pair. Probe once while normal services are available. The
     * terminal callback runs with peers parked and must not return. */
    bool (*firmware_ready)(void);
    void (*firmware_reset)(efi_reset_kind_t kind);
    /* Acknowledge only WAK_STS in validated PM1 event blocks. */
    void (*clear_wake)(void);
    bool prefer_firmware, prefer_keyboard, require_cold_reset;
    /* Non-port reset registers must pass both checks. The second callback
     * cannot acquire locks or create a mapping after parking peers. */
    bool (*register_ready)(const acpi_power_plan_t *);
    bool (*register_write)(const acpi_power_plan_t *);
    bool (*revalidate)(power_request_t);
    bool prefer_acpi;
    bool (*pulse_delay)(void);
    void (*reset_cpu)(void);
    bool prefer_cf9;
    bool (*sleep_ready)(uint64_t control, uint64_t status);
    bool (*sleep_write)(uint64_t control, uint64_t status, uint8_t request);
    bool prefer_legacy;
    bool (*legacy_ready)(void);
    void (*legacy_reset)(void);
    bool (*sleep_retry_delay)(void);
    bool (*pm1_ready)(const acpi_power_plan_t *);
    uint16_t (*pm1_read)(unsigned bank);
    void (*pm1_write)(unsigned word, uint16_t value);
    /* Optional spacing between busy 8042 input-buffer samples. */
    bool (*keyboard_delay)(void);
} power_operations_t;

/* Shared by the read-only capability display and the live selector. */
static inline bool power_cf9_advertised(const acpi_power_plan_t *p)
{
    return p && p->reset == ACPI_POWER_OK && p->reset_kind == ACPI_RESET_PORT &&
           !p->reset_address && p->reset_port == 0xcf9u &&
           (p->reset_value == 6 || p->reset_value == 14);
}

/* The emergency path has no model-specific pulse sequence. Send only
 * the published ACPI byte, including the Q35 full-reset encoding. */
static inline uint8_t power_emergency_cf9(const acpi_power_plan_t *p)
{
    if (!p || p->reset != ACPI_POWER_OK || p->reset_kind != ACPI_RESET_PORT ||
        p->reset_address || p->reset_port != 0xcf9u) return 0;
    return p->reset_value == 15 || power_cf9_advertised(p) ? p->reset_value : 0;
}

/* The panic path also needs a bounded, scheduler-free check before 8042 I/O. */
bool power_keyboard_reset_ready(const acpi_power_plan_t *plan, uint8_t (*read8)(uint16_t));

/* A request may return to its caller only before committing all peers.
 * The terminal halt callback does not return on hardware. */
void power_transition(power_request_t request, const acpi_power_plan_t *plan,
                      const power_operations_t *ops);
#endif
