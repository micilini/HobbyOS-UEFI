/* Exercise the scheduler side of allocation attribution. CPU binding,
 * interrupt journals and the heap account lookup are controlled boundaries. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/src/smp/cpu_local.h"

static cpu_local_t here;
static bool bound, irq_enabled, journal_ready;
static uint32_t depth, epilogue;
static unsigned lookups;

static cpu_local_t *bound_local(void)
{
    assert(bound && !irq_enabled);
    return &here;
}

#define cpu_local_self_raw bound_local
#define HEAP_OWNER_HOST 1
#include "../kernel/src/core/scheduler.c"

bool cpu_local_runtime_ready(void) { return bound; }
bool irq_is_enabled(void) { return irq_enabled; }
bool interrupt_context_snapshot(cpu_slot_t slot, interrupt_cpu_snapshot_t *context)
{
    assert(!irq_enabled && slot == here.slot);
    *context = (interrupt_cpu_snapshot_t){.depth = depth, .preempt_epilogue = epilogue};
    return journal_ready;
}

uint16_t heap_owner_token(uint64_t id, uint64_t generation)
{
    assert(id == UINT64_MAX && generation == UINT64_C(0x100000005));
    ++lookups;
    return 2592;
}

int main(void)
{
    scheduler_cpu_state_t *cpu = &g_scheduler_cpus[1];
    task_t task = {.id = UINT64_MAX, .lifecycle_generation = UINT64_C(0x100000005),
                   .stack_owner = {.slot = STACK_CPU_SLOTS, .generation = 8},
                   .flags = TASK_FLAG_SYSTEM};
    cpu->current = &task;
    cpu->initialized = 1;
    here.scheduler = cpu;
    here.slot = 1;
    journal_ready = true;
    assert(!scheduler_heap_owner_pinned(1));
    bound = true;
    assert(!scheduler_heap_owner_pinned(1));
    g_scheduler_boot_state = SCHEDULER_BOOT_STARTED;
    assert(!scheduler_heap_owner_pinned(UINT32_MAX));
    assert(!scheduler_heap_owner_pinned(0));

#define EXCLUDE(field, value) do { \
    __auto_type saved = field; \
    field = value; \
    assert(!scheduler_heap_owner_pinned(1)); \
    field = saved; \
} while (0)
    EXCLUDE(irq_enabled, true);
    EXCLUDE(bound, false);
    EXCLUDE(here.scheduler, NULL);
    EXCLUDE(here.exception_depth, 1);
    EXCLUDE(cpu->initialized, 0);
    EXCLUDE(cpu->handoff.active, 1);
    EXCLUDE(journal_ready, false);
    EXCLUDE(depth, 2);
    EXCLUDE(epilogue, 1);
    EXCLUDE(cpu->current, NULL);
    EXCLUDE(task.flags, TASK_FLAG_IDLE);
    EXCLUDE(task.id, 0);
    EXCLUDE(task.lifecycle_generation, 0);
    EXCLUDE(task.stack_owner.generation, 0);
    EXCLUDE(task.stack_owner.slot, STACK_CPU_SLOTS - 1);
    EXCLUDE(task.stack_owner.slot, STACK_REGION_SLOTS);
#undef EXCLUDE

    assert(!lookups);
    assert(scheduler_heap_owner_pinned(1) == 2592);
    task.stack_owner.slot = STACK_REGION_SLOTS - 1;
    assert(scheduler_heap_owner_pinned(1) == 2592);
    assert(lookups == 2);

    assert(!scheduler_pending_release_bytes());
    g_reaper_stats.current_zombies = 11;
    g_reaper_stats.free_inflight = 4;
    scheduler_publish_pending_release();
    assert(scheduler_pending_release_bytes() == 15 * (STACK_SIZE + sizeof(task_t)));
    puts("SCHEDULER_HEAP_OWNER PASS exclusions=20 task_slots=2 pending=15");
}
