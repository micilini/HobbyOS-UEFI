#ifndef POWER_H
#define POWER_H
#include "../../../shared/protocol.h"

void power_init(const BootInfo *boot);
void power_show_status(void);

void power_shutdown(void);
void power_restart(void);

#endif
