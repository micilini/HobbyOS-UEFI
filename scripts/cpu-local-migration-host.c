/* The actual command runs on pthreads with mutually exclusive simulated CPU
 * execution slots and real GS bindings. Dispatch, task creation and clock
 * delivery are controlled boundaries, not an implementation of the scheduler.
 * The separate selection harness exercises the real scheduler and handoff. */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "../kernel/src/core/scheduler.h"
#include "../kernel/src/core/timers.h"
#include "../kernel/src/core/preempt.h"
#include "../kernel/src/smp/cpu_local.h"

#define CHECK(x, why) do { if (!(x)) { fprintf(stderr,"MIGRATION_COMMAND_ASSERT %s line=%d\n",why,__LINE__); abort(); } } while(0)
enum { HOST_SLOTS=2, HOST_WORKERS=4, HOST_PRESSURE=4, HOST_PARENT=5 };
typedef struct { void (*entry)(void *);void *argument;task_handle_t handle;
    pthread_t thread;unsigned index,slot;bool started; } host_context_t;
static cpu_local_t host_areas[HOST_SLOTS];
static pthread_mutex_t host_cpu[HOST_SLOTS];
static host_context_t host_contexts[6];
static _Thread_local host_context_t *host_current;
static _Thread_local unsigned long host_saved_gs;
static uint64_t host_start_ns,host_advance_ms,host_initial_deadline;
static uint32_t host_parent_returned, host_holder_paused;
static unsigned host_complete_polls;
static unsigned host_created;
static uint32_t host_signals,host_waited,host_claimed;
static timer_callback_t host_alarm;
static const char *host_case;
static bool host_stale_delivered;
static char host_receipt[768];
uint32_t g_cpu_count;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];

static uint64_t host_wall_ns(void)
{
    struct timespec value;CHECK(!clock_gettime(CLOCK_MONOTONIC,&value),"host_clock");
    return (uint64_t)value.tv_sec*UINT64_C(1000000000)+(uint64_t)value.tv_nsec;
}
static void host_lock_slot(unsigned slot)
{
    CHECK(slot<g_cpu_count,"dispatch_slot_bound");
    CHECK(!pthread_mutex_lock(&host_cpu[slot]),"enter_simulated_cpu");host_current->slot=slot;
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,&host_areas[slot]),"bind_actual_gs");
    CHECK(!host_areas[slot].preempt_count,"no_prior_owner_reference");
}
static void host_unlock_slot(void)
{
    CHECK(!host_areas[host_current->slot].preempt_count,"dispatch_requires_unpinned_context");
    CHECK(!pthread_mutex_unlock(&host_cpu[host_current->slot]),"leave_simulated_cpu");
}
static void host_wait(const uint32_t *flag)
{
    uint64_t deadline=host_wall_ns()+UINT64_C(5000000000);
    while(!__atomic_load_n(flag,__ATOMIC_ACQUIRE)) {
        CHECK(host_wall_ns()<deadline,"controlled_thread_progress");sched_yield();
    }
}
static void *host_entry(void *argument);
static void host_schedule(void);
static bool host_create(void (*entry)(void *),void *argument,
                        const task_create_options_t *options,task_handle_t *out);
static bool host_create_named(void (*entry)(void *),void *argument,const char *name,task_handle_t *out)
{
    task_create_options_t options={.name=name,.task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM};
    return host_create(entry,argument,&options,out);
}
static void host_sleep(uint64_t ms);
static void host_serial(const char *text)
{
    if(strstr(text,"[CPU_LOCAL][MIGRATION_PRESSURE]")) {
        CHECK(!host_receipt[0] && strlen(text)<sizeof(host_receipt),"bounded_single_pressure_receipt");
        strcpy(host_receipt,text);
    }
    fputs(text,stdout);
}
#define schedule_voluntary host_schedule
#define thread_create_ex_handle host_create
#define thread_create_named_handle host_create_named
#define timer_sleep host_sleep
#define serial_write_all host_serial
#ifndef LOCAL_COMMAND_IMPLEMENTATION
#define LOCAL_COMMAND_IMPLEMENTATION "cmd_cpulocal.c"
#endif
#include LOCAL_COMMAND_IMPLEMENTATION
#undef schedule_voluntary
#undef thread_create_ex_handle
#undef thread_create_named_handle
#undef timer_sleep
#undef serial_write_all

