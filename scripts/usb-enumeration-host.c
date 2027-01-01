/* Actual enumeration/parser functions with explicit device/command substitutes. */
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include "../kernel/src/drivers/usb/xhci/xhci.h"
#include "../kernel/src/drivers/usb/xhci/xhci_dma.h"
#ifndef EXPECT_LEGACY_ENUMERATION
#include "../kernel/src/drivers/usb/xhci/xhci_slot_pages.h"
#endif
#include "../kernel/src/drivers/usb/xhci/usb_hotplug.h"
#include "../kernel/src/core/spinlock.h"
#include "../kernel/src/graphics/console.h"

xhci_controller_t xhci_driver[XHCI_CONTROLLER_LIMIT];
static unsigned controller;
static spinlock_t g_ep0_lock[XHCI_CONTROLLER_LIMIT];
#ifndef EXPECT_LEGACY_ENUMERATION
static spinlock_t g_xhci_event_lock[XHCI_CONTROLLER_LIMIT];
static unsigned fences;
static uint64_t keyboard_binding[XHCI_CONTROLLER_LIMIT][64];
#endif
static _Alignas(4096) unsigned char dma[32][8192];
static xhci_cap_regs_t cap;
static uint32_t op[sizeof(xhci_op_regs_t)/sizeof(uint32_t)];
static uint64_t dcbaa[64];
static unsigned allocations, enables, configured, queued, released, publications, cases;
static unsigned char descriptor[64];
static uint16_t descriptor_length;
static void *descriptor_copy;
static bool attached, stale_after_descriptor, descriptor_failure, endpoint_failure;
#ifndef EXPECT_LEGACY_ENUMERATION
static uint64_t g_cmd_state[XHCI_CONTROLLER_LIMIT];
static bool race_completion, detach_before_address;
static unsigned invalid_translation;
#endif
#define XHCI_OP_REG(member) (&op[offsetof(xhci_op_regs_t,member)/sizeof(uint32_t)])
uint32_t xhci_read32(volatile uint32_t *p) { return *p; }
void xhci_process_events(unsigned hc) { assert(hc == controller);}
bool xhci_enumeration_allowed(unsigned hc) { assert(hc == controller);return true; }
#ifdef EXPECT_LEGACY_ENUMERATION
static int xhci_recover_command_ring(void) { return 0; }
#else
static int xhci_command_retry_allowed(unsigned hc) { assert(hc == controller); return 0; }
#endif
void console_write_debug(const char *s) { (void)s; }
void console_print_dec_debug(uint64_t n) { (void)n; }
void console_print_hex_debug(uint64_t n) { (void)n; }
void console_set_color_debug(uint32_t f,uint32_t b) { (void)f;(void)b; }
void timer_sleep(uint64_t ms)
{
 assert(ms<=20);
#ifndef EXPECT_LEGACY_ENUMERATION
 if(detach_before_address && ms==20)attached=false;
 if(race_completion) {
  for(unsigned i=0;i<64;++i) {
   if(__atomic_load_n(&g_cmd_state[controller],__ATOMIC_ACQUIRE)&1u)break;
   sched_yield();
  }
 }
#endif
}
static unsigned fail_allocation;
void *xhci_dma_allocate(unsigned hc, size_t bytes,size_t alignment)
{ assert(hc == controller);
 assert(bytes<=8192 && alignment==4096 && allocations<32);
 ++allocations;
 return fail_allocation==allocations ? NULL : dma[allocations-1];
}
uint64_t xhci_dma_address(unsigned hc, const void *p,size_t bytes)
{ assert(hc == controller);
 assert(p && bytes<=8192);
#ifndef EXPECT_LEGACY_ENUMERATION
 if(invalid_translation)return invalid_translation==1?0:((uintptr_t)p|1u);
#endif
 return (uintptr_t)p;
}
void kfree(void *p) { assert(p==descriptor_copy);free(p);descriptor_copy=NULL;++released; }
irq_flags_t spin_lock_irqsave(spinlock_t *p)
{
#ifndef EXPECT_LEGACY_ENUMERATION
 if(p==&g_xhci_event_lock[controller]) {assert(!g_ep0_lock[controller].word); ++fences;}
#endif
 assert(!p->word);p->word=SPINLOCK_HELD;return 512;
}
void spin_unlock_irqrestore(spinlock_t *p,irq_flags_t f) { assert(p->word&&f==512);p->word=0; }
bool usb_hotplug_root_current(unsigned hc, uint8_t port,uint64_t generation)
{ assert(hc == controller); return attached && port==1 && generation==19; }
bool usb_hotplug_root_address(unsigned hc, uint8_t port,uint64_t generation,uint8_t slot)
{ assert(hc == controller); ++publications; return slot==3 && usb_hotplug_root_current(controller, port,generation); }
bool usb_hub_context_current(unsigned hc, const usb_device_context_t *ctx)
{ assert(hc == controller); return ctx && ctx->controller==hc && ctx->parent_hub_slot==1 && usb_hotplug_root_current(controller, ctx->root_port,ctx->root_generation); }
int xhci_configure_device(unsigned hc, int port,int speed) { assert(hc == controller); (void)port;(void)speed;assert(0);return 0; }
#ifdef EXPECT_LEGACY_ENUMERATION
uint8_t xhci_send_command_wait(uint32_t type,uint64_t param,uint32_t control)
{
 (void)param;(void)control;assert(!g_ep0_lock[controller].word);
 if(type==TRB_TYPE_NOOP)return 1;
 if(type==TRB_TYPE_ENABLE_SLOT){++enables;return 3;}
 assert(type==TRB_TYPE_ADDRESS_DEVICE);return 3;
}
#else
static spinlock_t g_usb_hub_lock[XHCI_CONTROLLER_LIMIT];
static usb_hub_info_t usb_hub_list[XHCI_CONTROLLER_LIMIT][USB_HUB_MAX_HUBS];
static uint8_t g_usb_hub_probing[XHCI_CONTROLLER_LIMIT][USB_HUB_MAX_HUBS];
static usb_ep0_owner_t g_ep0_owner[XHCI_CONTROLLER_LIMIT];
static _Alignas(64) xhci_trb_t commands[16];
static unsigned g_xhci_command_owner[XHCI_CONTROLLER_LIMIT], command_uncertain[XHCI_CONTROLLER_LIMIT];
static unsigned disables, addresses;
static uint8_t enable_slot, completion_code, enable_cc, address_cc, disable_cc;
static bool wrong_pointer_only, address_timeout;
static bool wrong_address, wrong_disable, disable_timeout, detach_enabled, detach_addressed;
static void sem_wait(unsigned *locked) { assert(!*locked && !g_ep0_lock[controller].word); *locked=1; }
static void sem_signal(unsigned *locked) { assert(*locked); *locked=0; }

