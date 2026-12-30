/* Exercise the same selector, boot index, lifetime and actual queue locks.
 * Only domain copies, privileged boundaries and storage come from the host. */
#define _GNU_SOURCE
#include "../kernel/src/core/scheduler_runqueue.h"
static scheduler_runqueue_result_t observed_entry(scheduler_runqueue_t *,bool,
                                                  scheduler_runqueue_guard_t *);
#define scheduler_runqueue_enter observed_entry
#define HOBBYOS_LOAD_BALANCE_HOST 1
#include "idle-pull-host.c"
#undef scheduler_runqueue_enter
#undef main

static cpu_topology_result_t query_status[CPU_TOPOLOGY_DOMAIN_COUNT];
static cpu_topology_mask_t fixture_domains[HOST_CPUS][CPU_TOPOLOGY_DOMAIN_COUNT];
static unsigned reads;
static _Thread_local bool recording;
static unsigned receiver_busy, donor_busy;
static pthread_t receiver_holder;
static bool donor_result;

/* Release a real holder only after the real try has returned BUSY.
 * Never synthesize the result or alter the lock or the sample. */
static scheduler_runqueue_result_t observed_entry(scheduler_runqueue_t *queue,bool try_only,
                                                  scheduler_runqueue_guard_t *guard)
{
    scheduler_runqueue_result_t result=scheduler_runqueue_enter(queue,try_only,guard);
    if (!recording || result!=SCHED_RUNQ_BUSY) return result;
    CHECK(try_only && !host_if && !preempt_count(),"refusal_try_scope");
    if (queue==&g_scheduler_cpus[TARGET].runqueue) {
        ++receiver_busy;
        if (scenario("transient-local")) {
            signal_word(&release_holder);
            finish_thread(receiver_holder);
        }
    } else if (queue==&g_scheduler_cpus[0].runqueue) ++donor_busy;
    else CHECK(false,"unexpected_queue_holder");
    return result;
}

static void *donor_trial(void *unused)
{
    (void)unused;
    bind(0);
    donor_result=scheduler_load_refuse(scheduler_task_identity(&tasks[NORMAL]));
    unbind();
    return NULL;
}

static void refusal_trial(scheduler_balance_t *state)
{
    balance_trace_t *trace=&g_balance_trace;
    trace->donor=0;
    trace->receiver=TARGET;
    uint32_t due=state->due;
    pthread_t donor;
    bool permanent=scenario("permanent-local");
    bool local=permanent || scenario("transient-local");
    if (local) {
        CHECK(!pthread_create(&receiver_holder,NULL,queue_holder,(void *)(uintptr_t)TARGET),
              "hold_receiver");
        wait_flag(&ready);
    }
    CHECK(!pthread_create(&donor,NULL,donor_trial,NULL),"hold_donor");
    preempt_disable();
    recording=true;
    bool ok=scheduler_load_contend();
    recording=false;
    finish_thread(donor);
    if (permanent || (local && !receiver_busy)) {
        signal_word(&release_holder);
        finish_thread(receiver_holder);
    }
    CHECK(trace->busy && trace->before_due==due && due && due==state->due &&
          trace->after_due==due && trace->generation && trace->generation==trace->preserved &&
          trace->refs && trace->refs==trace->remaining && !preempt_count() && host_if &&
          !trace->moves && !g_scheduler_cpus[TARGET].runqueue.moved_in,"preserve_refusal_state");
    CHECK(receiver_busy==(permanent ? 32u : (unsigned)local) &&
          trace->local_busy==receiver_busy,"receiver_refusal_budget");
    CHECK(donor_busy==(unsigned)!permanent && trace->samples==receiver_busy+donor_busy &&
          trace->busy_slot==(permanent ? TARGET : 0),"first_busy_donor_required");
    CHECK(ok==!permanent && donor_result==!permanent,"receiver_busy_is_not_donor");
}