bool irq_is_enabled(void) { return true; }
uint32_t preempt_count(void) { return cpu_local_self_raw()->preempt_count; }
void preempt_disable(void) { CHECK(preempt_count()==0,"one_explicit_local_scope");++cpu_local_self_raw()->preempt_count; }
void preempt_enable(void)
{
    CHECK(preempt_count()==1,"balanced_local_scope");--cpu_local_self_raw()->preempt_count;
    if(host_current->index==0 && g_cpu_count>1 && g_migration[0].samples==64 &&
       !__atomic_load_n(&host_advance_ms,__ATOMIC_ACQUIRE))
        __atomic_store_n(&host_advance_ms,37,__ATOMIC_RELEASE);
    if(host_current->index==HOST_PRESSURE && !strcmp(host_case,"holder-incomplete")) {
        host_unlock_slot();
        /* Isolate the holder lifetime condition after every sampling worker
         * has finished. An early deadline would instead test unfinished
         * sampling workers and could not kill the holder-condition mutant. */
        for(unsigned i=0;i<2*g_cpu_count;++i) host_wait(&g_migration[i].done);
        __atomic_store_n(&host_holder_paused,1,__ATOMIC_RELEASE);
        host_wait(&host_parent_returned);host_lock_slot(host_current->slot);
    }
}
const cpu_local_t *cpu_local_remote(cpu_slot_t slot)
{ return slot<g_cpu_count?&host_areas[slot]:NULL; }
bool cpu_local_validate_current(cpu_slot_t *slot,uint64_t *base)
{
    CHECK(preempt_count()==1,"identity_query_is_protected");unsigned long actual;
    CHECK(!syscall(SYS_arch_prctl,ARCH_GET_GS,&actual),"independent_gs_readback");
    *slot=host_current->slot;*base=actual;return true;
}
bool scheduler_current_task_handle(task_handle_t *out)
{
    *out=host_current->handle;
    if(host_current->index==HOST_PRESSURE && !strcmp(host_case,"holder-identity")) ++out->lifecycle_generation;
    if(host_current->index==1 && !strcmp(host_case,"stale-subject-identity") && !host_stale_delivered) {
        ++out->lifecycle_generation;host_stale_delivered=true;
    }
    return true;
}
uint64_t clock_monotonic_ns(void)
{ return UINT64_C(1000000000)+host_wall_ns()-host_start_ns+__atomic_load_n(&host_advance_ms,__ATOMIC_ACQUIRE)*UINT64_C(1000000); }
uint64_t clock_monotonic_ms(void)
{
    if(host_current->index==HOST_PRESSURE && !strcmp(host_case,"pressure-timeout") &&
       __atomic_load_n(&g_migration_pressure.entered,__ATOMIC_ACQUIRE))
        __atomic_store_n(&host_advance_ms,LOCAL_TEST_TIMEOUT_MS+1u,__ATOMIC_RELEASE);
    return clock_monotonic_ns()/UINT64_C(1000000);
}
int ksnprintf(char *out,size_t capacity,const char *format,...)
{ va_list arguments;va_start(arguments,format);int n=vsnprintf(out,capacity,format,arguments);va_end(arguments);return n; }

