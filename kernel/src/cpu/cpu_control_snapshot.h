#ifndef CPU_CONTROL_SNAPSHOT_H
#define CPU_CONTROL_SNAPSHOT_H
#include "../memory/page_table_decode.h"
#include "../smp/smp_topology.h"
#include "../smp/cpu_mask.h"

typedef struct {
    pt_controls_t paging;
    uint32_t slot, apic_id, cpuid1_edx, extended_edx, address_eax;
    bool identity_valid, is_bsp;
#ifdef HOBBYOS_SELFTEST
    uint64_t gs_base, local_self, local_first_switch;
    uint32_t local_slot, local_apic, local_count, local_active;
    bool local_valid;
#endif
} cpu_control_sample_t;

void cpu_control_read_local(cpu_control_sample_t *out);

#ifdef HOBBYOS_SELFTEST
typedef struct {
    uint64_t generation;
    union { smp_mask_t targets; uint32_t target_mask; };
    union { smp_mask_t completions; uint32_t complete_mask; };
    union { smp_mask_t errors; uint32_t error_mask; };
    uint32_t apic_ids[HOBBYOS_MAX_CPUS];
    cpu_control_sample_t cpus[HOBBYOS_MAX_CPUS];
    const char *reason;
    bool complete, x2apic;
} cpu_control_capture_t;

/* Storage remains owned until release; a timeout quarantines it for this boot. */
const cpu_control_capture_t *cpu_control_snapshot(void);
void cpu_control_snapshot_release(void);
void cpu_control_snapshot_irq(void);
#endif
#endif