cpu_topology_result_t cpu_topology_domain(uint32_t slot,cpu_topology_domain_t level,
                                        cpu_topology_mask_t *out)
{
    CHECK(slot<HOST_CPUS && level<CPU_TOPOLOGY_DOMAIN_COUNT && out,"bounded_domain_query");
    ++reads;
    cpu_topology_result_t result=query_status[level];
    if (result==CPU_TOPOLOGY_OK || result==CPU_TOPOLOGY_FALLBACK)
        *out=fixture_domains[slot][level];
    return result;
}

static void publish_index(void)
{
    for (unsigned i=0;i<HOST_CPUS;++i) placement_read(&g_placement[i],i);
    for (unsigned i=0;i<HOST_CPUS;++i) placement_order(g_placement,i,HOST_CPUS);
}

static cpu_topology_mask_t only(unsigned slot)
{
    cpu_topology_mask_t mask={0};
    CHECK(task_mask_add(&mask,slot),"mask_slot");
    return mask;
}

static void hierarchy(void)
{
    for (unsigned i=0;i<HOST_CPUS;++i) {
        areas[i].apic_id=g_cpus[i].apic_id=g_scheduler_cpus[i].apic_id=31+257*i;
        for (unsigned level=0;level<CPU_TOPOLOGY_DOMAIN_COUNT;++level) {
            cpu_topology_mask_t *mask=&fixture_domains[i][level];
            *mask=only(i);
            task_mask_add(mask,3-i);
            if (level>=CPU_TOPOLOGY_LLC)
                for (unsigned j=0;j<HOST_CPUS;++j) task_mask_add(mask,j);
        }
    }
    publish_index();
    CHECK(reads==HOST_CPUS*CPU_TOPOLOGY_DOMAIN_COUNT,"read_boot_domains_once");
}

static task_handle_t restricted(int cls,const cpu_topology_mask_t *mask)
{
    task_handle_t h;
    task_create_options_t opts={.name="permitted",.task_class=cls,.flags=TASK_FLAG_SYSTEM,
                                .affinity=mask};
    CHECK(thread_create_ex_handle(entry,NULL,&opts,&h) && h.id && h.lifecycle_generation,
          "production_creation");
    return h;
}

static task_registry_reference_t get_ref(task_handle_t h)
{
    task_registry_reference_t r;
    CHECK(task_registry_get(h,&r)==TASK_REGISTRY_OK,"exact_subject_reference");
    return r;
}

static void put_ref(task_registry_reference_t *r)
{
    CHECK(task_registry_put(r)==TASK_REGISTRY_OK,"release_subject_reference");
}

static void rejected(void)
{
    task_registry_stats_t a,b;
    CHECK(task_registry_stats(&a)==TASK_REGISTRY_OK,"count_before_refusal");
    cpu_topology_mask_t mask={0};
    if (scenario("empty")) { /* explicit empty */ }
    else if (scenario("tail")) mask.words[CPU_TOPOLOGY_MASK_WORDS-1u]=UINT64_C(1)<<63;
    else if (scenario("beyond")) mask=only(HOST_CPUS);
    else { mask=only(3);host_irq_ready[3]=false; }
    task_create_options_t opts={.task_class=TASK_CLASS_NORMAL,.affinity=&mask};
    task_handle_t h={11,12};
    CHECK(!thread_create_ex_handle(entry,NULL,&opts,&h) && !h.id && !h.lifecycle_generation &&
          task_registry_stats(&b)==TASK_REGISTRY_OK && a.publications==b.publications &&
          a.count==b.count && a.generation==b.generation && !allocated,"invalid_before_allocation");
    task_affinity_t max;
    mask=only(0);
    mask.words[CPU_TOPOLOGY_MASK_WORDS-1]|=UINT64_C(1)<<63;
    CHECK(!task_affinity_copy(&max,&mask,HOST_CPUS),"reject_high_word_padding");
    mask=only(HOBBYOS_MAX_CPUS-1u);
    CHECK(!task_mask_add(&mask,HOBBYOS_MAX_CPUS) &&
          task_affinity_copy(&max,&mask,HOBBYOS_MAX_CPUS) &&
          task_affinity_allows(&max,HOBBYOS_MAX_CPUS-1u) &&
          !task_affinity_allows(&max,HOBBYOS_MAX_CPUS),"representation_edge");
}

