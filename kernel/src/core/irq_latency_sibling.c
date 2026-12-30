#include "irq_latency_sibling.h"
#include "irq_latency.h"
#include "preempt.h"
#include "idt.h"
#include "../smp/cpu_topology.h"
#include "../smp/smp_topology.h"
#include "../memory/guard_probe.h"

#if !HOBBYOS_IRQ_SMT_DIAGNOSTIC || !HOBBYOS_SERIAL_PROOF_DIAGNOSTIC || !HOBBYOS_IRQ_ENTRY_DIAGNOSTIC
#error "SMT observations require the serial entry diagnostic"
#endif

/* Pinned calibration workers write their CPU's endpoints and polls. In the
 * guarded diagnostic the reciprocal peer may reserve tag state 3 and update
 * reservations. No IRQ or ordinary clock user accesses these slots. */
typedef struct {
    uint64_t tag, endpoints, polls;
#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
    uint64_t reservations;
#endif
    uint32_t sibling, apic, source, smt_shift, package_shift, core, package, thread;
} __attribute__((aligned(64))) sibling_slot_t;

static sibling_slot_t g_slots[HOBBYOS_MAX_CPUS];
static uint32_t g_count, g_generation, g_invalid;

#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
static uint64_t g_series;
enum { SIBLING_RESERVED = 3, SIBLING_WAIT_LIMIT = 1000000 };

static void wait_step(unsigned kind)
{
#if __STDC_HOSTED__ && defined(IRQ_SIBLING_HOSTED_WAIT)
    IRQ_SIBLING_HOSTED_WAIT(kind);
#else
    (void)kind;
#endif
    __asm__ volatile("pause" ::: "memory");
}
#endif

static void invalidate(void)
{
    __atomic_store_n(&g_invalid, 1, __ATOMIC_RELEASE);
}

static bool prepare_slot(uint32_t i, const cpu_topology_summary_t *summary)
{
    cpu_topology_cpu_t cpu;
    if (cpu_topology_cpu(i, &cpu) != CPU_TOPOLOGY_OK ||
        cpu.generation != summary->generation || cpu.slot != i ||
        !smp_has(&summary->online, i) || cpu.apic_id != g_cpus[i].apic_id)
        return false;
    smp_mask_t *siblings = &cpu.domains[CPU_TOPOLOGY_SMT];
    if (!smp_within(siblings, summary->cpus) || !smp_has(siblings, i)) return false;
    smp_remove(siblings, i);
    uint32_t other = smp_first(siblings);
    if (other != UINT32_MAX && smp_next(siblings, other + 1) != UINT32_MAX) return false;
    g_slots[i] = (sibling_slot_t){
        .sibling = other, .apic = cpu.apic_id, .source = cpu.source,
        .smt_shift = cpu.smt_shift, .package_shift = cpu.package_shift,
        .core = cpu.core_key, .package = cpu.package_key, .thread = cpu.thread_id
    };
    return true;
}

/* Both calls are made by the series owner, before creation of any worker.
 * The previous series is joined and exported before its slots are reused. */
void irq_sibling_prepare(void)
{
    cpu_topology_summary_t summary;
    g_count = g_generation = 0;
    invalidate();
#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
    if (g_series == UINT64_MAX) return;
    ++g_series;
#endif
    if (cpu_topology_summary(&summary) != CPU_TOPOLOGY_OK ||
        summary.schema != CPU_TOPOLOGY_SCHEMA || !summary.generation ||
        !g_cpu_count || summary.cpus != g_cpu_count ||
        !smp_within(&summary.online, summary.cpus)) return;
    for (uint32_t i = 0; i < summary.cpus; ++i)
        if (!prepare_slot(i, &summary)) return;
    for (uint32_t i = 0; i < summary.cpus; ++i) {
        const sibling_slot_t *a = &g_slots[i];
        if (a->sibling == UINT32_MAX) continue;
        const sibling_slot_t *b = &g_slots[a->sibling];
        if (b->sibling != i || b->apic == a->apic || b->thread == a->thread ||
            b->package != a->package || b->core != a->core) return;
    }
    g_generation = summary.generation;
    g_count = summary.cpus;
    __atomic_store_n(&g_invalid, 0, __ATOMIC_RELEASE);
}

/* The two low bits describe a single in-flight interval. A finished
 * publication advances to the next multiple of four. Never reuse a tag. */
