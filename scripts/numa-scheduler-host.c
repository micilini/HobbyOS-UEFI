/* Actual scheduler, locks, wake delivery and lifecycle through the existing
 * real-thread host. Only firmware and private physical stack backing are seams. */
#define HOBBYOS_NUMA_SCHED_HOST 1
#include "load-balance-host.c"
#undef main

static uint32_t cpu_nodes[4]={0,1,2,3};
static numa_range_t ranges[4];
static uint8_t distances[16]={10,31,47,60,29,10,39,52,43,23,10,34,61,42,27,10};
static numa_plan_t plan;
static uint32_t backing_node=2;
static bool mapping_missing;

bool kernel_stack_physical(uint64_t address,uint64_t bytes,uint64_t *physical)
{
    CHECK(!preempt_count() && host_if && bytes==HOBBYOS_KERNEL_STACK_SIZE,
          "hint_prepared_before_scheduler_locks");
    CHECK(address>=(uintptr_t)storage && address<(uintptr_t)(storage+8),"private_stack_provider");
    if (mapping_missing) return false;
    *physical=ranges[backing_node].first+0x1000;
    return true;
}
bool kernel_stack_test_acquire_node(uint32_t node,stack_handle_t *h,void **base)
{ CHECK(node<4,"bounded_backing_node");backing_node=node;return kernel_stack_acquire(h,base); }