static void initial(void)
{
    park(&tasks[NORMAL],0);
    if (scenario("boot")) {
        g_scheduler_boot_state=SCHEDULER_BOOT_GLOBAL_READY;
        for (unsigned i=1;i<HOST_CPUS;++i)
            g_scheduler_cpus[i].online=g_scheduler_cpus[i].irq_preemption_enabled=host_irq_ready[i]=0;
        task_handle_t h=restricted(TASK_CLASS_NORMAL,NULL);
        task_registry_reference_t ref=get_ref(h);
        CHECK(!ref.task->affinity.restricted && ref.task->runqueue_slot==0,
              "default_is_not_a_readiness_snapshot");
        g_scheduler_boot_state=SCHEDULER_BOOT_STARTED;
        g_scheduler_cpus[TARGET].online=1;
        CHECK(!scheduler_eligible(ref.task,TARGET),"online_is_not_irq_ready");
        g_scheduler_cpus[TARGET].irq_preemption_enabled=1;
        CHECK(!scheduler_eligible(ref.task,TARGET),"handoff_precedes_release");
        host_irq_ready[TARGET]=true;
        CHECK(scheduler_eligible(ref.task,TARGET),"default_expands_with_admission");
        on(TARGET);attempt();
        CHECK(g_scheduler_cpus[TARGET].current==ref.task && ref.task->schedule_count==1,
              "newly_admitted_dispatch");
        put_ref(&ref);
        return;
    }
    cpu_topology_mask_t mask=only(1);
    if (scenario("subset")) task_mask_add(&mask,3);
    task_handle_t h=restricted(TASK_CLASS_NORMAL,&mask);
    mask=only(TARGET);
    task_registry_reference_t r=get_ref(h);
    CHECK(r.task->runqueue_slot==1 && !r.task->test_cpu_plus_one &&
          !scheduler_eligible(r.task,0) && !scheduler_eligible(r.task,TARGET) &&
          scheduler_eligible(r.task,1) && scheduler_eligible(r.task,3)==scenario("subset"),
          "copied_mask_and_first_membership");
    on(TARGET);
    irq_flags_t flags=irq_save();
    scheduler_dispatch_t dispatch={.idle_pull=1};uint32_t budget=13;
    CHECK(scheduler_select_dispatch(TARGET,false,false,&budget,&dispatch) &&
          dispatch.idle_observation && dispatch.outcome==PROBE_INELIGIBLE && budget==4,
          "ineligible_is_distinct_from_empty");
    scheduler_dispatch_abort(&dispatch);
    irq_restore(flags);
    attempt();
    CHECK(sleeps==1 && !switches[TARGET] && !areas[TARGET].need_resched,"unusable_head_no_dispatch");
    unsigned dest=scenario("subset") ? 3u : 1u;
    on(dest);attempt();
    CHECK(g_scheduler_cpus[dest].current==r.task && r.task->runqueue_slot==dest &&
          r.task->on_cpu && r.task->last_cpu_slot==dest && r.task->current_cpu_slot==dest &&
          r.task->schedule_count==1 && g_scheduler_cpus[dest].apic_id==31+257*dest,
          "sparse_identity_assignment");
    put_ref(&r);
}

static void topology(void)
{
    const scheduler_placement_t *m=&g_placement[2];
    CHECK(m->count==4 && m->order[0]==2 && m->order[1]==1 && m->order[2]==3 &&
          m->order[3]==0 && m->level[1]==CPU_TOPOLOGY_SMT && m->level[3]==CPU_TOPOLOGY_LLC,
          "near_before_circular_with_no_duplicates");
    for (unsigned level=0;level<4;++level) {
        CHECK(g_placement[2].status[level]==CPU_TOPOLOGY_OK,"qualified_copy");
        query_status[level]=CPU_TOPOLOGY_UNAVAILABLE;
        publish_index();
        CHECK(m->level[1]==level+1 && !task_mask_has(&m->domains[level],1),
              "refusal_discards_old_bits");
    }
    query_status[0]=CPU_TOPOLOGY_NOT_READY;
    query_status[1]=CPU_TOPOLOGY_INVALID;
    query_status[3]=CPU_TOPOLOGY_FALLBACK;
    publish_index();
    CHECK(m->order[1]==3 && m->order[2]==0 && m->order[3]==1 &&
          m->status[3]==CPU_TOPOLOGY_FALLBACK && !task_mask_has(&m->domains[3],1) &&
          m->level[1]==PLACEMENT_DISTANT,"synthetic_never_cache_authority");
}

