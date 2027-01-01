#ifndef STARTER_H
#define STARTER_H

#include "boot.h"
#include "font.h"

__attribute__((noreturn))
void stop_before_handoff(const BootInfo *boot, const char *phase, BootFailure failure);
__attribute__((noreturn))
void start_kernel(EFI_HANDLE ImageHandle, void *entry_point, BootInfo *prepared_boot_info);

#endif
