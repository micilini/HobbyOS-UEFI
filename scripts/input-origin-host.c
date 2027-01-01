/* The real HID decoder, FIFO and router. Single-threaded scheduler boundaries
 * place disconnection on both sides of dispatch and inside a blocked wait. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef QUEUE_UNIT
#define QUEUE_UNIT "../kernel/src/core/input_queue.c"
#endif
#ifndef ROUTER_UNIT
#define ROUTER_UNIT "../kernel/src/core/input_router.c"
#endif
#include QUEUE_UNIT
#include ROUTER_UNIT
#include "../kernel/src/drivers/keyboard.c"

static unsigned locks, waits, wakes;
static uint64_t old;
void spinlock_init(spinlock_t *l) { l->word = 0; }
irq_flags_t spin_lock_irqsave(spinlock_t *l)
{
    assert(!l->word);
    l->word = ++locks;
    return locks;
}
void spin_unlock(spinlock_t *l) { assert(locks && l->word == locks); l->word = 0; --locks; }
void irq_restore(irq_flags_t f) { assert(f == locks+1); }
void spin_unlock_irqrestore(spinlock_t *l, irq_flags_t f) { spin_unlock(l); irq_restore(f); }
void kpanic(const char *m) { fprintf(stderr,"%s\n",m); abort(); }
void serial_write_all(const char *s) { (void)s; abort(); }
void serial_write_hex64_all(uint64_t v) { (void)v; abort(); }
void serial_putc_all(char c) { (void)c; abort(); }
scheduler_wake_status_t scheduler_wake_one_waiter(wait_queue_t *w, task_wait_kind_t k,
                                                  uintptr_t obj, task_wake_reason_t reason)
{
    assert(k==TASK_WAIT_INPUT_QUEUE && reason==TASK_WAKE_SIGNAL);
    assert(w==&((input_queue_t *)obj)->waiters && ((input_queue_t *)obj)->lock.word);
    ++wakes;
    return waits ? SCHED_WAKE_WON : SCHED_WAKE_NO_MATCH;
}
bool scheduler_wait_admit(scheduler_wait_admission_t *a, uint32_t refs)
{ assert(!locks && refs==1); a->admitted=1; return true; }
scheduler_block_prepare_result_t scheduler_prepare_block_interruptible(
    wait_queue_t *w, task_state_t state, task_wait_kind_t k, uintptr_t obj,
    task_block_token_t *t, const scheduler_wait_admission_t *a)
{
    assert(w==&g_modal_queue.waiters && state==TASK_BLOCKED && k==TASK_WAIT_INPUT_QUEUE);
    assert(obj==(uintptr_t)&g_modal_queue && locks==1 && !g_modal_queue.count && t && a->admitted);
    assert(++waits<=2);
    return SCHED_BLOCK_PREPARED;
}
static input_event_t key(unsigned hc, uint64_t g)
{
    return (input_event_t){.source=INPUT_SOURCE_USB,.controller=hc,.slot=1,
            .generation=g,.type=INPUT_EVENT_CHAR,.value='A',.usage=4,.modifiers=2,.repeated=1};
}
task_wait_result_t scheduler_commit_block(task_block_token_t *t)
{
    assert(!locks && t);
    input_router_dispatch_event(key(waits==1 ? 0 : 1,old));
    if (waits==1) assert(keyboard_usb_detach(0,1,old));
    return TASK_WAIT_RESULT_OK;
}
static input_router_diagnostics_t snapshot(void)
{
    input_router_diagnostics_t d;
    uint64_t v=1;
    assert(input_router_diagnostics_snapshot(&d));
    assert(input_router_validate(&v) && !v);
    return d;
}
static void fifo(void)
{
    uint8_t down[8]={2,0,4}, up[8]={0};
    for (unsigned i=0;i<513;i++) {
        assert(keyboard_usb_report(0,1,old,down,i*2));
        assert(keyboard_usb_report(0,1,old,up,i*2+1));
    }
    keyboard_diagnostics_t k;
    input_queue_stats_t q;
    assert(keyboard_diagnostics_snapshot(&k) && k.usb_events==512 && k.usb_drops==1);
    assert(keyboard_input_queue_snapshot(&q) && q.count==512 && q.drops==1 && wakes==512);
    assert(keyboard_usb_detach(0,1,old));
    uint64_t fresh=keyboard_usb_attach(0,1);
    assert(fresh && fresh!=old);
    assert(input_queue_push(&g_keyboard_queue,key(0,old),1,3,NULL)==INPUT_QUEUE_PUSH_STALE);
    input_event_t out=input_event_char('!');
    assert(input_queue_try_pop(&g_keyboard_queue,&out)==INPUT_QUEUE_POP_EMPTY);
    assert(out.value=='!' && wakes==512);
    assert(keyboard_usb_report(0,1,fresh,down,1030));
    keyboard_usb_repeat(0,1530);
    for (unsigned i=0;i<2;++i) {
        assert(input_queue_try_pop(&g_keyboard_queue,&out)==INPUT_QUEUE_POP_OK);
        assert(out.generation==fresh && out.source==INPUT_SOURCE_USB && out.slot==1);
        assert(out.value=='A' && out.usage==4 && out.modifiers==2 && out.repeated==i);
    }
    assert(keyboard_input_queue_snapshot(&q) && q.stale_pushes==1 && q.stale_pops==512);
    assert(q.pops==2 && q.pushes==514 && q.max_depth==512 && q.drops==1 && !q.phantom_empty_wakes);
}
static void route(bool modal)
{
    if (modal) assert(input_router_begin_modal(NULL));
    input_event_t expired=key(0,old), live=key(1,old);
    input_router_dispatch_event(expired);
    input_router_dispatch_event(live);
    assert(keyboard_usb_detach(0,1,old));
    assert(keyboard_usb_attach(0,1)>old);
    input_router_dispatch_event(expired);
    input_queue_entry_t e;
    input_queue_t *q=modal?&g_modal_queue:&g_default_queue;
    assert(input_queue_try_pop_entry(q,&e)==INPUT_QUEUE_POP_OK);
    assert(e.event.controller==1 && !memcmp(&e.event,&live,sizeof(live)));
    assert(e.destination==(modal?INPUT_DEST_MODAL:INPUT_DEST_DEFAULT));
    assert(e.queue_sequence==2 && e.route_generation==(modal?2u:1u));
    assert(input_queue_try_pop_entry(q,&e)==INPUT_QUEUE_POP_EMPTY);
    input_router_diagnostics_t d=snapshot();
    assert(d.stale_sources==1 && d.dispatch_sequence==3 && d.dispatched==2 && wakes==2);
    input_queue_stats_t stats=modal?d.modal_queue:d.default_queue;
    assert(stats.stale_pushes==1 && stats.stale_pops==1 && stats.pops==1 && !stats.count);
}
static void pressure(void)
{
    input_router_transition_result_t cut;
    for (int i=0;i<129;i++) input_router_dispatch_event(key(0,old));
    assert(input_router_begin_modal(&cut) && cut.default_drained==128 && cut.generation==2);
    for (int i=0;i<131;i++) input_router_dispatch_event(key(1,old));
    assert(input_router_end_modal(&cut) && cut.modal_drained==128 && cut.generation==3);
    input_event_t out;
    assert(!input_router_default_try_pop(&out) && !input_router_modal_try_pop(&out));
    input_router_diagnostics_t d=snapshot();
    assert(d.default_drops==1 && d.modal_drops==3 && wakes==256);
    assert(d.default_queue.drops==1 && d.modal_queue.drops==3 && d.dispatch_sequence==260);
    assert(d.typed_ahead_default_dropped==128 && d.modal_tail_dropped==128);
    assert(!d.stale_sources && d.dispatched==256);
}
static void blocked(void)
{
    assert(input_router_begin_modal(NULL));
    input_queue_entry_t e;
    assert(input_router_modal_wait_entry(&e)==INPUT_QUEUE_POP_OK);
    assert(waits==2 && e.event.controller==1 && e.queue_sequence==2);
    input_queue_stats_t q=snapshot().modal_queue;
    assert(q.stale_pops==1 && q.pops==1 && q.wake_wins==2 && !q.phantom_empty_wakes);
}
static void malformed(void)
{
    input_event_t bad[]={ {.type=2}, {.slot=1}, {.source=INPUT_SOURCE_USB,.generation=1},
        {.source=INPUT_SOURCE_USB,.slot=1}, {.source=INPUT_SOURCE_USB,.slot=64,.generation=1},
        {.source=INPUT_SOURCE_PS2,.generation=2}, {.source=3}, {.repeated=2}, key(4,1) };
    for (unsigned i=0;i<sizeof(bad)/sizeof(*bad);++i) input_router_dispatch_event(bad[i]);
    input_router_dispatch_event((input_event_t){.source=INPUT_SOURCE_PS2,.generation=1,.value='s'});
    input_router_dispatch_event(input_event_special(KEY_SPECIAL_HOME));
    input_event_t e;
    assert(input_router_default_try_pop(&e) && e.source==INPUT_SOURCE_PS2 && e.value=='s');
    assert(input_router_default_try_pop(&e) && e.source==INPUT_SOURCE_SYNTHETIC && e.value==KEY_SPECIAL_HOME);
    assert(snapshot().invalid==9 && wakes==2);
}
int main(int argc,char **argv)
{
    assert(argc==2);
    keyboard_init();
    input_router_init();
    old=keyboard_usb_attach(0,1);
    assert(old && old==keyboard_usb_attach(1,1));
    if (!strcmp(argv[1],"fifo")) fifo();
    else if (!strcmp(argv[1],"default")) route(false);
    else if (!strcmp(argv[1],"modal")) route(true);
    else if (!strcmp(argv[1],"pressure")) pressure();
    else if (!strcmp(argv[1],"blocked")) blocked();
    else if (!strcmp(argv[1],"malformed")) malformed();
    else abort();
    input_queue_validation_t result;
    assert(keyboard_input_queue_validate(&result) && result.valid && !locks);
    printf("INPUT_ORIGIN case=%s wakes=%u waits=%u PASS\n",argv[1],wakes,waits);
    return 0;
}