static void near_idle(void)
{
    on(1);task_handle_t h=create(TASK_CLASS_NORMAL);on(TARGET);attempt();
    CHECK(g_scheduler_cpus[TARGET].current->id==h.id && tasks[NORMAL].state==TASK_READY &&
          hints==6 && switches[TARGET]==1 && !sleeps && !areas[TARGET].need_resched,
          "closer_actual_queue_precedes_distant_fifo");
}

static void restricted_demand(void)
{
    park(&tasks[NORMAL],0);
    cpu_topology_mask_t zero=only(0),one=only(1);
    on(1);
    task_handle_t normal=restricted(TASK_CLASS_NORMAL,&one);
    task_handle_t high=restricted(TASK_CLASS_INTERACTIVE,&zero);
    CHECK(g_interactive_available==1 && g_class_excluded[1]==1 &&
          host_ipi_submissions[0]==1 && !host_ipi_submissions[1] &&
          !host_ipi_submissions[2] && !host_ipi_submissions[3] &&
          scheduler_class_due(&g_scheduler_cpus[0]) && !scheduler_class_due(&g_scheduler_cpus[1]),
          "only_permitted_service");
    attempt();
    CHECK(!switches[1] && g_scheduler_cpus[1].current==g_scheduler_cpus[1].idle &&
          g_interactive_available==1 && !g_interactive_assigned &&
          g_scheduler_cpus[1].runqueue.normal_count==1 && host_ipi_submissions[0]==1,
          "global_demand_survives_ineligible_preview");
    on(0);receive_notice();
    CHECK(g_scheduler_cpus[0].current->id==high.id && !g_interactive_available &&
          !g_class_excluded[1] && !g_scheduler_cpus[0].received_ticks,"allowed_interrupt_assignment");
    on(1);attempt();
    CHECK(g_scheduler_cpus[1].current->id==normal.id,"normal_after_assignment");
}

static void prefer(void)
{
    park(&tasks[NORMAL],0);
    cpu_topology_mask_t mask=only(1);
    task_mask_add(&mask,2);
    task_mask_add(&mask,3);
    task_registry_reference_t r=get_ref(restricted(TASK_CLASS_NORMAL,&mask));
    task_t *t=r.task;
    unsigned expected=1;
    park(t,2);
    g_scheduler_cpus[1].idle_offer=g_scheduler_cpus[3].idle_offer=1;
    if (scenario("package")) {
        query_status[2]=CPU_TOPOLOGY_UNAVAILABLE;publish_index();
        g_scheduler_cpus[1].idle_offer=0;expected=3;
    } else if (scenario("last")) {
        g_scheduler_cpus[2].idle_offer=1;expected=2;
    } else if (scenario("prohibited")) {
        park(t,0);expected=3;
    } else if (scenario("fallback")) {
        for (unsigned i=0;i<4;++i) query_status[i]=CPU_TOPOLOGY_FALLBACK;
        publish_index();expected=2;
    } else if (scenario("refused")) {
        for (unsigned i=1;i<4;++i) host_irq_ready[i]=false;
        uint64_t generation=t->wait_generation;
        CHECK(scheduler_wake_task_by_identity(t->id,t->lifecycle_generation,generation,
              TASK_WAKE_SIGNAL)==SCHED_WAKE_REFUSED && !t->wake_count && !t->wake_reason &&
              t->wait_active && t->wait_generation==generation && !g_wake_stats.delivery_pins &&
              !g_wake_stats.winners && g_wake_stats.refused==1,"no_target_retains_wait");
        host_irq_ready[1]=true;
    }
    wake(t);
    CHECK(t->wake_intent.destination_slot==expected && t->wake_intent.stage==TASK_WAKE_INTENT_REMOTE &&
          g_wake_stats.delivery_pins==1 && remote_wake_pending(&g_scheduler_cpus[expected].inbox),
          "permitted_preference_before_publication");
    g_scheduler_cpus[expected].idle_offer=0;g_scheduler_cpus[2].idle_offer=1;
    if (scenario("redirect")) {
        on(2);
        scheduler_task_transaction_t tr=scheduler_wake_enter(t,false);
        CHECK(!scheduler_wake_publish_locked(t,2) && t->state==TASK_BLOCKED &&
              t->wake_intent.stage==TASK_WAKE_INTENT_REMOTE && g_wake_stats.delivery_pins==1 &&
              !g_scheduler_cpus[2].runqueue.normal_count,"reject_changed_destination_before_insertion");
        scheduler_task_leave(&tr);
        on(0);
    }
    host_drain(expected);
    CHECK(t->runqueue_slot==expected && t->queue_membership==TASK_QUEUE_RUNQ_NORMAL &&
          t->state==TASK_READY && !g_wake_stats.delivery_pins && t->wake_count==1 &&
          !remote_wake_pending(&g_scheduler_cpus[expected].inbox),"immutable_destination_one_pin");
    put_ref(&r);
}

