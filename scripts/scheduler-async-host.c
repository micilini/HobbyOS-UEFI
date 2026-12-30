/* Actual scheduler test producers on pthreads. Clock/sleep, dispatch and serial
 * are hosted boundaries. This proves the wait result's publication contract;
 * it supplies no physical-switch or guest execution credit. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdarg.h>
#include <sched.h>
#include <time.h>
#ifndef ASYNC_SOURCE
#define ASYNC_SOURCE "../kernel/src/shell/commands/cmd_schedtest.c"
#endif
#include ASYNC_SOURCE

#define CHECK(value,reason) do { if (!(value)) { \
    fprintf(stderr,"ASYNC_COMPLETION_ASSERT %s\n",reason);abort(); } } while (0)
static pthread_t host_threads[4];
static unsigned host_count, host_start, host_marker, host_release;
static const char *host_case;
static uint64_t host_run;
static uint32_t load_steps[4],load_phase,report_wrong_slot,peer_dispatched,early_worker_ended;
static _Thread_local int load_worker_index=-1;

cpu_slot_t smp_bsp_cpu_slot(void) { return 3; }
uint32_t g_cpu_count=4;
int ksnprintf(char *dst,size_t size,const char *format,...)
{
    va_list ap;va_start(ap,format);
    int n=vsnprintf(dst,size,format,ap);va_end(ap);return n;
}

uint64_t clock_monotonic_ns(void)
{
    struct timespec now;CHECK(!clock_gettime(CLOCK_MONOTONIC,&now),"host_clock");
    return (uint64_t)now.tv_sec*UINT64_C(1000000000)+(uint64_t)now.tv_nsec;
}
void timer_sleep(uint64_t milliseconds) { (void)milliseconds;sched_yield(); }
void schedule_voluntary(void)
{
    if (load_worker_index>=0) {
        unsigned step=__atomic_add_fetch(&load_steps[load_worker_index],1,__ATOMIC_RELEASE);
        unsigned phase=step==10 ? 1u : step==100 ? 2u : 0u;
        uint64_t deadline=clock_monotonic_ns()+UINT64_C(5000000000);
        while (__atomic_load_n(&load_phase,__ATOMIC_ACQUIRE)<phase) {
            CHECK(clock_monotonic_ns()<deadline,"load_observer_release");sched_yield();
        }
        if (load_worker_index==0 && step>1000)
            __atomic_store_n(&peer_dispatched,1,__ATOMIC_RELEASE);
        if (load_worker_index==2 && step==200) {
            while (!__atomic_load_n(&peer_dispatched,__ATOMIC_ACQUIRE) &&
                   !__atomic_load_n(&early_worker_ended,__ATOMIC_ACQUIRE)) {
                CHECK(clock_monotonic_ns()<deadline,"load_partner_budget");sched_yield();
            }
            CHECK(__atomic_load_n(&peer_dispatched,__ATOMIC_ACQUIRE),
                  "early_worker_remains_available_to_partner");
        }
    }
    sched_yield();
}
void serial_putc_all(char value) { (void)value; }
void serial_write_all(const char *text)
{
    if (strcmp(text,"[SCHED][STRESS] YIELD_COMPLETE run=")) return;
    __atomic_store_n(&host_marker,1,__ATOMIC_RELEASE);
    if (strcmp(host_case,"before-marker")) return;
    uint64_t deadline=clock_monotonic_ns()+UINT64_C(5000000000);
    while (!__atomic_load_n(&host_release,__ATOMIC_ACQUIRE)) {
        CHECK(clock_monotonic_ns()<deadline,"marker_release_budget");sched_yield();
    }
}
void console_write(const char *text) { (void)text; }
static void *worker(void *argument)
{
    if (!strcmp(host_case,"ipi-bound-load"))
        load_worker_index=(int)((schedtest_ctx_t *)argument)->worker;
    uint64_t deadline=clock_monotonic_ns()+UINT64_C(5000000000);
    while (!__atomic_load_n(&host_start,__ATOMIC_ACQUIRE)) {
        CHECK(clock_monotonic_ns()<deadline,"worker_start_budget");sched_yield();
    }
    if (load_worker_index>=0) ipi_load_worker(argument);
    else yield_worker(argument);
    if (load_worker_index==0) __atomic_store_n(&early_worker_ended,1,__ATOMIC_RELEASE);
    return NULL;
}
bool thread_create_named(void (*entry)(void *),void *argument,const char *name)
{
    CHECK(entry==yield_worker && !strcmp(name,"schedtest-yield") && host_count<4,
          "actual_yield_workers");
    CHECK(!pthread_create(&host_threads[host_count++],NULL,worker,argument),"pthread_create");
    return true;
}
bool thread_create_ex_handle(void (*entry)(void *),void *argument,
                             const task_create_options_t *options,task_handle_t *out)
{
    unsigned index=host_count;
    CHECK(!strcmp(host_case,"ipi-bound-load") && index<4 && entry==ipi_load_worker &&
          options->task_class==TASK_CLASS_NORMAL && options->flags==TASK_FLAG_SYSTEM &&
          options->test_cpu_plus_one==(index%2)+2 && !strcmp(options->name,"ipi-yield"),
          "load_workers_exclude_sender_and_receiver");
    *out=(task_handle_t){.id=21u+index,.lifecycle_generation=41u+index};
    CHECK(!pthread_create(&host_threads[host_count++],NULL,worker,argument),"create_bound_worker");
    return true;
}
bool scheduler_snapshot_task_by_handle(task_handle_t handle,task_snapshot_t *out)
{
    if (handle.id<21 || handle.id>24) return false;
    unsigned i=(unsigned)(handle.id-21);
    unsigned steps=__atomic_load_n(&load_steps[i],__ATOMIC_ACQUIRE);
    *out=(task_snapshot_t){.id=handle.id,.lifecycle_generation=41u+i,
        .state=TASK_RUNNING,.on_cpu=1,.current_cpu_slot=report_wrong_slot ? 0u : (i%2)+1,
        .schedule_count=steps,.runtime_ns_total=steps};
    return true;
}

static void await_load_steps(unsigned steps)
{
    uint64_t deadline=clock_monotonic_ns()+UINT64_C(5000000000);
    for (unsigned i=0;i<4;++i)
        while (__atomic_load_n(&load_steps[i],__ATOMIC_ACQUIRE)<steps) {
            CHECK(clock_monotonic_ns()<deadline,"four_running_workers");sched_yield();
        }
}
static int wait_run(uint64_t run,unsigned timeout)
{
    char id[32],budget[32];snprintf(id,sizeof id,"%llu",(unsigned long long)run);
    snprintf(budget,sizeof budget,"%u",timeout);
    char *args[]={"schedtest","async-wait",id,budget};
    return async_wait_command(4,args);
}
int main(int argc,char **argv)
{
    CHECK(argc==2,"case_argument");host_case=argv[1];
    if (!strcmp(host_case,"concurrent-yield") || !strcmp(host_case,"before-marker") ||
        !strcmp(host_case,"stale-run")) {
        CHECK(!start_yield_workload(4,1000,false),"actual_launch");
        host_run=__atomic_load_n(&g_async_active_run,__ATOMIC_ACQUIRE);
        __atomic_store_n(&host_start,1,__ATOMIC_RELEASE);
        if (!strcmp(host_case,"before-marker")) {
            uint64_t deadline=clock_monotonic_ns()+UINT64_C(5000000000);
            while (!__atomic_load_n(&host_marker,__ATOMIC_ACQUIRE)) {
                CHECK(clock_monotonic_ns()<deadline,"worker_completion_budget");sched_yield();
            }
        }
        CHECK(!wait_run(host_run,1000),"completed_wait");
        CHECK(schedtest_async_completion_contract_valid(),"published_final_state");
        if (!strcmp(host_case,"stale-run"))
            CHECK(wait_run(host_run+1,1)==1,"stale_run_rejected");
        __atomic_store_n(&host_release,1,__ATOMIC_RELEASE);
        for (unsigned i=0;i<host_count;++i) CHECK(!pthread_join(host_threads[i],NULL),"pthread_join");
    } else if (!strcmp(host_case,"ipi-bound-load")) {
        char *status[]={"schedtest","ipi-load-status","1"};
        CHECK(!start_yield_workload(4,1000,true) && host_count==4,"actual_bound_launch");
        __atomic_store_n(&host_start,1,__ATOMIC_RELEASE);
        await_load_steps(10);
        CHECK(!ipi_load_status(3,status),"load_status_before");
        report_wrong_slot=1;
        CHECK(ipi_load_status(3,status)==1,"load_rejects_wrong_residency");
        report_wrong_slot=0;
        __atomic_store_n(&load_phase,1,__ATOMIC_RELEASE);
        await_load_steps(100);
        CHECK(!ipi_load_status(3,status),"load_status_after");
        __atomic_store_n(&load_phase,2,__ATOMIC_RELEASE);
        CHECK(!wait_run(1,1000),"load_completion");
        for (unsigned i=0;i<host_count;++i) CHECK(!pthread_join(host_threads[i],NULL),"load_join");
    } else if (!strcmp(host_case,"failed-run")) {
        CHECK(async_begin(SCHEDTEST_ASYNC_YIELD,4,1000,&host_run),"actual_begin");
        async_fail_create(host_run,SCHEDTEST_ASYNC_YIELD,0,4);
        CHECK(wait_run(host_run,1)==1,"failed_run_rejected");
    } else if (!strcmp(host_case,"incomplete-run")) {
        CHECK(async_begin(SCHEDTEST_ASYNC_YIELD,4,1000,&host_run),"actual_begin");
        CHECK(wait_run(host_run,1)==1,"incomplete_run_rejected");
    } else if (!strcmp(host_case,"invalid-budget")) {
        CHECK(wait_run(1,0)==1 && wait_run(1,3600001)==1,"invalid_budget_rejected");
    } else CHECK(0,"known_case");
    puts("SCHEDULER_ASYNC_COMPLETION PASS guest_boots=0");return 0;
}
