#include "cmd_power.h"
#include "../../power/power.h"

int cmd_shutdown(int argc, char **argv)
{
    (void)argv;
    if (argc == 1) power_shutdown();
    return 1;
}

int cmd_restart(int argc, char **argv)
{
    (void)argv;
    if (argc == 1) power_restart();
    return 1;
}
