/* Appended to the existing placement harness by test-placement-admission.py.
 * Supply actual singleton placement and two bound host threads. The existing
 * harness replaces tick delivery, the transfer stack and privileged state.
 * The donor already runs a NORMAL task. The class driver controls release
 * of its preemption pin through a real scheduler admission refusal. */
static unsigned pinned,serve,joined,ran,normal_seen;
static task_handle_t driver;
enum { CLASS_DRIVER=14, CLASS_HOLDER, CLASS_LOW, CLASS_HIGH };
static struct { unsigned holder; struct { task_handle_t handle; } rows[18]; } trial;
#define TRACE g_balance_trace
#define READ(field) __atomic_load_n(&(field),__ATOMIC_ACQUIRE)
#define WRITE(field,value) __atomic_store_n(&(field),(value),__ATOMIC_RELEASE)
static void *hold_class_cpu(void *unused)
{
    (void)unused;
    bind(0);
    preempt_disable();
    signal_word(&pinned);
    wait_flag(&serve);
    CHECK(READ(TRACE.refusals)==1,"notice_after_refusal");
    preempt_enable();
    receive_notice();
    CHECK(g_scheduler_cpus[0].current->id==trial.rows[CLASS_HIGH].handle.id,"interactive_service");
    signal_word(&joined);
    unbind();
    return NULL;
}

static void class_tick(void)
{
    irq_flags_t flags=irq_save();
    interrupts_request_reschedule();
    scheduler_preempt_from_irq(__atomic_add_fetch(&host_now,1000,__ATOMIC_SEQ_CST));
    irq_restore(flags);
}

static bool class_create(unsigned role,unsigned mask,int cls)
{
    if(role==CLASS_HOLDER) {
        CHECK(READ(pinned) && mask==1 && cls==TASK_CLASS_NORMAL,"donor_holder");
        trial.holder=1;
        return true;
    }
    unsigned cpu=role==CLASS_HIGH ? 0 : 1;
    CHECK(mask==(1u<<cpu) && cls==(role==CLASS_HIGH ? TASK_CLASS_INTERACTIVE : TASK_CLASS_NORMAL),
          "singleton_creation");
    cpu_topology_mask_t allowed=only(cpu);
    trial.rows[role].handle=restricted(cls,&allowed);
    if(role==CLASS_LOW) {
        /* Expire the driver quantum at the earliest opportunity after
         * normal publication. The real selector decides who runs. */
        for(unsigned i=0;i<=INTERACTIVE_QUANTUM && g_scheduler_cpus[1].current->id==driver.id;++i)
            class_tick();
        if(g_scheduler_cpus[1].current->id==trial.rows[CLASS_LOW].handle.id) {
            ++ran;
            normal_seen=READ(TRACE.refusals);
            class_tick();
            if(g_scheduler_cpus[1].current->id!=driver.id) schedule_voluntary();
        }
        if (g_scheduler_cpus[1].current==g_scheduler_cpus[1].idle) attempt();
        CHECK(g_scheduler_cpus[1].current->id==driver.id,"resume_driver");
    }
    return true;
}
static bool class_active(void) {return true;}
static void class_reject(unsigned n) {(void)n;CHECK(false,"fixture_failure");}
static void class_sleep(unsigned ms)
{
    CHECK(ms==2 && g_interactive_available==1 && g_class_excluded[1]==1 && TRACE.denial,
          "restricted_ready_high");
    schedule_voluntary();
    CHECK(TRACE.refusals==1 && TRACE.excluded==1 && TRACE.global==1 &&
          g_scheduler_cpus[1].current==g_scheduler_cpus[1].idle,"refused_normal_on_other_cpu");
    attempt();
    CHECK(g_scheduler_cpus[1].current->id==driver.id,"resume_after_denial");
}
static bool class_complete(unsigned first,unsigned limit)
{
    CHECK(first==CLASS_HOLDER && limit==CLASS_HIGH+1 && !TRACE.denial,"class_completion");
    signal_word(&serve);wait_flag(&joined);
    CHECK(!g_interactive_available && !g_class_excluded[1],"global_demand_satisfied");
    schedule_voluntary();
    CHECK(g_scheduler_cpus[1].current->id==trial.rows[CLASS_LOW].handle.id,"eventual_normal");
    if(!ran) normal_seen=READ(TRACE.refusals);
    return true;
}
#define create class_create
#define bit(i) (1u<<(i))
#define complete class_complete
#define reject class_reject
#define active class_active
#define timer_sleep class_sleep
#include "placement_driver.inc"
int main(void)
{
    mode="admission";
    initialize();
    for(unsigned i=0;i<HOST_CPUS;++i) areas[i].preempt_active=1;
    host_switch_observer=observe_switch;
    hierarchy();
    park(&tasks[NORMAL],0);
    TRACE.donor=0;TRACE.receiver=1;
    on(1);
    cpu_topology_mask_t mask=only(1);
    driver=restricted(TASK_CLASS_INTERACTIVE,&mask);
    attempt();
    CHECK(g_scheduler_cpus[1].current->id==driver.id,"driver_running");
    pthread_t peer;
    CHECK(!pthread_create(&peer,NULL,hold_class_cpu,NULL),"holder_started");
    wait_flag(&pinned);
    class_driver();
    finish_thread(peer);
    balance();unbind();
    printf("ADMISSION early=%u refused=%u normal=%u served=%u\n",ran,TRACE.refusals,normal_seen,joined);
    return normal_seen==1 && !ran ? 0 : 32;
}
