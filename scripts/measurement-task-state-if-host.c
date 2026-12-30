/* Exercise the actual task-state entry guard before any physical spinlock. */
#include TASK_STATE_HEADER
#include CPU_LOCAL_HEADER
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

bool irq_is_enabled(void) { return true; }
bool cpu_local_current_slot(cpu_slot_t *out) { *out=0; return true; }
void spin_lock(spinlock_t *lock) { (void)lock; abort(); }
int spin_trylock(spinlock_t *lock) { (void)lock; abort(); }
void spin_unlock(spinlock_t *lock) { (void)lock; abort(); }

int main(void)
{
    task_t task={.id=1,.lifecycle_generation=1,.state_lock_ready=1,.state_lock_lifecycle=1};
    task_handle_t handle={1,1};
    task_state_guard_t guard={0};
    assert(task_state_enter(&task,handle,false,&guard)==TASK_STATE_INVALID);
    assert(task_state_enter(&task,handle,true,&guard)==TASK_STATE_INVALID);
    puts("PASS actual task-state entry refuses enabled IRQs before blocking/try acquisition");
    return 0;
}
