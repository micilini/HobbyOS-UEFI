#ifndef HOBBYOS_EFI_RESET_H
#define HOBBYOS_EFI_RESET_H
#include <stdbool.h>
#include <stdint.h>

/* UEFI EFI_RESET_TYPE values supported by the x64 terminal call. */
typedef enum {
    EFI_RESET_COLD = 0,
    EFI_RESET_WARM = 1,
    EFI_RESET_SHUTDOWN = 2
} efi_reset_kind_t;

typedef struct {
    unsigned regions, requested, code, data, device, other;
    unsigned read_protected, read_only, execute_protected;
    unsigned leaves_4k, leaves_2m;
} efi_reset_summary_t;

/* BSP, after the direct map becomes authoritative. Both addresses are
 * physical. No UEFI boot services survive this boundary. */
const char *efi_reset_init(uint64_t table, uint64_t attributes);
efi_reset_summary_t efi_reset_summary(void);
bool efi_reset_ready(void);
void efi_reset_invoke(efi_reset_kind_t kind);
#endif
