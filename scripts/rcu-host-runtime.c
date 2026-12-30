/* Inherited scheduler fixtures supply IRQ flags, GS and preemption.
 * This adapter delivers ticks after peer threads have relinquished their
 * slots and invokes bounded service passes after the reaper has returned.
 * No generation, ACK, pin, queue or callback decision is simulated here. */
#include <stdlib.h>
#include "rcu-host-runtime.h"
#include "../kernel/src/smp/cpu_local.h"
#include "../kernel/src/core/idt.h"

static unsigned participants;
static _Thread_local unsigned tick_slot=CPU_SLOT_INVALID;

bool rcu_host_boot(unsigned count)
{
    uint32_t apics[HOBBYOS_MAX_CPUS];
    if (count>HOBBYOS_MAX_CPUS) abort();
    for (unsigned i=0;i<count;i++) apics[i]=i+512;
    participants=count;
    return rcu_start(apics,count);
}

bool rcu_local_identity(uint32_t *slot,uint32_t *apic,bool *irq)
{
    if (irq_is_enabled()) abort();
    if (tick_slot!=CPU_SLOT_INVALID) *slot=tick_slot;
    else if (!cpu_local_current_slot(slot)) return false;
    *apic=*slot+512;
    *irq=tick_slot!=CPU_SLOT_INVALID;
    return true;
}

uint64_t rcu_time(void) { return 1; }
void rcu_notify(void) {}
void rcu_warn(uint64_t epoch,uint64_t age,const smp_mask_t *mask)
{ (void)epoch; (void)age; (void)mask; abort(); }

void rcu_host_except(unsigned occupied)
{
    irq_flags_t flags=irq_save();
    for (tick_slot=0;tick_slot<participants;tick_slot++)
        if (tick_slot!=occupied) rcu_quiescent();
    tick_slot=CPU_SLOT_INVALID;
    irq_restore(flags);
}

void rcu_host_drain(void)
{
    for (unsigned pass=0;pass<32;pass++) {
        if (rcu_dispatch()==RCU_PARK) return;
        rcu_host_except(CPU_SLOT_INVALID);
    }
    abort();
}
