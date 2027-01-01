#ifndef HOBBYOS_X86_RESET_H
#define HOBBYOS_X86_RESET_H

#include <stdint.h>

/* Terminal fallback on x86 only. The caller has already stopped all peers.
 * An empty IDT prevents delivery of the exception and its double fault. */
static inline __attribute__((noreturn)) void x86_terminal_reset(void)
{
    const struct {
        uint16_t limit;
        uint64_t base;
    } __attribute__((packed)) idtr = {0, 0};
    __asm__ volatile("cli; lidt %0; int3" : : "m"(idtr) : "memory");
    for (;;) __asm__ volatile("cli; hlt" ::: "memory");
}

#endif
