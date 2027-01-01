#include "cmd_acpi.h"

#include "../../graphics/console.h"
#include "../../acpi/acpi.h"
#include "../../acpi/board.h"
#include "../../power/power.h"
#include "../../libc/string.h"

int cmd_acpi(int argc, char **argv)
{
    if (argc > 1) {
        if (argc != 2 || !argv || !argv[1] || strcmp(argv[1], "power")) {
            console_write("Usage  acpi [power]\n");
            return 1;
        }
        power_show_status();
        return 0;
    }

    console_set_color(CONSOLE_COLOR_YELLOW, CONSOLE_COLOR_HOBBYOS_BLUE);
    console_write("ACPI - Detected Tables\n");
    console_set_color(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_HOBBYOS_BLUE);

    acpi_list_tables();
    acpi_board_report(true);
#ifndef HOBBYOS_SERIAL_CONSOLE
    /* The interactive serial console already mirrors local command output. */
    acpi_list_tables_debug();
    console_write_debug("[ACPI][LIST] complete\n");
#endif
    return 0;
}
