/* Exercise the actual root event and callback paths with host scheduling. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/src/drivers/usb/xhci/usb_hotplug.c"
static unsigned checks, disables, configurations, scheduled;
static bool fail_schedule, fail_disable;
static void *last_cookie;
static xhci_port_regs_t ports[16];
xhci_controller_t xhci_driver[XHCI_CONTROLLER_LIMIT];
#define C(x) do{++checks;assert(x);}while(0)
void spinlock_init(spinlock_t *p){p->word=0;}
irq_flags_t spin_lock_irqsave(spinlock_t *p){C(!p->word);p->word=SPINLOCK_HELD;return 512;}
void spin_unlock_irqrestore(spinlock_t *p,irq_flags_t f){C(p->word&&f==512);p->word=0;}
uint64_t clock_monotonic_ns(void){return 1;}
int timers_add(uint64_t ms,timer_callback_t cb,void *ctx)
{(void)ms;(void)cb;C(!g_hp_lock[0].word);if(fail_schedule)return -1;++scheduled;last_cookie=ctx;return 0;}
int dpc_enqueue(dpc_callback_t cb,void *ctx)
{(void)cb;C(!g_hp_lock[0].word);if(fail_schedule)return -1;++scheduled;last_cookie=ctx;return 0;}
void console_write_debug(const char *s){(void)s;}
bool usb_hub_retire_tree(unsigned hc,usb_hub_retirement_t *tree)
{
 assert(hc==0);C(tree->count==1&&tree->slots[0]&&tree->generation[0]==7&&!g_hp_lock[0].word);
 ++disables;if(fail_disable)return false;tree->count=0;return true;
}
int xhci_configure_owned_root(unsigned hc, int port,int speed,uint64_t generation)
{ assert(hc == 0);(void)speed;C(!g_hp_lock[0].word);++configurations;return usb_hotplug_root_address(0, port+1,generation,1)?1:0;}
void usb_hub_disconnect_tree(unsigned hc,uint8_t slot,usb_hub_retirement_t *tree)
{
 assert(hc==0);C(slot&&!g_hp_lock[0].word);
 tree->count=1;tree->slots[0]=slot;tree->generation[0]=7;
}
int usb_hub_get_count(unsigned hc){ assert(hc == 0);return 0;}
void usb_hub_poll_all(unsigned hc){ assert(hc == 0);}
int main(void)
{
 xhci_driver[0].max_ports=16;xhci_driver[0].port_regs=ports;usb_hotplug_init(0);
 uint64_t generation;C(usb_hotplug_begin_root(0, 1,&generation));
 unsigned before=scheduled;usb_hotplug_handle_root_port_status(0, 1,3);C(scheduled==before);
 C(usb_hotplug_root_address(0, 1,generation,1));C(!usb_hotplug_root_address(0, 1,generation,2));
 C(usb_hotplug_finish_root(0, 1,generation,true));
 for(unsigned i=0;i<100;++i)usb_hotplug_handle_root_port_status(0, 1,3|(1u<<21));
 C(scheduled==before&&!disables&&!configurations&&g_port_ctx[0][1].owner.slot==1);
 usb_hotplug_handle_root_port_status(0, 1,0);C(!usb_hotplug_root_current(0, 1,generation));
 C(!disables&&g_port_ctx[0][1].retired_slot==1&&!usb_hotplug_begin_root(0,1,&generation));
 usb_hotplug_handle_root_port_status(0,1,3);
 C(!usb_hotplug_root_address(0,1,g_port_ctx[0][1].owner.generation,2));
 void *flap=last_cookie;usb_hotplug_handle_root_port_status(0,1,0);
 C(!disables&&g_port_ctx[0][1].retired_slot==1);before=scheduled;
 hp_timer_callback(flap);C(scheduled==before);
 ports[0].PortSC=3;usb_hotplug_handle_root_port_status(0, 1,3);void *old=last_cookie;
 hp_timer_callback(old);C(last_cookie!=old);void *work=last_cookie;
 hp_timer_callback(old);C(last_cookie==work);hp_fsm_run(work);C(disables==1);
 old=last_cookie;usb_hotplug_handle_root_port_status(0, 1,0);usb_hotplug_handle_root_port_status(0, 1,3);
 work=last_cookie;before=scheduled;hp_timer_callback(old);C(scheduled==before&&last_cookie==work);
 fail_schedule=true;hp_timer_callback(work);
 for(unsigned attempt=0;attempt<HP_RETRY_LIMIT;attempt++){
  C(usb_hotplug_has_pending(0)&&!g_poll_failed[0]);usb_hotplug_process_pending(0);
 }
 C(!usb_hotplug_has_pending(0));C(g_port_ctx[0][1].owner.phase==USB_ROOT_RETAINED);
 C(!g_port_ctx[0][1].readiness_active&&g_hp_active_enumerations[0]==0);
 fail_schedule=false;ports[15].PortSC=3;usb_hotplug_handle_root_port_status(0, 16,3);
 C(g_port_ctx[0][16].readiness_active);hp_timer_callback(last_cookie);hp_fsm_run(last_cookie);
 ports[15].PortSC=3;hp_timer_callback(last_cookie);hp_fsm_run(last_cookie);hp_fsm_run(last_cookie);
 C(configurations==1&&g_port_ctx[0][16].owner.phase==USB_ROOT_CONFIGURED);
 before=scheduled;usb_hotplug_handle_root_port_status(0, 0,3);usb_hotplug_handle_root_port_status(0, 17,3);C(scheduled==before);
 usb_hotplug_handle_root_port_status(0, 16,0);usb_hotplug_handle_root_port_status(0, 16,3);
 fail_disable=true;hp_timer_callback(last_cookie);hp_fsm_run(last_cookie);
 C(g_port_ctx[0][16].owner.phase==USB_ROOT_RETAINED&&g_port_ctx[0][16].retired_slot==1);
 C(!g_port_ctx[0][16].readiness_active&&g_hp_active_enumerations[0]==0);
 unsigned configured=configurations;before=scheduled;
 usb_hotplug_handle_root_port_status(0, 16,3);C(scheduled==before&&configurations==configured);
 void *poll=hp_cookie(0,0,g_poll_ticket[0]);C(poll&&!g_poll_failed[0]);
 hp_hub_poll_timer_cb(poll);work=last_cookie;before=scheduled;
 hp_hub_poll_timer_cb(poll);C(scheduled==before&&last_cookie==work);
 hp_hub_poll_dpc(work);C(g_poll_completions[0]==1);poll=last_cookie;before=scheduled;
 hp_hub_poll_dpc(work);C(g_poll_completions[0]==1&&scheduled==before&&last_cookie==poll);
 fail_schedule=true;hp_hub_poll_timer_cb(poll);
 for(unsigned attempt=0;attempt<HP_RETRY_LIMIT;attempt++){
  C(usb_hotplug_has_pending(0)&&!g_poll_failed[0]);usb_hotplug_process_pending(0);
 }
 C(!usb_hotplug_has_pending(0));
 C(g_poll_failed[0]&&!g_poll_ticket[0]);before=scheduled;hp_hub_poll_dpc(work);C(scheduled==before);
 usb_hotplug_readiness_snapshot_t readiness;C(usb_hotplug_readiness_snapshot(&readiness));
 C(readiness.failed&&readiness.active_enumerations==0&&readiness.poll_completions==1);
 printf("USB_HOTPLUG_HOST checks=%u status=PASS\n",checks);
}
