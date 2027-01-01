/* Production units with GS, IF, MMIO, scheduler outcomes and allocator
 * boundaries. The separate lifetime executable links the actual scheduler. */
#include "per-cpu-host-boundary.c"
#include <string.h>
#include "../kernel/src/core/preempt.h"
#ifndef TIMER_CORE
#define TIMER_CORE "../kernel/src/core/timers.c"
#endif
#ifndef TIMER_DRIVER
#define TIMER_DRIVER "../kernel/src/drivers/timer.c"
#endif
#include TIMER_CORE
#include TIMER_DRIVER
#include "../kernel/src/drivers/usb/xhci/usb_hotplug.c"

#define REQUIRE(expr,reason) do { if (!(expr)) { \
    fprintf(stderr,"TIMER_ASSERT %s\n",reason); abort(); } } while (0)
enum { BSP=3, FIRST=7, SECOND=19 };
static cpu_local_t areas[HOBBYOS_MAX_CPUS];
static bool ready[HOBBYOS_MAX_CPUS], services, quiescent=true;
static _Thread_local bool enabled=true, bad_apic, migrate;
static _Thread_local cpu_slot_t here=BSP;
static uint64_t now=1000;
static unsigned shell, usb, repeat, allocations, frees, pins, releases, wakes, attempts;
static bool refuse, recycle, exhausted, stale;
static timer_node_t reused;
static irq_bootstrap_state_t phase=IRQ_BOOTSTRAP_HPET_CLOCKSOURCE_VERIFIED;
static timer_handle_t saved;
static pthread_barrier_t gate;

irq_flags_t irq_save(void) { irq_flags_t f=enabled?512:0;enabled=false;return f; }
void irq_restore(irq_flags_t flags) { enabled=!!(flags&512); }
bool irq_is_enabled(void) { return enabled; }
bool cpu_local_current_slot(cpu_slot_t *out)
{
    REQUIRE(!enabled || preempt_count(),"stable_cpu_capture");
    *out=here;
    return here<HOBBYOS_MAX_CPUS && areas[here].bound;
}
const cpu_local_t *cpu_local_remote(cpu_slot_t slot)
{ return slot<HOBBYOS_MAX_CPUS && areas[slot].self ? &areas[slot] : NULL; }
bool cpu_local_prepare_timers(cpu_slot_t slot,struct cpu_timer_state *base)
{
    if (!cpu_local_remote(slot) || areas[slot].timers || !base) return false;
    areas[slot].timers=base;
    return true;
}
cpu_slot_t smp_bsp_cpu_slot(void) { return BSP; }
uint32_t lapic_get_id(void) { return areas[here].apic_id+bad_apic; }
bool irq_bootstrap_cpu_irq_ready(cpu_slot_t slot)
{ return slot<HOBBYOS_MAX_CPUS && ready[slot]; }
irq_bootstrap_state_t irq_bootstrap_state(void) { return phase; }
bool irq_bootstrap_services_are_ready(void) { return services; }
bool scheduler_is_started(void) { return true; }
bool hpet_timer0_is_quiescent(void) { return quiescent; }
bool hpet_runtime_snapshot(hpet_runtime_snapshot_t *out)
{ *out=(hpet_runtime_snapshot_t){.main_counter_enabled=1,.timer0_interrupt_enabled=!quiescent};return true; }
bool irq_bootstrap_snapshot(irq_bootstrap_snapshot_t *out)
{
    *out=(irq_bootstrap_snapshot_t){.bsp_lapic_probe_passed=1,
        .hpet_clocksource_verified=1,.hpet_timer0_quiescent=1};
    return true;
}
uint64_t clock_monotonic_ms(void) { return now; }
uint64_t clock_monotonic_ns(void) { return now*1000000u; }
void serial_write_all(const char *s) { (void)s; }
void console_write_debug(const char *s) { (void)s; }
void shell_on_tick(void) { REQUIRE(here==BSP && !enabled,"global_shell_owner");++shell; }
void xhci_poll_events(void) { REQUIRE(here==BSP && !enabled,"global_usb_owner");++usb; }
void xhci_kbd_repeat_poll(void) { REQUIRE(here==BSP && !enabled,"global_keyboard_owner");++repeat; }
void *kmalloc(size_t size)
{
    REQUIRE(!preempt_count() && size==sizeof(timer_node_t),"private_storage_before_lock");
    if (migrate) {
        REQUIRE(enabled,"migration_window_precedes_mask");
        here=SECOND;
        migrate=false;
    }
    if (exhausted) return NULL;
    __atomic_add_fetch(&allocations,1,__ATOMIC_RELAXED);
    return recycle ? &reused : malloc(size);
}
void kfree(void *node)
{
    REQUIRE(!preempt_count() && node,"unlocked_free");
    __atomic_add_fetch(&frees,1,__ATOMIC_RELAXED);
    if (node!=&reused) free(node);
}
bool scheduler_task_timer_ref_acquire_by_identity(task_id_t id,uint64_t life,uint64_t wait)
{
    REQUIRE(!enabled && preempt_count()==1 && id==17 && life==91 && wait==8,
            "acquire_below_timer_lock");
    ++attempts;
    if (refuse) return false;
    ++pins;
    return true;
}
bool scheduler_task_timer_ref_release_by_identity(task_id_t id,uint64_t life,uint64_t wait)
{
    REQUIRE(!preempt_count() && id==17 && life==91 && wait==8 && pins,"exact_unlocked_release");
    --pins;++releases;
    return true;
}
scheduler_wake_status_t scheduler_wake_task_by_identity(task_id_t id,uint64_t life,
    uint64_t wait,task_wake_reason_t reason)
{
    REQUIRE(!enabled && !preempt_count() && pins==1 && id==17 && life==91 && wait==8 &&
            reason==TASK_WAKE_TIMEOUT,"unlocked_pinned_wake");
    REQUIRE(timers_cancel(saved)==TIMER_CANCEL_ALREADY_CLAIMED,"wake_inflight");
    ++wakes;
    return stale?SCHED_WAKE_NO_MATCH:SCHED_WAKE_WON;
}

