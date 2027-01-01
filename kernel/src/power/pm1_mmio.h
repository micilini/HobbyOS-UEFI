#ifndef POWER_PM1_MMIO_H
#define POWER_PM1_MMIO_H

#include "../acpi/sleep.h"

bool power_pm1_extent(uint64_t source, unsigned word, uint64_t *address, uint64_t *bytes);
bool power_pm1_init(void);
bool power_pm1_ready(const acpi_power_plan_t *plan);
/* Called only for the admitted words, which stay pinned until power off. */
uint16_t power_pm1_read(unsigned bank);
void power_pm1_write(unsigned word, uint16_t value);

#endif
