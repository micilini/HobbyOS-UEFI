#ifndef HOBBYOS_CPU_LOCAL_H
#define HOBBYOS_CPU_LOCAL_H

#include "smp_topology.h"
#include <stddef.h>

#define CPU_LOCAL_GS_BASE_MSR UINT32_C(0xc0000101)
#define CPU_LOCAL_KERNEL_GS_BASE_MSR UINT32_C(0xc0000102)
#define CPU_LOCAL_ALIGNMENT 128u

struct scheduler_cpu_state;
struct cpu_timer_state;
struct cpu_allocator_state;

typedef struct cpu_local {
    struct cpu_local *self;
    cpu_slot_t slot;
    uint32_t apic_id;
    uint32_t preempt_count;
    uint32_t bound;
    uint32_t preempt_active;
    uint32_t need_resched;
    uint32_t restore_check;
    uint32_t cache_line_bytes;
    struct scheduler_cpu_state *scheduler;
    struct cpu_timer_state *timers;
    struct cpu_allocator_state *allocator;
    uint64_t root;
    uint64_t gdtr;
    uint64_t base_readback;
    uint64_t first_switch_sequence;
    uint32_t exception_depth;
} __attribute__((aligned(CPU_LOCAL_ALIGNMENT))) cpu_local_t;

/* Inline assembly uses offsetof operands from this definition, never a second
 * numeric layout. Remote access is read-only after boot preparation. */
_Static_assert(offsetof(cpu_local_t, self) == 0, "GS self must start the area");
_Static_assert(offsetof(cpu_local_t, preempt_count) % sizeof(uint32_t) == 0,
               "local counter alignment");
_Static_assert(_Alignof(cpu_local_t) == CPU_LOCAL_ALIGNMENT, "local alignment");
_Static_assert(sizeof(cpu_local_t) == CPU_LOCAL_ALIGNMENT, "local stride");

/* These raw primitives require a completed local binding. A single identity
 * read describes only that instant. A pointer or multiple accesses require an
 * explicit non-preemptible scope, IF=0, or a non-switching boot/IRQ context.
 * Never retain the pointer after the final enable or IRQ restoration. */
static inline cpu_local_t *cpu_local_self_raw(void)
{
    cpu_local_t *value;
    __asm__ volatile("movq %%gs:%c1, %0" : "=r"(value)
                     : "i"(offsetof(cpu_local_t, self)) : "memory");
    return value;
}

static inline cpu_slot_t cpu_local_slot_raw(void)
{
    cpu_slot_t value;
    __asm__ volatile("movl %%gs:%c1, %0" : "=r"(value)
                     : "i"(offsetof(cpu_local_t, slot)) : "memory");
    return value;
}

static inline uint32_t cpu_local_apic_raw(void)
{
    uint32_t value;
    __asm__ volatile("movl %%gs:%c1, %0" : "=r"(value)
                     : "i"(offsetof(cpu_local_t, apic_id)) : "memory");
    return value;
}

/* The all-bound publication eliminates boot validation from the runtime path.
 * It is published only after checking every discovered CPU, not after BSP bind.
 * It does not enable preemption on any CPU. There is no CPU hotplug. */
bool cpu_local_prepare(void);
bool cpu_local_prepare_timers(cpu_slot_t slot, struct cpu_timer_state *base);
bool cpu_local_bind(cpu_slot_t slot);
bool cpu_local_publish_runtime(void);
bool cpu_local_runtime_ready(void);
bool cpu_local_access_ready(void);
bool cpu_local_current_slot(cpu_slot_t *slot);
cpu_local_t *cpu_local_current(void);

/* Independent boot/emergency/diagnostic oracles. None dereferences GS. */
bool cpu_local_emergency_slot(cpu_slot_t *slot);
bool cpu_local_validate_current(cpu_slot_t *slot, uint64_t *base);
bool cpu_local_gdt_reload_allowed(void);
static inline bool cpu_local_msr_write_allowed(uint32_t msr)
{
    return msr != CPU_LOCAL_GS_BASE_MSR && msr != CPU_LOCAL_KERNEL_GS_BASE_MSR;
}
const cpu_local_t *cpu_local_remote(cpu_slot_t slot);
/* Exception entry resolves storage independently of GS, including corrupt-base
 * faults. Recoverable exceptions must pair exit before iret. */
void cpu_local_exception_enter(void);
void cpu_local_exception_exit(void);

#endif