static void scope(bool initial)
{ REQUIRE(enabled==initial && !preempt_count(),"restore_if_and_preemption"); }
static void area(cpu_slot_t slot,uint32_t apic)
{
    areas[slot]=(cpu_local_t){.self=&areas[slot],.apic_id=apic,.slot=slot,.bound=(slot==BSP)};
    ready[slot]=(slot==BSP);
}
static void setup(bool up)
{
    area(BSP,203);
    if (!up) { area(FIRST,0x403);area(SECOND,5); }
    timer_init();
    timers_init();
    if (!up) {
        REQUIRE(areas[FIRST].timers && areas[SECOND].timers &&
                areas[FIRST].timers!=areas[SECOND].timers,"prepare_before_ap_entry");
        areas[FIRST].bound=areas[SECOND].bound=true;
        ready[FIRST]=ready[SECOND]=true;
    }
}
static void step(cpu_slot_t owner,uint64_t time)
{
    here=owner;
    irq_flags_t f=irq_save();
    REQUIRE(timers_poll_at(owner,time)==TIMER_POLL_COMPLETE,"owner_poll");
    scope(false);
    irq_restore(f);
}
static timer_stats_t stats(void) { timer_stats_t s;timers_get_stats(&s);return s; }
static unsigned calls;
static void counted(void *arg)
{
    REQUIRE(!enabled && !preempt_count() && here==(uintptr_t)arg,"unlocked_owner_callback");
    ++calls;
}
static timer_handle_t arm(uint64_t delay,timer_callback_t callback,void *ctx)
{
    bool initial=enabled;
    timer_handle_t h;
    REQUIRE(timers_add_callback(delay,callback,ctx,&h),"valid_arm");
    scope(initial);
    REQUIRE(timers_handle_owner(h)==here,"immutable_owner");
    return h;
}
static void refused(void)
{
    timer_handle_t h={11,22};
    bool initial=enabled;
    REQUIRE(!timers_add_callback(1,counted,NULL,&h) && !h.id && !h.generation,"no_partial_callback");
    scope(initial);
}
static void membership(void)
{
    here=FIRST;
    ready[FIRST]=false;
    refused();
    REQUIRE(stats().armed==0 && !calls,"no_bsp_forward");
    ready[FIRST]=true;
    bad_apic=true;refused();bad_apic=false;
    cpu_local_t *a=&areas[FIRST];
    a->timers=areas[SECOND].timers;refused();a->timers=&g_timer_bases[FIRST];
    a->bound=0;refused();a->bound=1;
    here=0;refused();
    here=BSP;migrate=true;
    saved=arm(1,counted,(void *)SECOND);
    REQUIRE(!migrate && here==SECOND && timers_handle_owner(saved)==SECOND,"post_allocation_publication");
    REQUIRE(timers_poll_at(SECOND,now+1)==TIMER_POLL_INVALID,"unmasked_poll");
    irq_flags_t f=irq_save();
    REQUIRE(timers_poll_at(BSP,now+1)==TIMER_POLL_INVALID,"foreign_poll");
    irq_restore(f);
    step(BSP,now+1);step(FIRST,now+1);
    REQUIRE(!calls && stats().pending==1,"independent_pending");
    step(SECOND,now+1);
    REQUIRE(calls==1 && !stats().pending,"dispatch_after_migration");
}
static void limits(void)
{
    for (uint64_t tag=1; tag<=HOBBYOS_MAX_CPUS; ++tag) {
        timer_handle_t handle={(UINT64_C(1)<<16)|tag,(tag<<48)|1};
        REQUIRE(timers_handle_owner(handle)==tag-1,"all_owner_tags");
        handle.generation^=UINT64_C(1)<<48;
        REQUIRE(timers_handle_owner(handle)==CPU_SLOT_INVALID,"mismatched_owner_tags");
    }
    timer_base_t *b=&g_timer_bases[BSP];
    uint64_t beyond=HOBBYOS_MAX_CPUS+1u;
    REQUIRE(timers_handle_owner((timer_handle_t){(UINT64_C(1)<<16)|beyond,(beyond<<48)|1})
            ==CPU_SLOT_INVALID,"beyond_last_owner");
    timer_handle_t h={1,2};
    REQUIRE(!timers_add_callback(0,NULL,NULL,&h) && !h.id && !h.generation,"invalid_callback");
    exhausted=true;refused();exhausted=false;
    REQUIRE(stats().alloc_failures==1,"allocation_refusal");
    now=UINT64_MAX;refused();
    b->next_id=TIMER_SERIAL_MAX;b->next_generation=TIMER_SERIAL_MAX;
    saved=arm(0,counted,(void *)BSP);
    REQUIRE(saved.id>>16==TIMER_SERIAL_MAX && (saved.generation&TIMER_SERIAL_MAX)==TIMER_SERIAL_MAX,
            "last_identity_usable");
    step(BSP,now);
    now=1900;
    b->next_generation=2;refused();
    b->next_id=2;b->next_generation=TIMER_SERIAL_MAX+1;refused();
    b->next_id=0;b->next_generation=2;refused();
    b->next_id=2;b->next_generation=0;refused();
    REQUIRE(calls==1 && stats().armed==1 && stats().dispatched==1,"exhaustion_no_wrap");
}
static void stale_address(void)
{
    recycle=true;
    timer_handle_t old=arm(1,counted,(void *)BSP);
    REQUIRE(timers_cancel(old)==TIMER_CANCELLED,"first_cancel");
    timer_handle_t fresh=arm(1,counted,(void *)BSP);
    REQUIRE(reused.handle.id==fresh.id && old.id!=fresh.id,"address_recycled");
    here=SECOND;
    REQUIRE(timers_cancel(old)==TIMER_CANCEL_NOT_FOUND &&
            timers_cancel((timer_handle_t){fresh.id,old.generation})==TIMER_CANCEL_NOT_FOUND,
            "stale_generation");
    REQUIRE(timers_cancel((timer_handle_t){0})==TIMER_CANCEL_INVALID &&
            timers_cancel((timer_handle_t){fresh.id,0})==TIMER_CANCEL_INVALID &&
            timers_cancel((timer_handle_t){fresh.id,fresh.generation^(UINT64_C(1)<<48)})==TIMER_CANCEL_INVALID &&
            timers_cancel((timer_handle_t){65537,(UINT64_C(1)<<48)+1})==TIMER_CANCEL_INVALID,
            "invalid_owner_tag");
    step(BSP,now+1);
    REQUIRE(calls==1 && timers_cancel(fresh)==TIMER_CANCEL_NOT_FOUND,"new_context_untouched");
}
static uint32_t order[64];
static void ordered(void *value)
{
    REQUIRE(!enabled && !preempt_count() && calls<64,"callback_scope");
    order[calls++]=(uintptr_t)value;
}
static void deadlines(void)
{
    arm(19,ordered,(void *)4);arm(4,ordered,(void *)2);
    arm(0,ordered,(void *)1);arm(4,ordered,(void *)3);
    step(BSP,now);step(BSP,now+3);
    REQUIRE(calls==1 && order[0]==1 && stats().pending==3,"zero_and_future");
    step(BSP,now+4);step(BSP,now+4);step(BSP,now+18);
    REQUIRE(calls==3 && order[1]==2 && order[2]==3,"stable_tie");
    step(BSP,now+19);
    REQUIRE(calls==4 && order[3]==4,"future_head");
}
static void budget(void)
{
    timer_handle_t h[17];
    for (uintptr_t i=0;i<17;++i) h[i]=arm(0,ordered,(void *)i);
    step(BSP,now);
    timer_stats_t s=stats();
    REQUIRE(calls==1 && s.claimed==8 && s.pending==9 && s.claimed_now==7 &&
            s.dispatched==1,"bounded_claims");
    REQUIRE(order[0]==0,"old_claim_precedes_arrivals");
    here=SECOND;
    REQUIRE(timers_cancel(h[7])==TIMER_CANCEL_ALREADY_CLAIMED,"claimed_not_detachable");
    for (uintptr_t i=1;i<34;++i) {
        here=BSP;
        if (i<=17) arm(0,ordered,(void *)(i+16));
        step(BSP,now);
        REQUIRE(calls==i+1 && order[i]==i,"old_claim_precedes_arrivals");
    }
}