static void topology_equal(void)
{
    for(unsigned i=0;i<4;++i) for(unsigned l=0;l<4;++l) {
        fixture_domains[i][l]=only(i);
        if(l>=CPU_TOPOLOGY_LLC)for(unsigned j=0;j<4;++j)task_mask_add(&fixture_domains[i][l],j);
    }
    publish_index();
}
static void prepare_numa(void)
{
    for(unsigned i=0;i<4;++i)ranges[i]=(numa_range_t){(i+1u)*0x100000u,(i+2u)*0x100000u,i};
    plan=(numa_plan_t){.source=NUMA_SRAT,.inputs={.cpus=4},.node_count=4,
         .cpu_nodes=cpu_nodes,.ranges=ranges,.range_count=4,.distances=distances};
    g_scheduler_numa=&plan;
}
static task_registry_reference_t subject(cpu_topology_mask_t *mask)
{
    task_handle_t h;
    task_create_options_t o={.name="numa",.task_class=TASK_CLASS_NORMAL,.flags=TASK_FLAG_SYSTEM,
        .affinity=mask,.test_numa_disable=scenario("disabled"),.test_numa_no_hint=scenario("no-hint")};
    CHECK(thread_create_ex_handle(entry,NULL,&o,&h),"numa_real_creation");
    return get_ref(h);
}
static void span_cases(void)
{
    uint64_t f=ranges[1].first;
    CHECK(placement_stack_node(&plan,f,16384)==1,"complete_stack_node");
    CHECK(placement_stack_node(&plan,ranges[1].end-4096,8192)==NUMA_NODE_NONE,"mixed_stack_refused");
    ranges[1].first+=4096;
    CHECK(placement_stack_node(&plan,f,16384)==NUMA_NODE_NONE,"hole_stack_refused");
    CHECK(placement_stack_node(&plan,UINT64_MAX-1023,4096)==NUMA_NODE_NONE,"overflow_stack_refused");
    CHECK(placement_stack_node(&plan,f,0)==NUMA_NODE_NONE,"empty_stack_refused");
    ranges[1].first=f;
    CHECK(placement_stack_node(&plan,0x900000,4096)==NUMA_NODE_NONE,"uncovered_stack_refused");
    CHECK(placement_stack_node(&plan,ranges[3].end-4096,8192)==NUMA_NODE_NONE,"partial_stack_refused");
    CHECK(placement_numa_better(&plan,1,1,2),"directed_local_distance");
    distances[1]=11;distances[4]=80;distances[9]=20;
    CHECK(placement_numa_better(&plan,1,0,2),"directed_not_transposed");
    distances[1]=255;
    CHECK(!placement_numa_better(&plan,1,0,2),"unreachable_not_preferred");
    CHECK(!placement_numa_better(&plan,4,0,2) && !placement_numa_better(&plan,1,4,2),"bounded_indices");
}
static void create_case(void)
{
    park(&tasks[NORMAL],0);
    cpu_topology_mask_t mask=only(1);task_mask_add(&mask,2);
    unsigned expected=2;
    if(scenario("creation-a"))backing_node=expected=1;
    if(scenario("disabled") || scenario("no-hint"))expected=1;
    if(scenario("absent")){plan.source=NUMA_COMPATIBILITY;expected=1;}
    if(scenario("single")){plan.node_count=1;expected=1;}
    if(scenario("mapping")){mapping_missing=true;expected=1;}
    if(scenario("affinity")){mask=only(1);expected=1;}
    if(scenario("offline")){host_irq_ready[2]=false;expected=1;}
    if(scenario("creator")){task_mask_add(&mask,0);expected=0;}
    if(scenario("tie")){distances[6]=distances[10];expected=1;}
    if(scenario("topology-priority")) {
        task_mask_add(&fixture_domains[0][CPU_TOPOLOGY_L2],1);publish_index();expected=1;
    }
    task_registry_reference_t r=subject(&mask);
    CHECK(r.task->runqueue_slot==expected,"creation_memory_tie");
    CHECK(r.task->memory_node_lifecycle==r.task->lifecycle_generation ||
        r.task->memory_node==NUMA_NODE_NONE,"lifetime_hint_bound");
    if(scenario("stale-hint")) {
        ++r.task->memory_node_lifecycle;
        irq_flags_t f=irq_save();
        CHECK(scheduler_creation_destination(r.task,0)==1,"stale_hint_ignored");irq_restore(f);
    }
    if(expected) {on(expected);attempt();CHECK(g_scheduler_cpus[expected].current==r.task &&
        r.task->on_cpu && r.task->last_cpu_slot==expected && r.task->schedule_count==1 &&
        g_scheduler_cpus[expected].apic_id==31+257*expected,"selected_actual_dispatch");}
    put_ref(&r);
}
static void wake_case(void)
{
    park(&tasks[NORMAL],0);
    cpu_topology_mask_t mask=only(1);task_mask_add(&mask,2);task_mask_add(&mask,3);
    unsigned expected=2;
    if(scenario("wake-a"))backing_node=expected=1;
    task_registry_reference_t r=subject(&mask);
    park(r.task,3);
    g_scheduler_cpus[1].idle_offer=g_scheduler_cpus[2].idle_offer=1;
    if(scenario("last")){g_scheduler_cpus[3].idle_offer=1;expected=3;}
    if(scenario("busy-local")){g_scheduler_cpus[2].idle_offer=0;expected=1;}
    if(scenario("wake-no-hint")){r.task->memory_node_lifecycle=0;expected=1;}
    if(scenario("wake-disabled")){r.task->test_numa_disable=1;expected=1;}
    if(scenario("wake-offline")){host_irq_ready[2]=false;expected=1;}
    wake(r.task);
    CHECK(r.task->wake_intent.destination_slot==expected && g_wake_stats.delivery_pins==1,
          "wake_memory_tie");
    host_drain(expected);
    CHECK(r.task->runqueue_slot==expected && r.task->state==TASK_READY &&
        r.task->wake_count==1 && !g_wake_stats.delivery_pins,"wake_exact_once");
    on(expected);attempt();
    CHECK(g_scheduler_cpus[expected].current==r.task && r.task->on_cpu &&
        r.task->current_cpu_slot==expected,"wake_actual_dispatch");
    put_ref(&r);
}
static void idle_remote(void)
{
    park(&tasks[NORMAL],0);
    cpu_topology_mask_t mask=only(1);task_mask_add(&mask,2);
    backing_node=1;task_registry_reference_t r=subject(&mask);
    CHECK(r.task->runqueue_slot==1,"idle_remote_origin");
    on(2);attempt();
    CHECK(g_scheduler_cpus[2].current==r.task && r.task->on_cpu &&
          r.task->memory_node==1 && r.task->current_cpu_slot==2,"idle_memory_never_vetoes_progress");
    put_ref(&r);
}
int main(int argc,char **argv)
{
    CHECK(argc==2,"one_numa_case");mode=argv[1];initialize();
    for(unsigned i=0;i<4;++i)areas[i].preempt_active=1;
    host_switch_observer=observe_switch;hierarchy();prepare_numa();
    if(scenario("periodic"))periodic();
    else {topology_equal();
        if(scenario("spans"))span_cases();
        else if(scenario("idle-remote"))idle_remote();
        else if(!strncmp(mode,"wake-",5) || scenario("last") || scenario("busy-local"))wake_case();
        else create_case();
    }
    balance();unbind();
    printf("NUMA_SCHEDULER_HOST PASS case=%s guest_boots=0\n",mode);
    return 0;
}
