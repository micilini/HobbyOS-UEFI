#ifndef HOBBYOS_BOOT_ACTIVITY_H
#define HOBBYOS_BOOT_ACTIVITY_H
#include <stdint.h>

/* Single bootstrap owner. No interrupt handler, AP or timer callback draws. */
void boot_activity_begin(void);
void boot_activity_at(uint64_t now_ms);
void boot_activity_release(uint64_t now_ms);
void boot_activity_progress(void);
#endif