static timer_handle_t other;
static void renewal(void *arg)
{
    REQUIRE(!enabled && !preempt_count() && arg==&saved,"reentry_unlocked");
    REQUIRE(timers_cancel(saved)==TIMER_CANCEL_ALREADY_CLAIMED,"self_not_quiescent");
    REQUIRE(timers_cancel(other)==TIMER_CANCELLED,"remove_pending_sibling");
    arm(0,counted,(void *)FIRST);
    REQUIRE(!calls,"no_nested_dispatch");
}
static void reentry(void)
{
    here=FIRST;
    other=arm(9,counted,(void *)FIRST);
    saved=arm(0,renewal,&saved);
    step(FIRST,now);
    REQUIRE(timers_cancel(saved)==TIMER_CANCEL_NOT_FOUND,"self_complete");
    step(FIRST,now);step(FIRST,now+20);
    REQUIRE(calls==1 && stats().dispatched==2 && stats().cancelled==1,"rearm_exactly_once");
}
static void reference(void)
{
    REQUIRE(!timers_arm_task_wake(1,0,91,8,TASK_WAKE_TIMEOUT,&saved) &&
            !timers_arm_task_wake(1,17,91,0,TASK_WAKE_TIMEOUT,&saved) &&
            !timers_arm_task_wake(1,17,0,8,TASK_WAKE_TIMEOUT,&saved) &&
            !timers_arm_task_wake(1,17,91,8,TASK_WAKE_NONE,&saved) && !allocations,
            "invalid_wait_identity");
    here=SECOND;refuse=true;
    REQUIRE(!timers_arm_task_wake(1,17,91,8,TASK_WAKE_TIMEOUT,&saved) &&
            !saved.id && !saved.generation && attempts==1 && !pins &&
            allocations==frees && !stats().armed,"pin_denied_before_publication");
    refuse=false;
    irq_flags_t f=irq_save();
    REQUIRE(timers_arm_task_wake(0,17,91,8,TASK_WAKE_TIMEOUT,&saved) && pins,"pinned_dispatch");
    scope(false);
    stale=true;
    REQUIRE(timers_poll_at(SECOND,now)==TIMER_POLL_COMPLETE,"stale_poll");
    scope(false);
    REQUIRE(!pins && wakes==1 && releases==1 && stats().stale_task_wakes==1,"stale_releases");
    stale=false;
    REQUIRE(timers_arm_task_wake(0,17,91,8,TASK_WAKE_TIMEOUT,&saved) && pins,"fresh_dispatch");
    step(SECOND,now);scope(false);
    irq_restore(f);
    timer_stats_t s=stats();
    REQUIRE(!pins && wakes==2 && releases==2 && s.stale_task_wakes==1 &&
            s.task_refs_acquired==s.task_refs_released && s.task_refs_acquired==2,"fresh_releases");
}