static bool xhci_publish_command_completion(unsigned hc, uint64_t pointer,uint8_t cc,uint8_t slot);
static pthread_barrier_t publishers;
static pthread_t workers[2];
static struct completion {
 uintptr_t pointer;
 uint8_t cc,slot;
 bool won;
} replies[2];

static void barrier(void)
{
 int r=pthread_barrier_wait(&publishers);
 assert(r==0 || r==PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *publish(void *arg)
{
 struct completion *reply=arg;
 barrier();
 reply->won=xhci_publish_command_completion(controller, reply->pointer,reply->cc,reply->slot);
 return NULL;
}

/* Binding is a device seam here. Check publication order and the actual
 * DMA address, type and slot before the doorbell can post its response. */
static uint64_t bound_address;
static uint32_t bound_type, bound_control;
static void xhci_bind_command(unsigned hc, uint64_t address, uint32_t type, uint32_t control)
{
 assert(hc == controller && g_xhci_command_owner[hc] && !bound_address);
 assert(!__atomic_load_n(&g_cmd_state[hc],__ATOMIC_ACQUIRE));
 assert(address && address == (uintptr_t)&commands[xhci_driver[hc].cmd_ring_enqueue_idx]);
 bound_address=address;bound_type=type;bound_control=control;
}

/* Substitute the device's response, retaining the command publisher, return
 * decoding, waiter and timeout path from the production driver. */
void xhci_ring_command_doorbell(unsigned hc)
{ assert(hc == controller);
 assert(g_xhci_command_owner[controller] && !g_ep0_lock[controller].word);
 unsigned next=xhci_driver[controller].cmd_ring_enqueue_idx;
 xhci_trb_t *cmd=&commands[next?next-1:14];
 uintptr_t pointer=(uintptr_t)cmd;
 assert(bound_address==pointer && bound_type==((cmd->Control>>10)&63u));
 assert(bound_control==(cmd->Control & ~((63u<<10)|(1u<<5)|1u)));
 bound_address=0;
 for(unsigned other=0;other<XHCI_CONTROLLER_LIMIT;++other)
  if(other!=hc)assert(!xhci_publish_command_completion(other,pointer,1,3));
 uintptr_t previous=(uintptr_t)&commands[cmd==commands?14:(cmd-commands)-1];
 assert(__atomic_load_n(&g_cmd_state[controller],__ATOMIC_ACQUIRE)==pointer);
 assert(!xhci_publish_command_completion(controller, previous,1,6));
 assert(!xhci_publish_command_completion(controller, 0,1,6));
 assert(!xhci_publish_command_completion(controller, pointer|1u,1,6));
 assert(!xhci_publish_command_completion(controller, pointer,0,6));
 assert(__atomic_load_n(&g_cmd_state[controller],__ATOMIC_ACQUIRE)==pointer);
 if(wrong_pointer_only)return;
 uint8_t slot=cmd->Control>>24,cc=completion_code;
 switch ((cmd->Control>>10)&63u) {
 case TRB_TYPE_NOOP:
  break;
 case TRB_TYPE_ENABLE_SLOT:
  ++enables;slot=enable_slot;
  if(enable_cc)cc=enable_cc;
  if(detach_enabled) attached=false;
  break;
 case TRB_TYPE_ADDRESS_DEVICE:
  assert(slot==3 && dcbaa[3]);++addresses;
  if(address_timeout)return;
  if(address_cc)cc=address_cc;
  if(wrong_address)slot=2;
  if(detach_addressed)attached=false;
  break;
 case TRB_TYPE_DISABLE_SLOT:
  assert(slot==3 && xhci_driver[controller].slot_retiring[slot]==XHCI_SLOT_DISABLING);
  ++disables;
  if(disable_timeout)return;
  if(disable_cc)cc=disable_cc;
  if(wrong_disable)slot=2;
  break;
 default: assert(0);
 }
 if(race_completion) {
  replies[0]=(struct completion){pointer,1,slot,false};
  replies[1]=(struct completion){pointer,2,4,false};
  for(unsigned i=0;i<2;++i)
   assert(!pthread_create(&workers[i],NULL,publish,&replies[i]));
  barrier();
  return;
 }
 assert(xhci_publish_command_completion(controller, pointer,cc,slot));
 assert(!xhci_publish_command_completion(controller, pointer,cc==1?2:1,4));
 assert(!xhci_publish_command_completion(controller, previous,1,6));
 uint64_t result=__atomic_load_n(&g_cmd_state[controller],__ATOMIC_ACQUIRE);
 assert(result==(1u | (cc<<8) | (slot<<16)));
 assert(!xhci_publish_command_completion(controller, result,1,6));
}
#endif
int xhci_evaluate_context(unsigned hc, uint8_t slot,uint16_t mps,int port,int speed)
{ assert(hc == controller); (void)slot;(void)mps;(void)port;(void)speed;return 1; }
int xhci_get_descriptor_device(unsigned hc, uint8_t slot,usb_device_descriptor_t *out,uint16_t length)
{ assert(hc == controller); assert(slot==3&&length==18);*out=(usb_device_descriptor_t){.Length=18,.DescriptorType=1,.DeviceClass=0xef,.VendorID=0x1234,.ProductID=0xabcd};return !descriptor_failure; }
void *xhci_get_config_descriptor(unsigned hc, uint8_t slot,uint16_t *length)
{ assert(hc == controller);
 assert(slot==3&&!descriptor_copy);*length=descriptor_length;
 descriptor_copy=malloc(descriptor_length);assert(descriptor_copy);
 memcpy(descriptor_copy,descriptor,descriptor_length);
 if(stale_after_descriptor)attached=false;
 return descriptor_copy;
}
int xhci_set_configuration(unsigned hc, uint8_t slot,uint8_t value)
{ assert(hc == controller); assert(slot==3&&value==1);++configured;return 1; }
int xhci_set_protocol(unsigned hc, uint8_t slot,uint8_t iface,uint8_t protocol)
{ assert(hc == controller); assert(slot==3&&iface==0&&protocol==0);return 1; }
int xhci_set_idle(unsigned hc, uint8_t slot,uint8_t iface,uint8_t duration,uint8_t report)
{ assert(hc == controller); assert(slot==3&&iface==0&&duration==0&&report==0);return 1; }
static void __attribute__((unused)) xhci_keyboard_unbind_locked(unsigned hc, uint8_t slot)
{ assert(hc == controller && slot == 3); }
int xhci_configure_endpoint_irq(unsigned hc, uint8_t slot,int port,int speed,uint8_t ep,uint16_t mps,uint8_t interval)
{ assert(hc == controller); assert(slot==3&&port==0&&speed==3&&ep==0x81&&mps==8&&interval==10);return endpoint_failure?1:0; }
static void xhci_queue_kbd_request_buf(unsigned hc, uint8_t slot,uint8_t *p)
{ assert(hc == controller); (void)p;assert(slot==3);++queued; }
int usb_hub_enumerate(unsigned hc, uint8_t s,uint8_t r,uint32_t route,uint8_t depth,uint8_t parent,uint8_t port,int ss)
{ assert(hc == controller); (void)s;(void)r;(void)route;(void)depth;(void)parent;(void)port;(void)ss;assert(0);return -1; }

#ifdef EXPECT_LEGACY_ENUMERATION
/* Restrict the pre-controller ABI to the historical witness. Its actual
 * functions still receive exactly their original arguments. */
#define xhci_driver xhci_driver[0]
#define g_ep0_lock g_ep0_lock[0]
#define usb_hotplug_root_current(...) usb_hotplug_root_current(0,__VA_ARGS__)
#define usb_hotplug_root_address(...) usb_hotplug_root_address(0,__VA_ARGS__)
#define usb_hub_context_current(...) usb_hub_context_current(0,__VA_ARGS__)
#define usb_hub_enumerate(...) usb_hub_enumerate(0,__VA_ARGS__)
#define xhci_configure_device(...) xhci_configure_device(0,__VA_ARGS__)
#define xhci_configure_device_with_context legacy_device_with_context
#define xhci_configure_owned_root legacy_owned_root
#define xhci_configure_endpoint_irq(...) xhci_configure_endpoint_irq(0,__VA_ARGS__)
#define xhci_dma_address(...) xhci_dma_address(0,__VA_ARGS__)
#define xhci_dma_allocate(...) xhci_dma_allocate(0,__VA_ARGS__)
#define xhci_evaluate_context(...) xhci_evaluate_context(0,__VA_ARGS__)
#define xhci_get_config_descriptor(...) xhci_get_config_descriptor(0,__VA_ARGS__)
#define xhci_get_descriptor_device(...) xhci_get_descriptor_device(0,__VA_ARGS__)
#define xhci_process_events() xhci_process_events(0)
#define xhci_queue_kbd_request_buf(...) xhci_queue_kbd_request_buf(0,__VA_ARGS__)
#define xhci_set_configuration(...) xhci_set_configuration(0,__VA_ARGS__)
#define xhci_set_idle(...) xhci_set_idle(0,__VA_ARGS__)
#define xhci_set_protocol(...) xhci_set_protocol(0,__VA_ARGS__)
#endif
#include USB_ENUMERATION_ACTUAL_SOURCE
#ifdef EXPECT_LEGACY_ENUMERATION
#undef xhci_driver
#undef g_ep0_lock
#endif

static void reset(bool keyboard)
{
 free(descriptor_copy);descriptor_copy=NULL;
 memset(&xhci_driver[controller],0,sizeof(xhci_driver[controller]));memset(&op,0,sizeof(op));
 xhci_driver[controller].cap_regs=&cap;xhci_driver[controller].op_regs=(xhci_op_regs_t *)op;xhci_driver[controller].dcbaa=dcbaa;xhci_driver[controller].max_ports=16;
 memset(dcbaa,0,sizeof(dcbaa));xhci_driver[controller].max_slots=7;fail_allocation=0;
#ifndef EXPECT_LEGACY_ENUMERATION
 memset(slot_pages[controller],0,sizeof(slot_pages[controller]));
 keyboard_binding[controller][3]=1;
 fences=0;g_ep0_owner[controller]=(usb_ep0_owner_t){0};
 assert(!g_xhci_command_owner[controller] && !__atomic_load_n(&g_cmd_state[controller],__ATOMIC_ACQUIRE));
 xhci_driver[controller].cmd_ring_base=commands;xhci_driver[controller].cmd_ring_size=16;xhci_driver[controller].cmd_ring_cycle_bit=1;
 command_uncertain[controller]=disables=addresses=0;enable_slot=3;
 invalid_translation=0;completion_code=1;wrong_pointer_only=race_completion=false;
 enable_cc=address_cc=disable_cc=0;address_timeout=detach_before_address=false;
 wrong_address=wrong_disable=disable_timeout=detach_enabled=detach_addressed=false;
#endif
 allocations=enables=configured=queued=released=publications=0;
 attached=true;stale_after_descriptor=descriptor_failure=endpoint_failure=false;
 const unsigned char data[]={9,2,25,0,1,1,0,0x80,50,9,4,0,0,1,14,0,0,0,7,5,0x81,3,8,0,10};
 memcpy(descriptor,data,sizeof(data));descriptor_length=sizeof(data);
 if(keyboard){descriptor[14]=3;descriptor[15]=descriptor[16]=1;}
}
static int enumerate(bool hub)
{
 ++cases;
 usb_device_context_t ctx={.controller=controller,.root_port=1,.root_generation=19,.parent_hub_slot=1,.speed=3};
#ifdef EXPECT_LEGACY_ENUMERATION
 return hub?legacy_device_with_context(0,3,&ctx):legacy_owned_root(0,3,19);
#else
 return hub?xhci_configure_device_with_context(controller,0,3,&ctx):xhci_configure_owned_root(controller,0,3,19);
#endif
}
#ifndef EXPECT_LEGACY_ENUMERATION
static void command_cases(void)
{
 reset(false);
 assert(!xhci_publish_command_completion(controller, 0,1,3));
 assert(!xhci_publish_command_completion(controller, (uintptr_t)commands,1,3));
 for(unsigned fault=1;fault<=2;fault++) {
  reset(false);invalid_translation=fault;
  assert(!xhci_send_command_wait(controller, TRB_TYPE_ENABLE_SLOT,0,0));
  assert(command_uncertain[controller] && !enables && !xhci_driver[controller].cmd_ring_enqueue_idx);++cases;
 }
 reset(false);wrong_pointer_only=true;
 assert(!xhci_send_command_wait(controller, TRB_TYPE_ENABLE_SLOT,0,0));
 assert(command_uncertain[controller] && !xhci_publish_command_completion(controller, (uintptr_t)commands,1,3));
 wrong_pointer_only=false;
 assert(!xhci_send_command_wait(controller, TRB_TYPE_ENABLE_SLOT,0,0));
 assert(!enables && xhci_driver[controller].cmd_ring_enqueue_idx==1);++cases;
 reset(false);completion_code=2;
 assert(!xhci_send_command_wait(controller, TRB_TYPE_ENABLE_SLOT,0,0) && !command_uncertain[controller]);
 assert(!xhci_publish_command_completion(controller, (uintptr_t)commands,1,3));
 completion_code=1;enable_slot=7;
 assert(xhci_send_command_wait(controller, TRB_TYPE_ENABLE_SLOT,0,0)==7);++cases;

 reset(false);race_completion=true;
 assert(!pthread_barrier_init(&publishers,NULL,3));
 for(unsigned attempt=0;attempt<64;++attempt) {
  unsigned index=xhci_driver[controller].cmd_ring_enqueue_idx;
  enable_slot=(attempt%3)+1;
  uint8_t slot=xhci_send_command_wait(controller, TRB_TYPE_ENABLE_SLOT,0,0);
  for(unsigned i=0;i<2;++i)assert(!pthread_join(workers[i],NULL));
  assert(replies[0].won!=replies[1].won && !command_uncertain[controller]);
  assert(slot==(replies[0].won?enable_slot:0));
  assert(!__atomic_load_n(&g_cmd_state[controller],__ATOMIC_ACQUIRE));
  assert(!xhci_publish_command_completion(controller, (uintptr_t)&commands[index],1,5));++cases;
 }
 assert(!pthread_barrier_destroy(&publishers));
 race_completion=false;
}

static void disabled(void)
{
 assert(disables==1 && !dcbaa[3] && !xhci_driver[controller].slot_ep0_rings[3]);
 assert(xhci_driver[controller].slot_retiring[3]==XHCI_SLOT_DISABLED);
 assert(xhci_disable_slot(controller, 3) && disables==1);
}

static void root_address_cases(void)
{
 const unsigned hc=controller;
 xhci_controller_t *driver=&xhci_driver[hc];
 xhci_slot_pages_t *pool=&slot_pages[hc][3];
 /* Replay a root transaction error on a reused slot. The caller can attempt
  * a new enumeration only after the event fence and DMA bank rotation. */
 reset(false);
 driver->slot_lifecycle[3]=36;
 driver->slot_retiring[3]=XHCI_SLOT_DISABLED;
 address_cc=4;
 assert(XHCI_ROOT_ADDRESS_RETRY==-1 && enumerate(false)==XHCI_ROOT_ADDRESS_RETRY);
 assert(enables==1 && addresses==1 && !publications && !released && !command_uncertain[hc]);
 disabled();
 assert(driver->slot_lifecycle[3]==38 && fences==1 && pool->bank==1 && !pool->issued && !pool->configuring);
 address_cc=0;
 assert(enumerate(false)==3 && publications==1 && addresses==2 && disables==1);
 assert(driver->slot_lifecycle[3]==39 && dcbaa[3]==(uintptr_t)pool->pages[1][SLOT_DEVICE_CONTEXT]);
 assert(dcbaa[3]!=(uintptr_t)pool->pages[0][SLOT_DEVICE_CONTEXT]);

 const uint8_t other_errors[]={2,3,5,255};
 for(unsigned i=0;i<sizeof(other_errors);++i) {
  reset(false);address_cc=other_errors[i];
  assert(enumerate(false)==0 && addresses==1 && !publications);disabled();
 }
 reset(false);address_cc=4;wrong_address=true;
 assert(enumerate(false)==0 && addresses==1 && !publications);disabled();
 reset(false);address_cc=4;
 assert(enumerate(true)==0 && addresses==1 && !publications);disabled();
 reset(false);enable_cc=4;
 assert(enumerate(false)==0 && enables==1 && !addresses && !disables && !publications);
 reset(false);detach_before_address=true;
 assert(enumerate(false)==0 && !attached && allocations==3 && !addresses && !publications);disabled();
 reset(false);address_cc=4;detach_addressed=true;
 assert(enumerate(false)==0 && !attached && addresses==1 && !publications);disabled();
 reset(false);address_cc=4;driver->slot_lifecycle[3]=UINT64_MAX;
 driver->slot_retiring[3]=XHCI_SLOT_DISABLED;
 assert(enumerate(false)==0 && !addresses && !allocations && !publications);
 assert(driver->slot_lifecycle[3]==UINT64_MAX && fences==1);disabled();

 /* An uncertain command or an unresolved EP0 owner must keep DMA pinned. */
 for(unsigned fault=0;fault<4;++fault) {
  reset(false);address_cc=4;
  switch(fault) {
   case 0:wrong_disable=true;break;
   case 1:disable_timeout=true;break;
   case 2:disable_cc=4;break;
   case 3:g_ep0_owner[hc]=(usb_ep0_owner_t){.slot=3,.phase=USB_EP0_ACTIVE};break;
  }
  assert(enumerate(false)==0 && addresses==1 && disables==1 && !publications);
  assert(driver->slot_retiring[3]==XHCI_SLOT_RETAINED && dcbaa[3] && pool->issued && !pool->bank);
  assert(!pool->configuring && command_uncertain[hc]==(fault==1) && fences==(fault==3));
  if(fault==3)assert(g_ep0_owner[hc].phase==USB_EP0_QUARANTINED);
 }
 reset(false);address_timeout=true;
 assert(enumerate(false)==0 && addresses==1 && !disables && !publications && command_uncertain[hc]);
 assert(driver->slot_retiring[3]==XHCI_SLOT_RETAINED && dcbaa[3] && pool->issued && !pool->bank);
 assert(!xhci_publish_command_completion(hc,(uintptr_t)&commands[2],4,3));

 /* Even an early return or a wrong-slot publication must clear an old CC. */
 uint8_t completion=4;
 assert(!xhci_send_command_result(hc,TRB_TYPE_ADDRESS_DEVICE,0,3u<<24,&completion));
 assert(!completion && addresses==1);++cases;
 reset(false);*XHCI_OP_REG(UsbSts)=USBSTS_HC_HALTED;completion=4;
 assert(!xhci_send_command_result(hc,TRB_TYPE_ADDRESS_DEVICE,0,3u<<24,&completion));
 assert(!completion && !addresses);++cases;
 reset(false);dcbaa[3]=(uintptr_t)dma;address_cc=4;wrong_address=true;completion=4;
 assert(!xhci_send_command_result(hc,TRB_TYPE_ADDRESS_DEVICE,0,3u<<24,&completion));
 assert(!completion && addresses==1);++cases;
 reset(false);completion_code=4;completion=4;
 assert(!xhci_send_command_result(hc,TRB_TYPE_NOOP,0,0,&completion));
 assert(!completion && !addresses);++cases;
}

static void slot_cases(bool hub)
{
 for(unsigned f=1;f<=3;++f){
  reset(false);fail_allocation=f;
  assert(!enumerate(hub) && enables==1 && allocations==f && !addresses);
  disabled();
 }
 const uint8_t invalid[]={0,8,64,255};
 for(unsigned i=0;i<sizeof(invalid);++i){
  reset(false);enable_slot=invalid[i];
  if(enable_slot>=64)xhci_driver[controller].max_slots=255;
  assert(!enumerate(hub) && enables==1 && !allocations && !addresses && !disables);
 }
 reset(false);wrong_address=true;
 assert(!enumerate(hub) && addresses==1);disabled();
 reset(false);detach_enabled=true;
 assert(!enumerate(hub) && !allocations);disabled();
 reset(false);detach_addressed=true;
 assert(!enumerate(hub) && addresses==1);disabled();
 reset(true);stale_after_descriptor=true;
 assert(!enumerate(hub) && !configured && !queued);
 if(hub)disabled();
 else assert(!disables && dcbaa[3]); /* Already published to its root port. */

 reset(false);xhci_driver[controller].slot_lifecycle[3]=UINT64_MAX;
 xhci_driver[controller].slot_retiring[3]=XHCI_SLOT_DISABLED;
 assert(!enumerate(hub) && !allocations && xhci_driver[controller].slot_lifecycle[3]==UINT64_MAX);
 disabled();
 for(unsigned timeout=0;timeout<2;++timeout){
  reset(false);fail_allocation=2;wrong_disable=!timeout;disable_timeout=timeout;
  assert(!enumerate(hub) && disables==1 && dcbaa[3] && command_uncertain[controller]==timeout);
  assert(xhci_driver[controller].slot_retiring[3]==XHCI_SLOT_RETAINED);
  assert(!xhci_disable_slot(controller, 3) && disables==1 && dcbaa[3]);
  assert(!enumerate(hub) && allocations==2 && disables==1);
 }
 reset(false);assert(enumerate(hub)==3);
 uint64_t live=dcbaa[3];
 assert(!enumerate(hub) && allocations==3 && !disables && dcbaa[3]==live);
 assert(xhci_disable_slot(controller, 3));disabled();
 assert(enumerate(hub)==3 && xhci_driver[controller].slot_lifecycle[3]==3 && dcbaa[3]!=live);
}

static void reconnect_cases(bool hub)
{
 reset(false);
 const unsigned hc=controller;
 xhci_slot_pages_t *pool=&slot_pages[hc][3];
 for(unsigned n=0;n<32;++n) {
  assert(enumerate(hub)==3 && !pool->configuring && !pool->disconnected);
  uint64_t generation=2*n+1;
  assert(xhci_driver[hc].slot_lifecycle[3]==generation && pool->bank==(n&1u));
  assert(dcbaa[3]==(uintptr_t)pool->pages[n&1u][SLOT_DEVICE_CONTEXT]);
  assert(!xhci_disable_slot_generation(hc,3,0));
  assert(!xhci_disable_slot_generation(hc,3,generation+2));
  if(n) assert(xhci_disable_slot_generation(hc,3,generation-2));
  assert(disables==n && fences==n && dcbaa[3]);
  /* Exercise all other per-slot page roles, including the eight buffers,
   * in addition to the real setup, enable, address and disable paths. */
  pool->configuring=true;
  assert(!xhci_disable_slot_generation(hc,3,generation) && disables==n);
  assert(!xhci_slot_page(hc,3,SLOT_CONTROL_RING));
  for(unsigned r=SLOT_EVALUATE_CONTEXT;r<SLOT_PAGE_COUNT;++r) {
   uint8_t *page=xhci_slot_page(hc,3,r);
   assert(page && page==pool->pages[n&1u][r] && page!=pool->pages[!(n&1u)][r]);
   for(unsigned i=0;i<4096;++i)assert(!page[i]);
   memset(page,0xa5,4096);
   assert(!xhci_slot_page(hc,3,r));
  }
  assert(allocations==(n ? 2 : 1)*SLOT_PAGE_COUNT);
  assert(xhci_keyboard_disconnect(hc,3)==generation);
  assert(!xhci_start_keyboard(hc,3) && !queued);
  assert(!xhci_slot_setup_finish(hc,3,3));
  assert(xhci_disable_slot_generation(hc,3,generation));
  assert(xhci_disable_slot_generation(hc,3,generation));
  assert(fences==n+1 && disables==n+1 && !dcbaa[3] && !pool->issued);
 }
 reset(false);
 assert(enumerate(hub)==3);
 g_ep0_owner[hc]=(usb_ep0_owner_t){.slot=3,.phase=USB_EP0_ACTIVE};
 assert(!xhci_disable_slot_generation(hc,3,1) && fences==1);
 assert(pool->bank==0 && pool->issued && dcbaa[3] && g_ep0_owner[hc].phase==USB_EP0_QUARANTINED);
 assert(!enumerate(hub) && disables==1 && allocations==3);
}

static void detach_cases(void)
{
 usb_hub_info_t snapshot={.controller=controller,.valid=1,.slot_id=1,.slot_generation=7,.root_port=1,
     .root_generation=19,.num_ports=2,.child_slot={[2]=3}};
 for(unsigned fault=0;fault<8;++fault){
  usb_hub_info_t *current=&usb_hub_list[controller][0];*current=snapshot;
  g_usb_hub_probing[controller][0]=attached=true;
  switch(fault){
   case 0:current->valid=0;break;
   case 1:current->slot_id=2;break;
   case 2:current->slot_generation++;break;
   case 3:current->root_generation++;break;
   case 4:current->child_slot[2]=4;break;
   case 5:g_usb_hub_probing[controller][0]=0;break;
   case 6:attached=false;break;
   case 7:current->root_port=2;break;
  }
  unsigned child=current->child_slot[2];
  assert(!detach_child(controller, 0,&snapshot,2) && current->child_slot[2]==child);++cases;
 }
 usb_hub_list[controller][0]=snapshot;g_usb_hub_probing[controller][0]=attached=true;
 assert(detach_child(controller, 0,&snapshot,2) && !usb_hub_list[controller][0].child_slot[2]);
 assert(!detach_child(controller, 0,&snapshot,2));++cases;
}
#endif
static void run_controller(void)
{
 for(unsigned hub=0;hub<2;++hub){
#ifndef EXPECT_LEGACY_ENUMERATION
  /* Read the actual Address Device input, including both context strides. */
  for(unsigned speed=4;speed<=5;++speed) {
   reset(false);
   cap.HccParams1=speed==5 ? 4 : 0;
   usb_device_context_t ctx={.controller=controller,.root_port=1,.root_generation=19,
      .parent_hub_slot=1,.speed=speed,.route_string=5};
   int slot=hub ? xhci_configure_device_with_context(controller,0,speed,&ctx)
                : xhci_configure_owned_root(controller,0,speed,19);
   assert(slot==3 && addresses==1 && !disables);
   const uint32_t *input=slot_pages[controller][3].pages[0][SLOT_ADDRESS_CONTEXT];
   unsigned stride=speed==5 ? 16 : 8;
   assert(xhci_driver[controller].slot_descriptor[slot].VendorID==0x1234 &&
          xhci_driver[controller].slot_descriptor[slot].ProductID==0xabcd);
   assert(input && input[1]==3 && (input[stride]&0xfffffu)==(hub?5u:0u));
   assert((input[2*stride+1]>>16)==512);
   ++cases;
  }
  cap.HccParams1=0;
#endif
  reset(false);
#ifdef EXPECT_LEGACY_ENUMERATION
  assert(enumerate(hub)==0 && enables==1 && !configured && !queued);
#else
  assert(enumerate(hub)==3 && enables==1 && !configured && !queued && released==1);
#endif
  reset(true);assert(enumerate(hub)==3 && configured==1 && queued==XHCI_KBD_PIPE_DEPTH);
  reset(true);endpoint_failure=true;assert(enumerate(hub)==0 && configured==1 && !queued);
  reset(false);stale_after_descriptor=true;assert(enumerate(hub)==0 && !configured && !queued);
  reset(false);descriptor_failure=true;assert(enumerate(hub)==0 && !configured && !queued);
#ifndef EXPECT_LEGACY_ENUMERATION
  slot_cases(hub);
  reconnect_cases(hub);
  reset(true);descriptor_length=18;descriptor[2]=18;descriptor[13]=0;
  assert(enumerate(hub)==0 && !configured && !queued);
  for(unsigned kind=0;kind<8;++kind){
   reset(false);
   switch(kind){
    case 0:descriptor[0]=8;break;
    case 1:descriptor[1]=1;break;
    case 2:descriptor[2]=26;break;
    case 3:descriptor[5]=0;break;
    case 4:descriptor[9]=0;break;
    case 5:descriptor[9]=8;break;
    case 6:descriptor[18]=6;break;
    case 7:descriptor[18]=8;break;
   }
   assert(enumerate(hub)==0 && !configured && !queued && released==1);
  }
#endif
 }
#ifndef EXPECT_LEGACY_ENUMERATION
 command_cases();
 root_address_cases();
 detach_cases();
 usb_device_info_t info;
 for(unsigned n=0;n<9;++n){
  void *b=malloc(n?n:1);assert(b);memset(b,0,n);xhci_parse_config(b,n,&info);
  assert(!info.found&&!info.descriptor_valid);free(b);++cases;
 }
 xhci_parse_config(NULL,9,&info);assert(!info.descriptor_valid);
 xhci_parse_config(NULL,0,NULL);
#endif
 free(descriptor_copy);descriptor_copy=NULL;
}

int main(void)
{
#ifdef EXPECT_LEGACY_ENUMERATION
 run_controller();
#else
 for(controller=0;controller<XHCI_CONTROLLER_LIMIT;controller++){
  unsigned before=cases;
  run_controller();
  assert(cases==before+152+2*34+2*2+21 && !bound_address);
 }
#endif
 printf("USB_ENUMERATION_HOST cases=%u status=PASS authority=actual_functions_substituted_device\n",cases);
 return 0;
}
