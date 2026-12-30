/* Actual local-lock command, wait admission and scheduler producers. Host GS,
 * interrupt delivery and physical stack switching use the existing boundary.
 * A peer performs a real prepare/abort between the subject's observations. */
#define main queue_scheduler_main
#include "per-cpu-runqueue-scheduler-host.c"
#undef main
#include "../kernel/src/core/irq_bootstrap.h"
irq_bootstrap_state_t irq_bootstrap_state(void) { return IRQ_BOOTSTRAP_SERVICES_ACTIVE; }
cpu_slot_t smp_bsp_cpu_slot(void) { return 0; }
#include "../kernel/src/core/semaphore.h"

static uint32_t wait_peer_request, wait_peer_complete;
static bool wait_peer_enabled;
static unsigned subject_sem_calls, subject_timer_calls;
static unsigned subject_snapshot_calls;
static char first_diagnostic[384];

static void prepare_and_abort(void)
{
    scheduler_wait_admission_t admission;
    CHECK(scheduler_wait_admit(&admission,1),"real_wait_admission");
    spinlock_t object=SPINLOCK_INITIALIZER(LOCK_CLASS_SEMAPHORE);
    wait_queue_t queue;wait_queue_init(&queue);
    irq_flags_t flags=spin_lock_irqsave(&object);task_block_token_t token;
    CHECK(scheduler_prepare_block(&queue,TASK_BLOCKED,TASK_WAIT_GENERIC,
          (uintptr_t)&object,&token,&admission),"real_wait_preparation");
    scheduler_abort_block(&token,TASK_WAKE_ERROR);
    spin_unlock_irqrestore(&object,flags);lock_validator_retire(&object);
    CHECK(!token.prepared && list_empty(&queue.head),"abort_releases_all_protections");
}

static task_wait_result_t observed_sem_wait(semaphore_t *sem)
{
    ++subject_sem_calls;
    if (wait_peer_enabled) {
        __atomic_store_n(&wait_peer_request,1,__ATOMIC_RELEASE);
        wait_flag(&wait_peer_complete);
    }
    task_wait_result_t result=sem_wait_interruptible(sem);
    CHECK(result==TASK_WAIT_RESULT_ERROR,"real_semaphore_rejects_pinned_subject");
    if (!strcmp(mode,"own-prepare")) {
        /* Inject a broken consumer which admits and aborts a wait but reports
         * rejection. The witness must retain the actual generation change. */
        preempt_enable();prepare_and_abort();preempt_disable();
    }
    if (!strcmp(mode,"semaphore-result") || !strcmp(mode,"first-cause"))
        return TASK_WAIT_RESULT_OK;
    return result;
}

static task_wait_result_t observed_timer_sleep(uint64_t duration)
{
    ++subject_timer_calls;
    task_wait_result_t result=timer_sleep_interruptible(duration);
    CHECK(result==TASK_WAIT_RESULT_ERROR,"real_timer_rejects_pinned_subject");
    return !strcmp(mode,"timer-result")?TASK_WAIT_RESULT_OK:result;
}

static bool __attribute__((unused)) observed_subject(task_handle_t handle,task_snapshot_t *out)
{
    bool result=scheduler_snapshot_task_by_handle(handle,out);
    if (++subject_snapshot_calls==2 && result) {
        if (!strcmp(mode,"snapshot-identity")) ++out->lifecycle_generation;
        if (!strcmp(mode,"snapshot-partial") || !strcmp(mode,"first-cause")) out->wait_active=1;
        if (!strcmp(mode,"snapshot-refused")) return false;
    }
    return result;
}

static void local_lock_serial(const char *text)
{
    if (strstr(text,"[CPU_LOCAL][LOCKS_FAILURE]")) {
        CHECK(!first_diagnostic[0] && strlen(text)<sizeof(first_diagnostic),"one_bounded_first_diagnostic");
        strcpy(first_diagnostic,text);
    }
    fputs(text,stdout);
}

#ifndef LOCAL_COMMAND_IMPLEMENTATION
#define LOCAL_COMMAND_IMPLEMENTATION "../kernel/src/shell/commands/cmd_cpulocal.c"
#endif
#define sem_wait_interruptible observed_sem_wait
#define timer_sleep_interruptible observed_timer_sleep
#define scheduler_snapshot_task_by_handle observed_subject
#define serial_write_all local_lock_serial
#include LOCAL_COMMAND_IMPLEMENTATION
#undef sem_wait_interruptible
#undef timer_sleep_interruptible
#undef scheduler_snapshot_task_by_handle
#undef serial_write_all

static void *prepare_peer(void *argument)
{
    (void)argument;bind(1);
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current==&tasks[NORMAL],"peer_runs_nonidle_task");
    wait_flag(&wait_peer_request);
    prepare_and_abort();
    __atomic_store_n(&wait_peer_complete,1,__ATOMIC_RELEASE);
    unbind();return NULL;
}

int main(int argc,char **argv)
{
    CHECK(argc==2,"one_local_lock_scenario_required");mode=argv[1];initialize();
    const char *expected_stage=NULL;
    if (!strcmp(mode,"own-prepare")) expected_stage="subject-wait-generation";
    else if (!strcmp(mode,"semaphore-result") || !strcmp(mode,"first-cause")) expected_stage="semaphore-admission";
    else if (!strcmp(mode,"timer-result")) expected_stage="timer-admission";
    else if (!strncmp(mode,"snapshot-",9)) expected_stage="subject-after";
    else CHECK(!strcmp(mode,"control") || !strcmp(mode,"peer") || !strcmp(mode,"historical"),"known_local_scenario");
    wait_peer_enabled=strcmp(mode,"control")!=0;
    task_snapshot_t before,after;
    task_handle_t subject=scheduler_task_identity(&tasks[RUNNER]);
    CHECK(scheduler_snapshot_task_by_handle(subject,&before),"subject_before_snapshot");
    pthread_t peer;
    if(wait_peer_enabled) CHECK(!pthread_create(&peer,NULL,prepare_peer,NULL),"create_real_wait_peer");
    int status=locks_check();
    if(wait_peer_enabled) CHECK(!pthread_join(peer,NULL),"join_real_wait_peer");
    CHECK(subject_sem_calls==1 && subject_timer_calls==1,"both_actual_wait_consumers_executed");
    CHECK(scheduler_snapshot_task_by_handle(subject,&after),"subject_after_snapshot");
    CHECK(before.wait_generation+(!strcmp(mode,"own-prepare")?1u:0u)==after.wait_generation && !after.wait_active &&
          after.state==TASK_RUNNING && after.current_cpu_slot==0 && after.on_cpu,
          "subject_has_no_wait_admission_or_transition");
    CHECK(g_waits_prepared==(wait_peer_enabled?1u:0u)+(!strcmp(mode,"own-prepare")?1u:0u) &&
          g_waits_aborted==g_waits_prepared,
          "global_delta_belongs_only_to_real_peer_preparation");
    CHECK(status==((expected_stage || !strcmp(mode,"historical"))?1:0),"local_command_rejects_only_own_admission");
    if(expected_stage) CHECK(strstr(first_diagnostic,expected_stage),"first_subject_failure_preserved");
    else CHECK(!first_diagnostic[0],"valid_subject_has_no_failure_diagnostic");
    balance();unbind();
    printf("CPU_LOCAL_LOCKS_HOST PASS case=%s peer_prepared=%u guest_boots=0\n",mode,wait_peer_enabled);
    return 0;
}