static void rendezvous(void)
{
    int r=pthread_barrier_wait(&gate);
    REQUIRE(!r || r==PTHREAD_BARRIER_SERIAL_THREAD,"rendezvous");
}
static pthread_t start(void *(*work)(void *),cpu_slot_t actor)
{
    pthread_t peer;
    REQUIRE(!pthread_create(&peer,NULL,work,(void *)(uintptr_t)actor),"launch");
    return peer;
}
static void join(pthread_t peer) { REQUIRE(!pthread_join(peer,NULL),"join"); }
static timer_cancel_result_t outcome[HOBBYOS_MAX_CPUS];
static void *cancel(void *arg)
{
    here=(uintptr_t)arg;
    rendezvous();
    outcome[here]=timers_cancel(saved);
    scope(true);
    return NULL;
}
static void removers(void)
{
    REQUIRE(timers_arm_task_wake(3,17,91,8,TASK_WAKE_TIMEOUT,&saved),"arm_before_two_removers");
    pthread_t a=start(cancel,FIRST),b=start(cancel,SECOND);
    join(a);join(b);
    REQUIRE((outcome[FIRST]==TIMER_CANCELLED && outcome[SECOND]==TIMER_CANCEL_NOT_FOUND) ||
            (outcome[SECOND]==TIMER_CANCELLED && outcome[FIRST]==TIMER_CANCEL_NOT_FOUND),
            "unique_winner");
    step(BSP,now+3);
    REQUIRE(!pins && !wakes && releases==1 && frees==1 && stats().cancelled==1 &&
            stats().duplicate_cancel==1,"one_cancel_release");
}
static void *hold(void *arg)
{
    here=(uintptr_t)arg;
    timer_base_t *b=&g_timer_bases[FIRST];
    irq_flags_t f=spin_lock_irqsave(&b->lock);
    rendezvous();
    rendezvous();
    spin_unlock_irqrestore(&b->lock,f);
    scope(true);
    return NULL;
}
static void independent(void)
{
    here=FIRST;
    arm(0,counted,(void *)FIRST);
    pthread_t peer=start(hold,BSP);
    rendezvous();
    irq_flags_t f=irq_save();
    REQUIRE(timers_poll_at(FIRST,now)==TIMER_POLL_BUSY && !calls,"busy_retains_due");
    scope(false);irq_restore(f);
    here=SECOND;
    arm(0,counted,(void *)SECOND);
    step(SECOND,now);
    REQUIRE(calls==1,"independent_callback");
    rendezvous();join(peer);
    step(FIRST,now);
    REQUIRE(calls==2 && stats().claimed==2,"busy_recovered");
}

