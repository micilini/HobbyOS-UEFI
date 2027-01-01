#ifndef ACPI_BOARD_H
#define ACPI_BOARD_H

#include <stdbool.h>

/* Only the device initialization worker may discover platform reservations.
 * Queries after PCI publication cannot execute AML or acquire a resource. */
void acpi_board_discover(void);
void acpi_board_report(bool command);

#endif
