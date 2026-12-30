#ifndef HOBBYOS_TIMER_TEST_H
#define HOBBYOS_TIMER_TEST_H
#ifdef HOBBYOS_SELFTEST
#include "timers.h"

/* All records have permanent storage. No pointer to a task crosses a tick. */
typedef struct timer_observation {
    task_handle_t task;
    timer_handle_t handle;
    uint64_t wait, assigned, deadline, armed_ms, dispatched_ms, cell, resumed_ms;
    uint64_t acquires, releases, publications;
    uint32_t arm, arm_apic, owner, dispatch, dispatch_apic, target, enqueue;
    uint32_t resume, resume_apic, refs, result, reason, status, pins;
    uint32_t armed, released;
} timer_observation_t;

typedef struct {
    uint32_t waiting, held, linked, unlocked;
    uint64_t begin, published, end;
} timer_lock_trial_t;

task_wait_result_t timers_test_sleep(uint64_t delay, timer_observation_t *receipt);
bool timers_test_remote_arm(task_handle_t task, uint64_t wait, uint64_t delay,
                            timer_observation_t *receipt);
bool timers_test_pause_bsp(uint64_t until);
bool timers_test_hold_local(timer_lock_trial_t *trial);
int timer_bases_test_run(void);
#endif
#endif
