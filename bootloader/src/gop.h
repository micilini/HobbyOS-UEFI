#ifndef GOP_H
#define GOP_H

#include "boot.h"

Framebuffer *get_framebuffer(BootInfo *boot_info);
BootFailure gop_failure(void);
void gop_begin_handoff(void);

static inline BOOLEAN valid_framebuffer(const Framebuffer *fb)
{
    UINTN start = (UINTN)fb->BaseAddress;
    const UINTN limit = UINT64_C(1) << 47;
    return fb->Width && fb->Height && fb->Width <= fb->PixelsPerScanLine &&
           (UINT64)fb->PixelsPerScanLine * fb->Height <= fb->BufferSize / 4 &&
           start >= EFI_PAGE_SIZE && start < limit && fb->BufferSize <= limit - start;
}

#endif
