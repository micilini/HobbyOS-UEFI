#ifndef ACPI_SLEEP_H
#define ACPI_SLEEP_H

#include "acpi.h"
#include "aml_static.h"

/* A live PM1a control bit. The passive plan never samples hardware. */
#define ACPI_PM1_SCI_EN (1u << 0)

typedef enum {
    ACPI_POWER_OK, ACPI_POWER_ABSENT, ACPI_POWER_TRUNCATED, ACPI_POWER_CONFLICT,
    ACPI_POWER_UNSUPPORTED, ACPI_POWER_NOT_ADVERTISED, ACPI_POWER_BAD_PORT,
    ACPI_POWER_BAD_WIDTH, ACPI_POWER_BAD_ACCESS, ACPI_POWER_BAD_ADDRESS
} acpi_power_status_t;

typedef enum {
    ACPI_RESET_PORT, ACPI_RESET_MMIO, ACPI_RESET_PCI
} acpi_reset_kind_t;

/* The first pair is PM1a/b_CNT. The second pair is PM1a/b_STS.
 * Only the low word of an event block may be acknowledged. */
enum { PM1_CONTROL_A, PM1_CONTROL_B, PM1_STATUS_A, PM1_STATUS_B, PM1_WORDS };
typedef struct {
    uint64_t address[PM1_WORDS];
    uint16_t event_port[2];
} acpi_pm1_memory_t;

static inline bool acpi_pm1_uses_memory(const acpi_pm1_memory_t *m)
{
    return m->address[0] || m->address[1] || m->address[2] || m->address[3];
}

typedef struct {
    acpi_power_status_t reset, control;
    aml_static_status_t sleep;
    uint16_t reset_port, pm1a, pm1b;
    uint8_t reset_value, type_a, type_b;
    acpi_power_status_t smi, i8042;
    uint16_t smi_port;
    uint8_t acpi_enable;
    bool reduced, warm_restart;
    /* For each reduced register, exactly one of its port and full-width
     * memory address is nonzero when the pair is valid. */
    uint16_t sleep_control, sleep_status;
    uint64_t sleep_control_address, sleep_status_address;
    acpi_reset_kind_t reset_kind;
    uint64_t reset_address;
    acpi_pm1_memory_t pm1;
} acpi_power_plan_t;

/* Discovery is passive. A non-port reset descriptor still needs a live
 * mapping or PCI inventory check before any access. Check SCI_EN
 * before using SMI_CMD. A reset at 0x64 still needs a live 8042 readiness
 * check by the sequencer, even when firmware advertises the controller. */
void acpi_power_discover(bool incomplete_aml);
const acpi_power_plan_t *acpi_power_plan(void);
const char *acpi_power_status_name(acpi_power_status_t status);
/* Compare the register plan with a fresh decode of the retained table. */
bool acpi_power_registers_match(const AcpiFadt *f, const acpi_power_plan_t *p);
/* Legacy PM1 consumers only. Reduced sleep uses the explicit plan. */
bool acpi_get_s5_sleep_types(uint8_t *out_typa, uint8_t *out_typb);
/* Recheck the two byte registers against the retained, checksum-verified FADT.
 * The caller checks AML independently before attempting a transition. */
bool acpi_reduced_ports_match(const AcpiFadt *f, const acpi_power_plan_t *p);

#endif