static void rates(void)
{
    scheduler_balance_t state={0};
    const uint64_t origin=1000000000;
    balance_mark(&state,origin);
    for (unsigned d=0;d<5;++d) {
        uint64_t at=origin+(UINT64_C(4000000)<<d);
        balance_mark(&state,at-1);
        CHECK(!(state.due&(1u<<d)),"not_due_before_interval");
        balance_mark(&state,at);
        CHECK(state.due&(1u<<d),"due_at_interval");
        balance_settle(&state,BALANCE_BUSY);
        CHECK(state.due&(1u<<d),"busy_retains_due");
        balance_settle(&state,BALANCE_STALE);
        CHECK(state.due&(1u<<d),"stale_retains_due");
        balance_settle(&state,BALANCE_QUIET);
        balance_mark(&state,0);balance_mark(&state,at-1);
        CHECK(!state.due && state.last==at,"clock_cannot_move_backward");
    }
    scheduler_placement_t *map=&g_placement[0];
    CHECK(map->order[1]==3 && map->group[1]==map->group[2],"two_peer_group");
    state.due=31;
    for (unsigned i=1;i<HOST_CPUS;++i) {
        state.sample[i].handle.id=i;
        state.sample[i].load=4;
    }
    state.sample[1].total=7;state.sample[1].capacity=2;
    state.sample[3].total=4;state.sample[3].capacity=1;
    CHECK(balance_select(&state,map)==3,"larger_total_is_not_higher_density");
    state.sample[1].total=8;
    CHECK(balance_select(&state,map)==3,"tie_prefers_near");
    state.sample[1].total=9;state.sample[2].load=5;
    CHECK(balance_select(&state,map)==2,"densest_group_heaviest_member");
}

static scheduler_balance_result_t service(void)
{
    scheduler_cpu_state_t *cpu=&g_scheduler_cpus[TARGET];
    bool pending=areas[TARGET].need_resched;
    uint64_t before=cpu->charged_ticks;
    irq_flags_t f=irq_save();
    attempting=true;
    scheduler_balance_result_t result=scheduler_balance_service(cpu);
    attempting=false;
    balance_settle(&g_balance[TARGET],result);
    CHECK(!preempt_count() && !g_lock_graph.count[TARGET] && pending==areas[TARGET].need_resched &&
          before==cpu->charged_ticks,"periodic_no_debt_or_guard_leak");
    irq_restore(f);
    return result;
}

static void *registry_observer(void *unused)
{
    (void)unused;
    bind(1);
    task_registry_guard_t guard=scheduler_registry_enter();
    signal_word(&ready);
    wait_flag(&release_holder);
    scheduler_registry_leave(&guard);
    unbind();
    return NULL;
}

