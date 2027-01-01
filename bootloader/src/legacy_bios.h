#ifndef HOBBYOS_LEGACY_BIOS_H
#define HOBBYOS_LEGACY_BIOS_H

#include <efi.h>
#include <efilib.h>

/* EFI_LEGACY_BIOS_PROTOCOL, Intel CSM 0.98. Only report its presence.
 * No firmware protocol pointer or boot service survives the handoff. */
static inline int legacy_bios_present(EFI_BOOT_SERVICES *services)
{
    EFI_GUID legacy = {0xdb9a1e3d, 0x45cb, 0x4abb,
                       {0x85, 0x3b, 0xe5, 0x38, 0x7f, 0xdb, 0x2e, 0x2d}};
    void *interface = NULL;
    return services && services->LocateProtocol &&
           uefi_call_wrapper(services->LocateProtocol, 3, &legacy, NULL, &interface) == EFI_SUCCESS &&
           interface != NULL;
}

#endif