static void host_schedule(void)
{
    CHECK(host_current->index!=HOST_PARENT || host_waited,"supervisor_withdraws_from_class_selection");
    unsigned slot=host_current->slot;host_unlock_slot();
    if(host_current->index==0 && __atomic_load_n(&g_migration_pressure.created,__ATOMIC_ACQUIRE)) {
        if(!strcmp(host_case,"pressure-never"))
            __atomic_store_n(&host_advance_ms,LOCAL_TEST_TIMEOUT_MS+1u,__ATOMIC_RELEASE);
        else {
            uint64_t deadline=host_wall_ns()+UINT64_C(5000000000);
            while(!__atomic_load_n(&g_migration_pressure.entered,__ATOMIC_ACQUIRE) &&
                  !__atomic_load_n(&g_migration_pressure.done,__ATOMIC_ACQUIRE)) {
                CHECK(host_wall_ns()<deadline,"pressure_dispatch_progress");sched_yield();
            }
            if(!strcmp(host_case,"pressure-timeout")) host_wait(&g_migration_pressure.done);
            if(__atomic_load_n(&g_migration_pressure.entered,__ATOMIC_ACQUIRE))
                slot=(g_migration_pressure.origin+1u)%g_cpu_count;
        }
    }
    sched_yield();host_lock_slot(slot);
}
void sem_init(semaphore_t *sem,int permits)
{
    CHECK(sem==&g_migration_complete && !permits && !host_signals,"private_empty_completion");
}
bool sem_signal(semaphore_t *sem)
{
    CHECK(sem==&g_migration_complete,"matching_completion");
    if(host_current->index!=HOST_PARENT) {
        CHECK(!__atomic_load_n(&g_migration_remaining,__ATOMIC_ACQUIRE),"last_sample_before_signal");
        CHECK(!__atomic_load_n(&g_migration[host_current->index].done,__ATOMIC_ACQUIRE),
              "last_sampler_owns_signal_until_return");
    }
    __atomic_add_fetch(&host_signals,1,__ATOMIC_RELEASE);
    return true;
}
bool timers_add_callback(uint64_t delay,timer_callback_t callback,void *opaque,timer_handle_t *out)
{
    CHECK(host_current->index==HOST_PARENT && delay && delay<=LOCAL_TEST_TIMEOUT_MS && !opaque &&
          !host_alarm && callback && out && !g_migration_release,"arm_before_releasing_population");
    if(!strcmp(host_case,"alarm-refused")) return false;
    host_alarm=callback;*out=(timer_handle_t){.id=42,.generation=7};return true;
}
timer_cancel_result_t timers_cancel(timer_handle_t alarm)
{
    CHECK(host_waited && host_alarm && alarm.id==42 && alarm.generation==7,"retire_matching_alarm");
    if(!strcmp(host_case,"alarm-claimed")) host_claimed=1;
    return host_claimed?TIMER_CANCEL_ALREADY_CLAIMED:TIMER_CANCELLED;
}
task_wait_result_t sem_wait_interruptible(semaphore_t *sem)
{
    CHECK(sem==&g_migration_complete && host_alarm && !host_waited && g_migration_release &&
          host_current->index==HOST_PARENT,"one_blockable_supervisor");
    host_waited=1;
    host_unlock_slot();
    uint64_t limit=host_wall_ns()+UINT64_C(5000000000);
    while(!__atomic_load_n(&host_signals,__ATOMIC_ACQUIRE)) {
        CHECK(host_wall_ns()<limit,"bounded_completion");
        if(!strcmp(host_case,"worker-incomplete") &&
           __atomic_load_n(&g_migration[0].done,__ATOMIC_ACQUIRE) &&
           __atomic_load_n(&g_migration[1].done,__ATOMIC_ACQUIRE) &&
           __atomic_load_n(&g_migration[2].done,__ATOMIC_ACQUIRE))
            __atomic_store_n(&host_advance_ms,LOCAL_TEST_TIMEOUT_MS+1u,__ATOMIC_RELEASE);
        if(clock_monotonic_ms()>=host_initial_deadline) {
            host_claimed=1;host_alarm(NULL);
        }
        sched_yield();
    }
    if(!strcmp(host_case,"late-completion") || !strcmp(host_case,"alarm-claimed")) {
        for(unsigned i=0;i<2*g_cpu_count;++i) host_wait(&g_migration[i].done);
        host_wait(&g_migration_pressure.done);
    }
    host_lock_slot(0);
    if(!strcmp(host_case,"late-completion"))
        __atomic_store_n(&host_advance_ms,LOCAL_TEST_TIMEOUT_MS+1u,__ATOMIC_RELEASE);
    return TASK_WAIT_RESULT_OK;
}
static void host_sleep(uint64_t ms)
{
    CHECK(ms==1,"original_parent_poll_interval");
    CHECK(host_waited && !__atomic_load_n(&g_migration_remaining,__ATOMIC_ACQUIRE),
          "supervisor_cannot_sleep_behind_pressure");
    /* The first poll can follow a stale partial count. A second poll after
     * release/acquire publication guarantees that the real caller has executed
     * its next complete count. This isolates the holder-only refusal branch. */
    if(!strcmp(host_case,"holder-incomplete") &&
       __atomic_load_n(&host_holder_paused,__ATOMIC_ACQUIRE) && ++host_complete_polls==2)
        __atomic_store_n(&host_advance_ms,LOCAL_TEST_TIMEOUT_MS+1u,__ATOMIC_RELEASE);
    host_schedule();
}
static void *host_entry(void *argument)
{
    host_current=argument;
    CHECK(!syscall(SYS_arch_prctl,ARCH_GET_GS,&host_saved_gs),"save_thread_gs");
    host_lock_slot(host_current->slot);host_current->entry(host_current->argument);host_unlock_slot();
    CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,host_saved_gs),"restore_thread_gs");return NULL;
}
static bool host_create(void (*entry)(void *),void *argument,
                        const task_create_options_t *options,task_handle_t *out)
{
    CHECK(!preempt_count(),"creation_outside_local_scope");bool pressure=entry==migration_pressure_worker;
    unsigned index=pressure?HOST_PRESSURE:host_created++;
    CHECK(index<=HOST_PRESSURE,"finite_task_population");
    if((pressure && !strcmp(host_case,"pressure-create")) ||
       (!pressure && index==2 && !strcmp(host_case,"worker-create"))) return false;
    host_context_t *context=&host_contexts[index];
    CHECK(!context->entry,"no_context_reuse");
    *context=(host_context_t){.entry=entry,.argument=argument,.index=index,
        .slot=pressure?options->test_cpu_plus_one-1:index%g_cpu_count,
        .handle={.id=100+index,.lifecycle_generation=200+index}};
    *out=context->handle;
    if(pressure) {
        CHECK(options->task_class==TASK_CLASS_NORMAL && options->flags==TASK_FLAG_SYSTEM &&
              options->test_cpu_plus_one==g_migration_pressure.origin+1,"laboratory_pressure_creation_contract");
        CHECK(g_migration_pressure.deadline_ms==host_initial_deadline,"original_deadline_is_not_restarted");
        if(!strcmp(host_case,"holder-wrong-cpu")) context->slot=(context->slot+1)%g_cpu_count;
    } else {
        CHECK(!options->test_cpu_plus_one,"sample_workers_remain_unbound");
        if(!index) host_initial_deadline=g_migration_pressure.deadline_ms;
    }
    if((pressure && !strcmp(host_case,"pressure-never")) ||
       (!pressure && index==3 && !strcmp(host_case,"worker-incomplete"))) return true;
    CHECK(!pthread_create(&context->thread,NULL,host_entry,context),"create_real_worker_thread");
    context->started=true;return true;
}

