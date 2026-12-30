#ifndef MEM_H
#define MEM_H

#include "boot.h"

void *handoff_pages(UINTN bytes);
EFI_STATUS refresh_memory_map(MemoryMap *map);
MemoryMap *get_memory_map(void);

#endif