static timer_handle_t active[HOBBYOS_MAX_CPUS];
static uint32_t entries;
static timer_cancel_result_t in_flight[HOBBYOS_MAX_CPUS], wrong[HOBBYOS_MAX_CPUS];
static void parallel(void *arg)
{
    cpu_slot_t peer=(uintptr_t)arg;
    REQUIRE(peer!=here && !enabled && !preempt_count(),"parallel_callback_scope");
    __atomic_add_fetch(&entries,1,__ATOMIC_RELEASE);
    rendezvous();
    REQUIRE(__atomic_load_n(&entries,__ATOMIC_ACQUIRE)==2,"parallel_entry");
    in_flight[here]=timers_cancel(active[peer]);
    timer_handle_t forged=active[peer];++forged.generation;
    wrong[here]=timers_cancel(forged);
    rendezvous();
}
static void *dispatch(void *arg)
{
    step((uintptr_t)arg,now);
    scope(true);
    return NULL;
}
static void simultaneous(void)
{
    here=FIRST;active[FIRST]=arm(0,parallel,(void *)SECOND);
    here=SECOND;active[SECOND]=arm(0,parallel,(void *)FIRST);
    pthread_t peer=start(dispatch,FIRST);
    step(SECOND,now);
    join(peer);
    REQUIRE(in_flight[FIRST]==TIMER_CANCEL_ALREADY_CLAIMED &&
            in_flight[SECOND]==TIMER_CANCEL_ALREADY_CLAIMED,"remote_inflight");
    REQUIRE(wrong[FIRST]==TIMER_CANCEL_NOT_FOUND && wrong[SECOND]==TIMER_CANCEL_NOT_FOUND,
            "inflight_generation");
    REQUIRE(entries==2 && timers_cancel(active[FIRST])==TIMER_CANCEL_NOT_FOUND &&
            stats().dispatched==2 && frees==2,"parallel_completion");
}