static void periodic_cut(task_handle_t current,scheduler_balance_t *state)
{
    task_registry_reference_t refs[]={get_ref(current),get_ref(scheduler_task_identity(&tasks[NORMAL]))};
    scheduler_observation_context_t context={0};
    uint64_t generation=refs[1].task->runqueue_generation;
    CHECK(scheduler_cut_begin(refs,2,&context)==TASK_OBSERVE_OK,"real_common_cut");
    pthread_t owner;
    CHECK(!pthread_create(&owner,NULL,registry_observer,NULL),"start_registry_reader");
    wait_flag(&ready);
    uint32_t due=state->due;
    CHECK(service()==BALANCE_BUSY && state->due==due &&
          refs[1].task->runqueue_generation==generation && !g_scheduler_cpus[TARGET].runqueue.moved_in &&
          !g_task_observation_cut.saved[0].ready && !g_task_observation_cut.saved[1].ready,
          "periodic_registry_refuses_before_mutation");
    signal_word(&release_holder);
    finish_thread(owner);
    CHECK(service()==BALANCE_MOVED && !state->due && refs[1].task->runqueue_slot==TARGET &&
          refs[1].task->runqueue_generation==generation+1 && g_task_observation_cut.saved[0].ready &&
          g_task_observation_cut.saved[1].ready,"periodic_saves_both_rows");
    task_observation_row_t a,b;
    CHECK(scheduler_cut_copy(&refs[0],&a,&context)==TASK_OBSERVE_OK &&
          scheduler_cut_copy(&refs[1],&b,&context)==TASK_OBSERVE_OK &&
          a.revision==context.sequence && b.revision==context.sequence &&
          a.value.on_cpu && a.value.current_cpu_slot==TARGET && b.value.runqueue_slot==0 &&
          b.value.runqueue_generation==generation && !b.value.on_cpu && b.value.state==TASK_READY &&
          scheduler_cut_end(&context)==TASK_OBSERVE_OK,"periodic_returns_original_membership");
    put_ref(&refs[1]);put_ref(&refs[0]);
}

static void periodic(void)
{
    cpu_topology_mask_t pin=only(TARGET);
    task_handle_t h=restricted(TASK_CLASS_NORMAL,&pin);
    on(TARGET);attempt();
    CHECK(g_scheduler_cpus[TARGET].current->id==h.id && g_scheduler_cpus[0].current==&tasks[RUNNER],
          "both_cpus_are_occupied");
    on(0);
    for (unsigned i=0;i<4;++i) create(TASK_CLASS_NORMAL);
    on(TARGET);
    scheduler_balance_t *state=&g_balance[TARGET];
    uint64_t epoch=UINT64_C(1000000000);
    balance_mark(state,epoch);
    balance_mark(state,epoch+4000000);
    CHECK(service()==BALANCE_QUIET && !g_scheduler_cpus[TARGET].runqueue.moved_in,
          "distant_donor_waits_for_domain");
    balance_mark(state,epoch+16000000);
    if (scenario("donor-only") || scenario("transient-local") || scenario("permanent-local")) {
        refusal_trial(state);
        return;
    }
    if (scenario("busy-registry")) {periodic_cut(h,state);return;}
    if (scenario("stale")) {
        irq_flags_t f=irq_save();
        CHECK(scheduler_balance_sample(&g_scheduler_cpus[TARGET],state,&g_placement[TARGET]),
              "advisory_cut");
        irq_restore(f);
        on(0);create(TASK_CLASS_NORMAL);on(TARGET);
        f=irq_save();
        CHECK(scheduler_balance_move(&g_scheduler_cpus[TARGET],state,0)==BALANCE_STALE &&
              state->due && !g_scheduler_cpus[TARGET].runqueue.moved_in,"changed_generation_no_move");
        irq_restore(f);return;
    }
    if (scenario("busy-task") || scenario("busy-queue") || scenario("busy-coord")) {
        void *(*fn)(void *)=scenario("busy-task") ? holder :
            scenario("busy-queue") ? queue_holder : coordination_holder;
        pthread_t thread;
        CHECK(!pthread_create(&thread,NULL,fn,fn==holder ? &tasks[NORMAL] : NULL),"start_real_owner");
        wait_flag(&ready);
        CHECK(service()==BALANCE_BUSY && state->due && !g_scheduler_cpus[TARGET].runqueue.moved_in &&
              !tasks[NORMAL].reservation_sequence,"blocked_before_periodic_commit");
        signal_word(&release_holder);finish_thread(thread);
    }
    CHECK(service()==BALANCE_MOVED && !state->due && switches[TARGET]==1 &&
          tasks[NORMAL].state==TASK_READY && tasks[NORMAL].runqueue_slot==TARGET &&
          g_scheduler_cpus[TARGET].runqueue.moved_in==1 &&
          g_scheduler_cpus[0].runqueue.moved_out==1,"periodic_busy_pull_without_dispatch");
    balance_mark(state,epoch+32000000);
    CHECK(service()==BALANCE_MOVED,"second_busy_pull");
    for (unsigned i=3;i<11;++i) {
        balance_mark(state,epoch+i*UINT64_C(16000000));
        CHECK(service()==BALANCE_QUIET && g_scheduler_cpus[TARGET].runqueue.moved_in==2,
              "one_unit_gap_stays_stable");
    }
    on(0);create(TASK_CLASS_NORMAL);on(TARGET);
    balance_mark(state,epoch+UINT64_C(176000000));
    CHECK(service()==BALANCE_MOVED && g_scheduler_cpus[TARGET].runqueue.moved_in==3 &&
          g_scheduler_cpus[0].runqueue.normal_count==3 &&
          g_scheduler_cpus[TARGET].runqueue.normal_count==3 &&
          !g_scheduler_cpus[TARGET].received_ticks && switches[TARGET]==1,
          "new_excess_reopens_service");
}

