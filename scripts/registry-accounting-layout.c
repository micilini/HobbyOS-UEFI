/* Compile the actual private definitions. Unused kernel functions are discarded;
 * this program only prints sizes/offsets and never executes a privileged path. */
#include <stddef.h>
#include <stdio.h>
#include "../kernel/src/core/scheduler.c"
#define FIELD(type,name) printf("\"" #name "\":[%zu,%zu],", offsetof(type,name), sizeof(((type *)0)->name))
int main(void)
{
    printf("{\"schema\":1,\"maximum_cpus\":%u,\"registry_class\":%u,\"scheduler_class\":%u,\"cpu\":{",
        HOBBYOS_MAX_CPUS,LOCK_CLASS_TASK_REGISTRY,LOCK_CLASS_SCHEDULER);
    FIELD(scheduler_cpu_state_t,slot);FIELD(scheduler_cpu_state_t,apic_id);
    FIELD(scheduler_cpu_state_t,current);FIELD(scheduler_cpu_state_t,idle);
    FIELD(scheduler_cpu_state_t,accounting);FIELD(scheduler_cpu_state_t,handoff);
    printf("\"size\":%zu},\"accounting\":{",sizeof(scheduler_cpu_state_t));
    FIELD(scheduler_accounting_t,buffers);FIELD(scheduler_accounting_t,front);
    FIELD(scheduler_accounting_t,reader_index);FIELD(scheduler_accounting_t,ready);
    FIELD(scheduler_accounting_t,first_error);
    printf("\"size\":%zu},\"sample\":{",sizeof(scheduler_accounting_t));
    FIELD(scheduler_accounting_sample_t,generation);FIELD(scheduler_accounting_sample_t,task_id);
    FIELD(scheduler_accounting_sample_t,lifecycle);FIELD(scheduler_accounting_sample_t,slot);
    FIELD(scheduler_accounting_sample_t,active);FIELD(scheduler_accounting_sample_t,start_ns);
    FIELD(scheduler_accounting_sample_t,end_ns);FIELD(scheduler_accounting_sample_t,last_ns);
    FIELD(scheduler_accounting_sample_t,task_base_ns);FIELD(scheduler_accounting_sample_t,task_total_ns);
    FIELD(scheduler_accounting_sample_t,cpu_base_ns);FIELD(scheduler_accounting_sample_t,cpu_total_ns);
    FIELD(scheduler_accounting_sample_t,events);FIELD(scheduler_accounting_sample_t,clock_regressions);
    FIELD(scheduler_accounting_sample_t,overflows);FIELD(scheduler_accounting_sample_t,first_error);
    printf("\"size\":%zu},\"task\":{",sizeof(scheduler_accounting_sample_t));
    FIELD(task_t,id);FIELD(task_t,lifecycle_generation);FIELD(task_t,registry_list);
    FIELD(task_t,registry_references);FIELD(task_t,registry_ref_acquires);FIELD(task_t,registry_ref_releases);
    FIELD(task_t,registry_busy);FIELD(task_t,state);
    printf("\"size\":%zu},\"lock\":{",sizeof(task_t));
    FIELD(spinlock_t,word);
    printf("\"size\":%zu}}\n",sizeof(spinlock_t));
    return 0;
}
