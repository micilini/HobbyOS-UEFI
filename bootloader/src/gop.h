#ifndef GOP_H
#define GOP_H

#include "boot.h"

Framebuffer *get_framebuffer(BootInfo *boot_info);
void gop_begin_handoff(void);

#endif
