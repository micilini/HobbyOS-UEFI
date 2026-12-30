#ifndef ACPI_H
#define ACPI_H

#include <stdint.h>
#include <stdbool.h>

#define ACPI_SIG_RSDP "RSD PTR "
#define ACPI_SIG_MADT "APIC"
#define ACPI_SIG_HPET "HPET"
#define ACPI_SIG_MCFG "MCFG"
#define ACPI_SIG_FADT "FACP"

typedef struct
{
    char signature[4];
    uint32_t length;
    uint8_t revision;
    uint8_t checksum;
    char oem_id[6];
    char oem_table_id[8];
    uint32_t oem_revision;
    uint32_t creator_id;
    uint32_t creator_revision;
} __attribute__((packed)) AcpiSdtHeader;

typedef struct
{
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t extended_checksum;
    uint8_t reserved[3];
} __attribute__((packed)) AcpiRsdp;

typedef struct
{
    uint8_t address_space_id;
    uint8_t register_bit_width;
    uint8_t register_bit_offset;
    uint8_t access_size;
    uint64_t address;
} __attribute__((packed)) AcpiGas;

typedef struct
{
    AcpiSdtHeader header;

    uint32_t firmware_ctrl;
    uint32_t dsdt;

    uint8_t reserved0;

    uint8_t preferred_pm_profile;
    uint16_t sci_int;
    uint32_t smi_cmd;
    uint8_t acpi_enable;
    uint8_t acpi_disable;
    uint8_t s4bios_req;
    uint8_t pstate_cnt;

    uint32_t pm1a_evt_blk;
    uint32_t pm1b_evt_blk;
    uint32_t pm1a_cnt_blk;
    uint32_t pm1b_cnt_blk;
    uint32_t pm2_cnt_blk;
    uint32_t pm_tmr_blk;
    uint32_t gpe0_blk;
    uint32_t gpe1_blk;

    uint8_t pm1_evt_len;
    uint8_t pm1_cnt_len;
    uint8_t pm2_cnt_len;
    uint8_t pm_tmr_len;
    uint8_t gpe0_blk_len;
    uint8_t gpe1_blk_len;
    uint8_t gpe1_base;
    uint8_t cst_cnt;

    uint16_t p_lvl2_lat;
    uint16_t p_lvl3_lat;
    uint16_t flush_size;
    uint16_t flush_stride;
    uint8_t duty_offset;
    uint8_t duty_width;
    uint8_t day_alrm;
    uint8_t mon_alrm;
    uint8_t century;

    uint16_t iapc_boot_arch;
    uint8_t reserved1;
    uint32_t flags;

    AcpiGas reset_reg;
    uint8_t reset_value;
    uint16_t arm_boot_arch;
    uint8_t fadt_minor_version;

    uint64_t x_firmware_ctrl;
    uint64_t x_dsdt;

    AcpiGas x_pm1a_evt_blk;
    AcpiGas x_pm1b_evt_blk;
    AcpiGas x_pm1a_cnt_blk;
    AcpiGas x_pm1b_cnt_blk;
    AcpiGas x_pm2_cnt_blk;
    AcpiGas x_pm_tmr_blk;
    AcpiGas x_gpe0_blk;
    AcpiGas x_gpe1_blk;
} __attribute__((packed)) AcpiFadt;

const AcpiFadt *acpi_get_fadt(void);
uint16_t acpi_get_pmbase(void);
void acpi_enable_mode(void);

void init_acpi(void *rsdp_address);
void *acpi_find_table(const char *signature);
/* No acquisition or table parsing: read only an already retained table. */
const AcpiSdtHeader *acpi_retained_table(const char *signature, uint64_t *physical);
/* Count matching retained views and return the first view's actual mapped
 * extent. Optional consumers can reject ambiguous or truncated inputs without
 * trusting the table's own length or acquiring a new mapping. */
unsigned acpi_retained_observe(const char *signature, const void **address,
                               uint64_t *physical, uint64_t *mapped_bytes);

void acpi_list_tables_debug(void);
void acpi_list_tables(void);

const AcpiSdtHeader *acpi_get_dsdt(void);

#ifdef HOBBYOS_SELFTEST
/* Copy retained root locations; discovery and ownership stay with init_acpi. */
bool acpi_observe_root(unsigned index, const void **address, uint32_t *bytes);
#endif

#endif