xhci_controller_t xhci_driver[XHCI_CONTROLLER_LIMIT];
static uint32_t work;
static bool hub;
static void *cookie;
int dpc_enqueue(dpc_callback_t cb,void *ctx)
{
    REQUIRE(!enabled && !preempt_count() && ctx!=cookie &&
            cb==(hub?hp_hub_poll_dpc:hp_fsm_run),"unlocked_dpc_successor");
    __atomic_add_fetch(&work,1,__ATOMIC_RELAXED);
    return 0;
}
bool usb_hub_retire_tree(unsigned hc, usb_hub_retirement_t *tree) { (void)hc; (void)tree;abort(); }
int xhci_configure_owned_root(unsigned hc, int p,int s,uint64_t g) { (void)hc; (void)p;(void)s;(void)g;abort(); }
void usb_hub_disconnect_tree(unsigned hc, uint8_t slot, usb_hub_retirement_t *tree)
{ (void)hc; (void)slot; (void)tree;abort(); }
int usb_hub_get_count(unsigned hc) { (void)hc; abort(); }
void usb_hub_poll_all(unsigned hc) { (void)hc; abort(); }
static void usb_callback(void *ctx)
{
    REQUIRE(!enabled && !preempt_count() && ctx==cookie,"usb_cookie");
    rendezvous();
    (hub?hp_hub_poll_timer_cb:hp_timer_callback)(ctx);
    rendezvous();
}
static void usb_race(void)
{
    xhci_driver[0].max_ports=16;
    usb_hotplug_init(0);
    uint64_t generation;
    REQUIRE(usb_hotplug_begin_root(0, 1,&generation),"root_generation");
    hp_schedule(0, 1,generation,100);
    /* Capture the actual two immutable timer cookies without running a DPC. */
    timer_base_t *b=&g_timer_bases[BSP];
    for (int i=0;i<2;++i) {
        hub=!!i;
        timer_node_t *node=list_first_entry(&b->pending,timer_node_t,node);
        cookie=node->ctx;
        REQUIRE(node->callback==(hub?hp_hub_poll_timer_cb:hp_timer_callback) &&
                timers_cancel(node->handle)==TIMER_CANCELLED,"capture_usb_cookie");
        here=FIRST;arm(0,usb_callback,cookie);
        here=SECOND;arm(0,usb_callback,cookie);
        pthread_t peer=start(dispatch,FIRST);
        step(SECOND,now);
        join(peer);
        REQUIRE(work==(unsigned)i+1 && !g_poll_failed[0] &&
                (hub ? g_poll_ticket[0]!=0 : g_port_ctx[0][1].pending_ticket!=0),"one_usb_successor");
    }
}
/* The timer fixture uses sparse scheduler IDs. Represent its one or three
 * bound CPUs in a dense RCU set with the same physical APIC identities.
 * Drive a real period through the actual clockevent entry. */
static bool tick_in_irq;
static rcu_head_t after_ticks;
static unsigned completed_after_ticks;

bool rcu_local_identity(uint32_t *slot,uint32_t *apic,bool *interrupt)
{
    cpu_slot_t current;
    if (!cpu_local_current_slot(&current)) return false;
    *slot=current==BSP ? 0 : current==FIRST ? 1 : 2;
    *apic=areas[current].apic_id;
    *interrupt=tick_in_irq;
    return current==BSP || current==FIRST || current==SECOND;
}
uint64_t rcu_time(void) { return clock_monotonic_ns(); }
void rcu_notify(void) { abort(); }
void rcu_warn(uint64_t epoch,uint64_t age,const smp_mask_t *pending)
{ (void)epoch;(void)age;(void)pending;abort(); }

static void complete_tick_period(rcu_head_t *head)
{
    REQUIRE(head==&after_ticks && enabled && !preempt_count(),"rcu_tick_callback");
    ++completed_after_ticks;
}

static void check_pending(uint32_t mask)
{
    rcu_snapshot_t view;
    REQUIRE(rcu_snapshot(&view) && view.announced==1 && !view.completed &&
            view.pending==mask && !completed_after_ticks,"rcu_tick_owner");
}

