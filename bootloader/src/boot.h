#ifndef BOOT_H
#define BOOT_H

#include <efi.h>
#include <efilib.h>

#include "../../shared/protocol.h"

extern EFI_SYSTEM_TABLE *SystemTable;
extern EFI_BOOT_SERVICES *BS;

/* Local diagnostics, never part of the firmware-to-kernel ABI. */
typedef struct {
    const char *reason;
    EFI_STATUS status;
} BootFailure;

#endif