static void direct_witness(void)
{
    g_migration_pressure=(migration_pressure_t){.origin=0,.entered=1,.subject=host_current->handle};
    bool origin=!strcmp(host_case,"origin-resume"),first=!strcmp(host_case,"first-cause");
    if(first) g_migration_pressure.error=3;
    preempt_disable();bool accepted=migration_pressure_witness(origin?0:1,host_current->handle);preempt_enable();
    if(origin) CHECK(!accepted && g_migration_pressure.error==6 && g_migration_pressure.released,
                     "origin_slot_cannot_be_a_remote_resumption_witness");
    else if(first) CHECK(!accepted && g_migration_pressure.error==3 && g_migration_pressure.released,
                         "first_pressure_failure_is_preserved");
    else CHECK(accepted && !g_migration_pressure.error && g_migration_pressure.released,
               "valid_witness_releases_origin_pressure");
}
int main(int argc,char **argv)
{
    CHECK(argc==2,"one_controlled_command_case");host_case=argv[1];g_cpu_count=!strcmp(host_case,"up")?1:2;
    host_start_ns=host_wall_ns();
    for(unsigned i=0;i<HOST_SLOTS;++i) {
        CHECK(!pthread_mutex_init(&host_cpu[i],NULL),"initialize_cpu_boundary");
        host_areas[i]=(cpu_local_t){.self=&host_areas[i],.slot=i,.apic_id=512+i,.bound=1};
    }
    host_current=&host_contexts[HOST_PARENT];host_current->index=HOST_PARENT;
    host_current->handle=(task_handle_t){.id=1,.lifecycle_generation=1};
    CHECK(!syscall(SYS_arch_prctl,ARCH_GET_GS,&host_saved_gs),"save_parent_gs");host_lock_slot(0);
    if(!strcmp(host_case,"origin-resume") || !strcmp(host_case,"release-witness") ||
       !strcmp(host_case,"first-cause")) direct_witness();
    else {
        int result=migration_check();
        bool positive=!strcmp(host_case,"smp") || !strcmp(host_case,"up");
        if(!strcmp(host_case,"alarm-claimed") || !strcmp(host_case,"alarm-refused") ||
           !strcmp(host_case,"late-completion"))
            CHECK(result==1 && g_local_quarantined,"ambiguous_completion_quarantines_workspace");
        if(!strcmp(host_case,"alarm-claimed")) {
            CHECK(host_claimed,"callback_ownership_detected");
            host_alarm(NULL);
        }
        CHECK(result==(positive?0:1),"command_accepts_only_complete_valid_population");
        if(!strcmp(host_case,"holder-incomplete") || !strcmp(host_case,"worker-incomplete") || !strcmp(host_case,"pressure-never"))
            CHECK(g_local_quarantined==1,"unfinished_population_quarantines_workspace");
        __atomic_store_n(&host_parent_returned,1,__ATOMIC_RELEASE);host_unlock_slot();
        for(unsigned i=0;i<=HOST_PRESSURE;++i) if(host_contexts[i].started)
            CHECK(!pthread_join(host_contexts[i].thread,NULL),"join_owned_threads");
        host_lock_slot(0);
        if(positive) {
            CHECK(host_waited && host_signals==1 && !host_claimed,"exactly_one_population_completion");
            for(unsigned i=0;i<2*g_cpu_count;++i)
                CHECK(g_migration[i].samples==128 && !g_migration[i].errors && g_migration[i].done,
                      "original_worker_population_reconciled");
            if(g_cpu_count>1) CHECK(g_migration_pressure.entered && g_migration_pressure.released &&
                g_migration_pressure.done && !g_migration_pressure.error &&
                (g_migration[0].slots&(g_migration[0].slots-1)),"actual_command_requires_post_yield_identity_change");
        }
        if(!strcmp(host_case,"pressure-create")) CHECK(g_migration_pressure.error==4,"first_creation_error_preserved");
        if(!strcmp(host_case,"holder-wrong-cpu") || !strcmp(host_case,"holder-identity"))
            CHECK(g_migration_pressure.error==2,"first_holder_identity_error_preserved");
        if(!strcmp(host_case,"pressure-timeout")) CHECK(g_migration_pressure.error==3,"first_timeout_error_preserved");
    }
    host_unlock_slot();CHECK(!syscall(SYS_arch_prctl,ARCH_SET_GS,host_saved_gs),"restore_parent_gs");
    printf("CPU_LOCAL_MIGRATION_COMMAND PASS case=%s guest_boots=0\n",host_case);return 0;
}