static void membership(void)
{
    cpu_topology_mask_t mask=only(0);
    task_handle_t h=restricted(TASK_CLASS_NORMAL,&mask);
    task_registry_reference_t r=get_ref(h);
    uint64_t g=r.task->runqueue_generation;
    on(TARGET);
    irq_flags_t f=irq_save();
    task_state_guard_t t;
    OK(task_state_enter(r.task,h,false,&t));
    scheduler_runqueue_t *a=&g_scheduler_cpus[0].runqueue,*b=&g_scheduler_cpus[TARGET].runqueue;
    scheduler_runqueue_pair_t pair;
    CHECK(scheduler_runqueue_pair_enter(b,a,false,&pair)==SCHED_RUNQ_OK,"pair_owned");
    CHECK(scheduler_runqueue_reserve(a,&r,TARGET,1)==SCHED_RUNQ_MEMBER &&
          !a->reserved_count && !r.task->reservation_sequence,"forbidden_reservation");
    CHECK(scheduler_runqueue_move(a,b,r.task)==SCHED_RUNQ_MEMBER &&
          !a->moved_out && !b->moved_in && r.task->runqueue_slot==0 &&
          g==r.task->runqueue_generation,"forbidden_move");
    scheduler_selection_t select={0};
    CHECK(scheduler_selection_begin(&select,scheduler_task_identity(&tasks[TARGET]),
              TARGET,areas[TARGET].apic_id,r.task,SCHED_SELECT_NORMAL)==SCHED_SELECT_INVALID &&
          !select.active,"forbidden_assignment");
    CHECK(scheduler_runqueue_pair_leave(&pair)==SCHED_RUNQ_OK,"release_pair");
    OK(task_state_leave(&t));irq_restore(f);put_ref(&r);
}