static void tick(cpu_slot_t slot,uint64_t ms)
{
    irq_flags_t f=irq_save();
    tick_in_irq=true;
    timer_clockevent_on_lapic_tick(slot,ms*1000000u);
    tick_in_irq=false;
    scope(false);
    irq_restore(f);
}
static void clockevent(bool up)
{
    REQUIRE(!timer_clockevent_configure_bsp_lapic(BSP,1000),"setup_if_guard");
    irq_flags_t f=irq_save();
    REQUIRE(!timer_clockevent_configure_bsp_lapic(SECOND,1000) &&
            !timer_clockevent_configure_bsp_lapic(BSP,999) &&
            timer_clockevent_configure_bsp_lapic(BSP,1000) &&
            !timer_clockevent_configure_bsp_lapic(BSP,1000),"bsp_period_once");
    quiescent=false;
    REQUIRE(!timer_clockevent_activate(),"hpet_guard");
    quiescent=true;
    REQUIRE(timer_clockevent_activate() && !timer_clockevent_activate(),"activation_once");
    irq_restore(f);
    here=BSP;
    uint32_t apics[]={areas[BSP].apic_id,areas[FIRST].apic_id,areas[SECOND].apic_id};
    rcu_reservation_t token;
    REQUIRE(rcu_start(apics,up ? 1 : 3) &&
            rcu_reserve(&after_ticks,complete_tick_period,&token)==RCU_OK &&
            rcu_publish(&token)==RCU_OK && rcu_dispatch()==RCU_DELAY,"rcu_tick_announcement");
    check_pending(up ? 1 : 7);
    arm(0,counted,(void *)BSP);
    tick(BSP,now);
    REQUIRE(!usb && !repeat && !shell && calls==1,"local_before_services");
    check_pending(up ? 0 : 6);
    services=true;
    if (!up) {
        here=FIRST;arm(0,counted,(void *)FIRST);
        ready[FIRST]=false;tick(FIRST,now+10);
        REQUIRE(calls==1 && !g_local_events[FIRST].counters.ticks && !g_clockevent.identity_failures,
                "probe_does_not_poll");
        check_pending(6);
        ready[FIRST]=true;tick(FIRST,now+10);
        rcu_snapshot_t after_first;
        REQUIRE(rcu_snapshot(&after_first),"rcu_first_sample");
        here=SECOND;tick(SECOND,now+10);
        REQUIRE(calls==2 && g_clockevent.total_ticks==1 && !usb && !repeat && !shell &&
                !g_clockevent.non_bsp_attempts,"local_without_global");
        REQUIRE(after_first.pending==4,"rcu_first_ack");
        check_pending(0);
    }
    here=BSP;
    REQUIRE(rcu_dispatch()==RCU_PARK && completed_after_ticks==1,"rcu_tick_completion");
    tick(BSP,now+10);
    REQUIRE(usb==1 && shell==1 && repeat==1 && g_clockevent.total_ticks==2 &&
            g_clockevent.deferred_polls==1 && timer_clockevent_validate(),"global_once");
    quiescent=false;
    REQUIRE(!timer_clockevent_validate(),"hpet_validation");
    quiescent=true;
    tick(BSP,now+9);
    REQUIRE(g_clockevent.timestamp_regressions==1 && g_clockevent.total_ticks==2 &&
            !timer_clockevent_validate(),"clock_regression");
    tick(SECOND,now+11);bad_apic=true;tick(BSP,now+11);bad_apic=false;
    REQUIRE(g_clockevent.identity_failures==2 && g_clockevent.total_ticks==2,"physical_guard");
}

int main(int argc,char **argv)
{
    REQUIRE(argc==2,"one_case");
    REQUIRE(!pthread_barrier_init(&gate,NULL,2),"barrier");
    bool up=!strcmp(argv[1],"up");
    setup(up);
#define CASE(name) if (!strcmp(argv[1],#name)) name(); else
    CASE(membership) CASE(limits) CASE(stale_address) CASE(deadlines)
    CASE(budget) CASE(reentry) CASE(reference) CASE(removers)
    CASE(independent) CASE(simultaneous) CASE(usb_race)
    if (up || !strcmp(argv[1],"clockevent")) clockevent(up);
    else REQUIRE(false,"unknown_case");
#undef CASE
    scope(true);
    REQUIRE(timers_validate() && !stats().pending && !stats().claimed_now &&
            !pins && allocations==frees,"no_residue");
    REQUIRE(!pthread_barrier_destroy(&gate),"destroy");
    printf("TIMER_BASE_HOST PASS guest_boots=0 case=%s arms=%u frees=%u\n",argv[1],allocations,frees);
    return 0;
}
