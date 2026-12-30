#ifndef HOBBYOS_IRQ_LATENCY_SIBLING_H
#define HOBBYOS_IRQ_LATENCY_SIBLING_H

#include <stdbool.h>
#include <stdint.h>

/* Serial calibration only. A publication describes one software interval
 * around a counter sample. An interrupt may execute within that interval. */
enum { IRQ_SIBLING_ENDPOINT = 1, IRQ_SIBLING_POLL = 2 };
typedef struct {
    uint64_t tag, switches;
    uint32_t cpu;
} irq_sibling_ticket_t;

void irq_sibling_prepare(void);
irq_sibling_ticket_t irq_sibling_open(unsigned kind);
void irq_sibling_close(irq_sibling_ticket_t ticket);
uint64_t irq_sibling_read(uint32_t cpu);
bool irq_sibling_report(unsigned role);

#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
/* The caller pins CPU identity and keeps IF enabled through release. The
 * reservation excludes only the peer's diagnostic calibration accesses. */
typedef struct {
    uint64_t tag, switches, series;
    uint32_t cpu, peer;
} irq_sibling_reservation_t;
bool irq_sibling_reserve(irq_sibling_reservation_t *reservation);
bool irq_sibling_release(irq_sibling_reservation_t reservation);
#endif

#endif