static void delivery(void)
{
    park(&tasks[NORMAL],0);
    cpu_topology_mask_t mask=only(TARGET);
    task_registry_reference_t a=get_ref(restricted(TASK_CLASS_NORMAL,&mask));
    task_registry_reference_t b=get_ref(restricted(TASK_CLASS_NORMAL,&mask));
    park(a.task,0);park(b.task,1);
    wake(a.task);wake(b.task);
    scheduler_cpu_state_t *dst=&g_scheduler_cpus[TARGET];
    CHECK(host_ipi_submissions[TARGET]==1 && dst->notification.outstanding &&
          a.task->wake_intent.destination_slot==TARGET && b.task->wake_intent.destination_slot==TARGET &&
          a.task->wake_intent.cell_generation!=b.task->wake_intent.cell_generation &&
          g_wake_stats.delivery_pins==2,"two_distinct_obligations_one_edge");
    on(TARGET);receive_notice();
    CHECK(!g_wake_stats.delivery_pins && g_wake_stats.ready==2 &&
          !remote_wake_pending(&dst->inbox) && !dst->notification.outstanding &&
          dst->notification.published==2 && dst->notification.coalesced==1 &&
          dst->notification.submitted==1 && dst->notification.received==1 &&
          dst->notification.decided==2 && dst->notification.decisions==1 && !dst->notification.due &&
          !dst->received_ticks && switches[TARGET]==1 && dst->runqueue.normal_count==1 &&
          a.task->runqueue_slot==TARGET && b.task->runqueue_slot==TARGET,
          "one_ack_two_insertions_without_tick");
    put_ref(&a);put_ref(&b);
}

static void watch_reuse(void)
{
    balance_trace_t *trace=&g_balance_trace;
    balance_wake_t prior={.owner={41,43},.wait=47,.cell=53,.consumed=53,
        .last=1,.waker=2,.target=3,.level=2,.offered=1,.published=3,.deliveries=1};
    trace->wake[0]=prior;
    trace->wake[1]=prior;
    trace->moves=7;
    task_handle_t next={59,61};
    scheduler_load_watch(2,next);
    balance_wake_t *row=&trace->wake[1];
    CHECK(trace->wake_index==2 && row->owner.id==next.id &&
          row->owner.lifecycle_generation==next.lifecycle_generation,
          "new_wake_observation_owner");
    CHECK(!row->wait && !row->cell && !row->consumed && !row->last && !row->waker &&
          !row->target && !row->level && !row->offered && !row->published && !row->deliveries,
          "new_wake_observation_has_no_prior_counters");
    CHECK(!memcmp(&trace->wake[0],&prior,sizeof(prior)) && trace->moves==7,
          "wake_observation_preserves_other_trials");
    row->wait=71;row->cell=73;row->consumed=73;row->deliveries=1;
    balance_wake_t completed=*row;
    scheduler_load_watch(0,TASK_HANDLE_INVALID);
    CHECK(!trace->wake_index && !memcmp(row,&completed,sizeof(completed)),
          "disarmed_wake_observation_retains_result");
}

#ifdef HOBBYOS_NUMA_SCHED_HOST
#define main inherited_load_balance_main
#endif
int main(int argc,char **argv)
{
    CHECK(argc==2,"single_trial");mode=argv[1];initialize();
    for (unsigned i=0;i<HOST_CPUS;++i) areas[i].preempt_active=1;
    host_switch_observer=observe_switch;
    hierarchy();
    if (scenario("empty") || scenario("tail") || scenario("beyond") ||
        scenario("offline")) rejected();
    else if (scenario("boot") || scenario("singleton") || scenario("subset")) initial();
    else if (scenario("topology")) topology();
    else if (scenario("nearest")) near_idle();
    else if (scenario("restricted")) restricted_demand();
    else if (scenario("cache") || scenario("package") || scenario("last") ||
             scenario("fallback") || scenario("refused") || scenario("redirect") ||
             scenario("prohibited")) prefer();
    else if (scenario("rates")) rates();
    else if (scenario("membership")) membership();
    else if (scenario("delivery")) delivery();
    else if (scenario("watch-reuse")) watch_reuse();
    else if (scenario("donor-only") || scenario("transient-local") || scenario("permanent-local") ||
             scenario("periodic") || scenario("busy-task") || scenario("busy-queue") ||
             scenario("busy-coord") || scenario("busy-registry") || scenario("stale")) periodic();
    else CHECK(false,"unknown_trial");
    balance();unbind();
    printf("LOAD_BALANCE_HOST PASS case=%s guest_boots=0\n",mode);
    return 0;
}
