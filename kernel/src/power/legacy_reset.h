#ifndef HOBBYOS_LEGACY_RESET_H
#define HOBBYOS_LEGACY_RESET_H

#include <stdbool.h>
#include "../../../shared/protocol.h"

/* Optional, on the BSP before closing boot-time firmware mappings. */
void power_legacy_reset_init(const BootInfo *boot);
bool power_legacy_reset_ready(void);
/* Only a committed restart on the BSP can transfer control. A return
 * means the final checks failed before changing the CPU or firmware. */
void power_legacy_reset(void);

#endif
