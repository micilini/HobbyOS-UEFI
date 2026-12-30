/* Actual negative preparation on pthreads. CPU dispatch, IF and APIC access
 * are controlled boundaries; physical migration is proved only by the guest.
 * The holder and subject execute the real rendezvous and completion code. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#ifndef ENTRY_SOURCE
#define ENTRY_SOURCE "../kernel/src/core/scheduler_entry_test.c"
#endif
#include ENTRY_SOURCE

#define CHECK(value,reason) do { if (!(value)) { \
    fprintf(stderr,"ENTRY_FIXTURE_ASSERT %s\n",reason);abort(); } } while (0)
uint32_t g_cpu_count=4;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
static const char *host_case;
static _Thread_local unsigned host_slot=3, host_pins;
static _Thread_local bool host_holder, host_if=true;
static pthread_t host_thread;
static unsigned host_created, host_pending, host_thread_started;
static uint64_t host_advance;
static uint32_t host_holder_waiting, host_parent_complete;
static bool host_result;
static char host_receipt[768];

static uint64_t wall_ns(void)
{
    struct timespec now;CHECK(!clock_gettime(CLOCK_MONOTONIC,&now),"host_clock");
    return (uint64_t)now.tv_sec*UINT64_C(1000000000)+(uint64_t)now.tv_nsec;
}
uint64_t clock_monotonic_ns(void)
{ return wall_ns()+__atomic_load_n(&host_advance,__ATOMIC_ACQUIRE); }
uint32_t preempt_count(void) { return host_pins; }
void preempt_disable(void) { CHECK(!host_pins,"one_pin");++host_pins; }
void preempt_enable_no_resched(void) { CHECK(host_pins==1,"balanced_pin");--host_pins; }
bool irq_is_enabled(void) { return host_if; }
irq_flags_t irq_save(void) { irq_flags_t old=host_if?512u:0;host_if=false;return old; }
void irq_restore(irq_flags_t flags) { host_if=(flags&512u)!=0; }
bool cpu_local_current_slot(cpu_slot_t *slot) { *slot=host_slot;return true; }
uint32_t lapic_get_id(void)
{
    if (!host_holder && host_thread_started && !strcmp(host_case,"arrival-apic")) return 999;
    return g_cpus[host_slot].apic_id;
}
const SmpCpuInfo *smp_cpu_by_slot_const(cpu_slot_t slot)
{ return slot<g_cpu_count?&g_cpus[slot]:NULL; }
bool scheduler_cpu_irq_preemption_enabled(cpu_slot_t slot)
{ return slot<g_cpu_count && g_cpus[slot].state==CPU_STATE_ONLINE; }
bool scheduler_current_task_handle(task_handle_t *out)
{
    *out=host_holder?g_stale_entry.holder:g_stale_entry.subject;
    if (host_holder && !strcmp(host_case,"holder-lifecycle")) ++out->lifecycle_generation;
    if (!host_holder && host_thread_started && !strcmp(host_case,"arrival-lifecycle"))
        ++out->lifecycle_generation;
    return true;
}
static void *holder_entry(void *unused)
{
    (void)unused;host_holder=true;host_slot=3;
    scheduler_stale_entry_holder(NULL);
    CHECK(!host_pins && host_if,"holder_restored");return NULL;
}
void preempt_enable(void)
{
    preempt_enable_no_resched();
    if (host_holder && !strcmp(host_case,"holder-incomplete")) {
        __atomic_store_n(&host_holder_waiting,1,__ATOMIC_RELEASE);
        uint64_t deadline=wall_ns()+UINT64_C(5000000000);
        while (!__atomic_load_n(&host_parent_complete,__ATOMIC_ACQUIRE)) {
            CHECK(wall_ns()<deadline,"parent_releases_incomplete_boundary");sched_yield();
        }
    }
}
static void dispatch_holder(void)
{
    if (host_holder || !host_pending) return;
    host_pending=0;
    if (!strcmp(host_case,"holder-never")) {
        __atomic_store_n(&host_advance,UINT64_C(6000000000),__ATOMIC_RELEASE);return;
    }
    host_thread_started=1;
    CHECK(!pthread_create(&host_thread,NULL,holder_entry,NULL),"start_holder");
    uint64_t deadline=wall_ns()+UINT64_C(5000000000);
    while (!__atomic_load_n(&g_stale_entry.entered,__ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&g_stale_entry.done,__ATOMIC_ACQUIRE)) {
        CHECK(wall_ns()<deadline,"holder_boundary_progress");sched_yield();
    }
    host_slot=!strcmp(host_case,"same-slot")?3u:1u;
}
bool thread_create_ex_handle(void (*entry)(void *),void *argument,
    const task_create_options_t *options,task_handle_t *out)
{
    CHECK(!argument && options->flags==TASK_FLAG_SYSTEM,"creation_options");
    ++host_created;
    if (entry==scheduler_stale_entry_subject) {
        CHECK(!host_pins && options->task_class==TASK_CLASS_INTERACTIVE &&
            !options->test_cpu_plus_one,"unbound_interactive_subject");
        *out=(task_handle_t){17,37};return true;
    }
    CHECK(!host_pins && host_if,"holder_creation_is_blockable");
    CHECK(entry==scheduler_stale_entry_holder &&
        options->task_class==TASK_CLASS_NORMAL && options->test_cpu_plus_one==4,
        "holder_bound_to_captured_nonzero_slot");
    if (!strcmp(host_case,"holder-create")) return false;
    if (!strcmp(host_case,"creator-moved")) host_slot=1;
    *out=(task_handle_t){23,41};host_pending=1;return true;
}
void timer_sleep(uint64_t ms)
{
    CHECK(ms==1 && !host_pins && host_if,"sleep_without_protection");
    CHECK(!host_pending,"no_sleep_before_holder_admission");
    if (__atomic_load_n(&host_holder_waiting,__ATOMIC_ACQUIRE))
        __atomic_store_n(&host_advance,UINT64_C(6000000000),__ATOMIC_RELEASE);
    usleep(1000);
}
void serial_write_all(const char *line)
{
    CHECK(strlen(line)<sizeof(host_receipt),"receipt_capacity");
    strcpy(host_receipt,line);fputs(line,stdout);
}
int ksnprintf(char *out,size_t capacity,const char *format,...)
{
    va_list arguments;va_start(arguments,format);
    int size=vsnprintf(out,capacity,format,arguments);va_end(arguments);return size;
}
void schedule_voluntary(void)
{
    if (host_pending) {
        CHECK(!host_pins && host_if && !scheduler_test_stale_slot_subject(),
              "yield_after_claim_without_protection");
        dispatch_holder();
        return;
    }
    CHECK(scheduler_test_stale_slot_subject(),"subject_before_capture");
    cpu_slot_t destination=CPU_SLOT_INVALID;
    host_result=scheduler_test_stale_slot_capture(host_slot,&destination);
    CHECK(host_result?destination==1:destination==CPU_SLOT_INVALID,"output_commit_only");
    CHECK(!scheduler_test_stale_slot_subject(),"claim_consumed_once");
}
int main(int argc,char **argv)
{
    CHECK(argc==2,"case_argument");host_case=argv[1];
    g_cpus[1].state=g_cpus[3].state=CPU_STATE_ONLINE;
    g_cpus[1].apic_id=11;g_cpus[3].apic_id=47;
    if (!strcmp(host_case,"one-online")) {
        g_cpus[1].state=CPU_STATE_FAILED;
        CHECK(!scheduler_test_stale_slot_start() && !host_created,"real_online_population");
    } else {
        CHECK(scheduler_test_stale_slot_start(),"start_subject");
        CHECK(!scheduler_test_stale_slot_start() && host_created==1,"single_use_start");
        scheduler_stale_entry_subject(NULL);
        bool expected=!strcmp(host_case,"migration") || !strcmp(host_case,"creator-moved");
        CHECK(host_result==expected,"causal_result");
        CHECK(strstr(host_receipt,expected?"status=PASS":"status=FAIL"),"typed_receipt");
        __atomic_store_n(&host_parent_complete,1,__ATOMIC_RELEASE);
        if (host_thread_started) CHECK(!pthread_join(host_thread,NULL),"joined_holder");
    }
    CHECK(!host_pins && host_if,"subject_restored");
    puts("SCHEDULER_ENTRY_FIXTURE PASS guest_boots=0");return 0;
}
