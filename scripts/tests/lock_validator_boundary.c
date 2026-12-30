/* Hosted architectural seams only. The graph, adapter, GS counter and ticket
 * operations are the actual product C. These timestamps are synthetic and
 * confer no performance authority. Each test process owns/restores its GS. */
#include <assert.h>
#include <stdlib.h>
#include "../../kernel/src/core/clocksource.h"
#include "../../kernel/src/smp/cpu_local.h"
#include "../../kernel/src/timer/hpet.h"

SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count = 6; /* Main, four contenders, one collection-control CPU. */
static uint64_t sample_sequence;
static bool change_collection;
static bool lockless_geometry = true;
void lock_validator_host_geometry(bool enabled) { lockless_geometry = enabled; }
uint64_t lock_validator_host_clock_reads(void) { return __atomic_load_n(&sample_sequence,__ATOMIC_RELAXED)/10; }
void lock_validator_host_change_on_read(void) { change_collection=true; }
void hpet_counter_stats_snapshot(hpet_counter_stats_t *out)
{
    *out = (hpet_counter_stats_t){.counter_width_bits=lockless_geometry?64:32,
        .read_mode=lockless_geometry?HPET_COUNTER_READ_SPLIT64_STABLE:HPET_COUNTER_READ_EXTENDED32};
}

const cpu_local_t *cpu_local_remote(cpu_slot_t slot)
{
    const cpu_local_t *area = cpu_local_self_raw();
    assert(area->slot == slot);
    return area;
}

bool cpu_local_emergency_slot(cpu_slot_t *slot)
{
    *slot = cpu_local_slot_raw();
    return true;
}

void scheduler_lock_validator_identity(uint32_t slot, uint64_t *task, uint64_t *life)
{
    *task = slot + 1u;
    *life = 1;
}

void panic_halt_secondary(void)
{
    abort();
}

clocksource_id_t clocksource_current(void) { return CLOCKSOURCE_KVM; }
uint64_t clocksource_epoch(void) { return 1; }
bool clocksource_read_local(cpu_slot_t slot, clocksource_sample_t *out)
{
    assert(lockless_geometry && "clock_nonblocking_geometry");
    if(change_collection){
        change_collection=false;
        extern void lock_validator_host_clock_event(void);
        lock_validator_host_clock_event();
    }
    *out = (clocksource_sample_t){.cpu=slot, .source=CLOCKSOURCE_KVM, .epoch=1,
        .ns=__atomic_add_fetch(&sample_sequence, 10, __ATOMIC_RELAXED)};
    return true;
}
bool hpet_read_clock_sample(hpet_clock_sample_t *out)
{
    (void)out;
    return false;
}