irq_sibling_ticket_t irq_sibling_open(unsigned kind)
{
    irq_sibling_ticket_t ticket = {.cpu = UINT32_MAX};
    uint32_t cpu;
    preempt_disable();
    if ((kind == IRQ_SIBLING_ENDPOINT || kind == IRQ_SIBLING_POLL) &&
        irq_latency_identity_sample(&cpu, &ticket.switches) && cpu < g_count) {
        uint64_t *tag = &g_slots[cpu].tag;
        uint64_t prev = __atomic_load_n(tag, __ATOMIC_ACQUIRE);
#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
        if (!irq_is_enabled()) { invalidate(); return ticket; }
        /* Only a remote reservation can legitimately delay this CPU's writer.
         * An endpoint/poll already open on this CPU is a nesting violation. */
        for (unsigned attempt = 0; attempt < SIBLING_WAIT_LIMIT; ++attempt) {
            if ((prev & 3) == SIBLING_RESERVED) {
                wait_step(kind);
                prev = __atomic_load_n(tag, __ATOMIC_ACQUIRE);
                continue;
            }
#endif
        if (!(prev & 3) && prev <= UINT64_MAX - 4 &&
            __atomic_compare_exchange_n(tag, &prev, prev + kind, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            ticket.cpu = cpu;
            ticket.tag = prev + kind;
            return ticket;
        }
#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
            if ((prev & 3) != SIBLING_RESERVED) break;
        }
#endif
    }
    invalidate();
    return ticket;
}

void irq_sibling_close(irq_sibling_ticket_t ticket)
{
    uint32_t cpu;
    uint64_t switches;
    unsigned kind = (unsigned)(ticket.tag & 3);
    if (ticket.cpu < g_count && (kind == IRQ_SIBLING_ENDPOINT || kind == IRQ_SIBLING_POLL) &&
        ticket.tag <= UINT64_MAX - 4 && irq_latency_identity_sample(&cpu, &switches) &&
        cpu == ticket.cpu && switches == ticket.switches) {
        sibling_slot_t *s = &g_slots[cpu];
        uint64_t next = ticket.tag - kind + 4;
        if (__atomic_compare_exchange_n(&s->tag, &ticket.tag, next, false,
                                        __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            if (kind == IRQ_SIBLING_ENDPOINT) ++s->endpoints;
            else ++s->polls;
        } else invalidate();
    } else invalidate();
    preempt_enable();
}

uint64_t irq_sibling_read(uint32_t cpu)
{
    if (cpu >= g_count) return UINT64_MAX;
    uint32_t peer = g_slots[cpu].sibling;
    return peer < g_count ? __atomic_load_n(&g_slots[peer].tag, __ATOMIC_ACQUIRE) : UINT64_MAX;
}

#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
bool irq_sibling_reserve(irq_sibling_reservation_t *reservation)
{
    if (!reservation) { invalidate(); return false; }
    *reservation = (irq_sibling_reservation_t){.cpu = UINT32_MAX, .peer = UINT32_MAX};
    uint32_t cpu;
    uint64_t switches;
    if (!irq_is_enabled() || __atomic_load_n(&g_invalid, __ATOMIC_ACQUIRE) ||
        !irq_latency_identity_sample(&cpu, &switches) || cpu >= g_count) {
        invalidate(); return false;
    }
    uint32_t peer = g_slots[cpu].sibling;
    if (peer == UINT32_MAX) {
        *reservation = (irq_sibling_reservation_t){.cpu = cpu, .peer = peer,
                                                   .switches = switches, .series = g_series};
        return true;
    }
    if (peer >= g_count || peer == cpu || g_slots[peer].sibling != cpu) {
        invalidate(); return false;
    }
    for (unsigned attempt = 0; attempt < SIBLING_WAIT_LIMIT; ++attempt) {
        uint64_t prev = __atomic_load_n(&g_slots[peer].tag, __ATOMIC_ACQUIRE);
        if (prev > UINT64_MAX - 4 || (prev & 3) == SIBLING_RESERVED) break;
        if (!(prev & 3) && __atomic_compare_exchange_n(&g_slots[peer].tag, &prev,
                prev + SIBLING_RESERVED, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            *reservation = (irq_sibling_reservation_t){.tag = prev + SIBLING_RESERVED,
                .cpu = cpu, .peer = peer, .switches = switches, .series = g_series};
            return true;
        }
        wait_step(SIBLING_RESERVED);
    }
    invalidate(); return false;
}

bool irq_sibling_release(irq_sibling_reservation_t reservation)
{
    uint32_t cpu;
    uint64_t switches;
    bool valid = irq_is_enabled() && reservation.series == g_series &&
        irq_latency_identity_sample(&cpu, &switches) && cpu == reservation.cpu &&
        switches == reservation.switches && cpu < g_count &&
        g_slots[cpu].sibling == reservation.peer;
    if (valid && reservation.peer == UINT32_MAX) return true;
    if (valid && reservation.peer < g_count && reservation.peer != cpu &&
        g_slots[reservation.peer].sibling == cpu &&
        (reservation.tag & 3) == SIBLING_RESERVED && reservation.tag < UINT64_MAX) {
        sibling_slot_t *s = &g_slots[reservation.peer];
        uint64_t next = reservation.tag + 1;
        if (__atomic_compare_exchange_n(&s->tag, &reservation.tag, next, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            ++s->reservations;
            return true;
        }
    }
    invalidate(); return false;
}
#endif

bool irq_sibling_report(unsigned role)
{
    bool ok = true;
    for (uint32_t i = 0; i < g_count; ++i) {
        const sibling_slot_t *s = &g_slots[i];
        uint64_t tag = __atomic_load_n(&s->tag, __ATOMIC_ACQUIRE);
        ok &= stack_test_emit_checked("[IRQ_LATENCY][SIBLING] role=%u cpu=%u generation=%u source=%u apic=%u smt_shift=%u package_shift=%u core=%u package=%u thread=%u peer=%u endpoints=%llu polls=%llu tag=%llu invalid=%u\n",
            role, i, g_generation, s->source, s->apic, s->smt_shift, s->package_shift,
            s->core, s->package, s->thread, s->sibling, (unsigned long long)s->endpoints,
            (unsigned long long)s->polls, (unsigned long long)tag,
            __atomic_load_n(&g_invalid, __ATOMIC_ACQUIRE));
#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
        ok &= stack_test_emit_checked("[IRQ_LATENCY][SIBLING_GUARD] role=%u cpu=%u series=%llu reservations=%llu limit=%u\n",
            role, i, (unsigned long long)g_series, (unsigned long long)s->reservations,
            SIBLING_WAIT_LIMIT);
#endif
    }
#if defined(HOBBYOS_IRQ_SMT_GUARD) && HOBBYOS_IRQ_SMT_GUARD
    return ok && !__atomic_load_n(&g_invalid, __ATOMIC_ACQUIRE);
#else
    return ok;
#endif
}
