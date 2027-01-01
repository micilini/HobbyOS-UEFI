/* Exercise the production parent/route/translator and child publication paths. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/src/drivers/usb/xhci/usb_hub.c"
static unsigned checks;
bool xhci_enumeration_allowed(unsigned hc) { assert(hc == 0);return true; }
static uint64_t root_generation=19;
static bool attached=true;
#define C(x) do{++checks;assert(x);}while(0)
irq_flags_t spin_lock_irqsave(spinlock_t *lock){C(!lock->word);lock->word=SPINLOCK_HELD;return 512;}
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t flags){C(lock->word&&flags==512);lock->word=0;}
bool usb_hotplug_root_current(unsigned hc, uint8_t port,uint64_t generation)
{ assert(hc == 0);return attached&&port==16&&generation==root_generation;}
int main(void)
{
 usb_hub_info_t *parent=&usb_hub_list[0][0];
 *parent=(usb_hub_info_t){.valid=1,.slot_id=1,.num_ports=15,.root_port=16,
   .root_generation=19,.slot_generation=7,.speed=USB_SPEED_FULL};
 usb_device_context_t out={.slot_id=0xa5};
 C(usb_hub_build_device_context(0, 1,15,USB_SPEED_FULL,&out));
 C(out.root_port==16&&out.parent_hub_slot==1&&out.port_on_parent==15&&out.route_string==15);
 C(!out.tt_hub_slot_id&&!out.tt_port_num&&out.root_generation==19&&out.parent_generation==7);
 C(!publish_child(0, 0,&out,2));g_usb_hub_probing[0][0]=1;
 C(publish_child(0, 0,&out,2));C(parent->slot_id==1&&parent->child_slot[15]==2);
 C(!publish_child(0, 0,&out,3)&&parent->child_slot[15]==2);
 parent->child_slot[15]=0;attached=false;
 C(!publish_child(0, 0,&out,2)&&!parent->child_slot[15]);
 C(!usb_hub_build_device_context(0, 1,1,USB_SPEED_FULL,&out));attached=true;
 ++root_generation;C(!usb_hub_context_current(0, &out));--root_generation;
 ++parent->slot_generation;C(!usb_hub_context_current(0, &out));--parent->slot_generation;
 parent->speed=USB_SPEED_HIGH;
 C(usb_hub_build_device_context(0, 1,3,USB_SPEED_LOW,&out));
 C(out.tt_hub_slot_id==1&&out.tt_port_num==3);
 C(usb_hub_build_device_context(0, 1,3,USB_SPEED_HIGH,&out));C(!out.tt_hub_slot_id&&!out.tt_port_num);
 parent->speed=USB_SPEED_FULL;parent->route_string=3;parent->hub_depth=1;
 parent->upstream_tt_slot=9;parent->upstream_tt_port=4;
 C(usb_hub_build_device_context(0, 1,2,USB_SPEED_LOW,&out));
 C(out.route_string==0x23&&out.hub_depth==2&&out.tt_hub_slot_id==9&&out.tt_port_num==4);
 C(!usb_hub_build_device_context(0, 0,1,USB_SPEED_FULL,&out));
 C(!usb_hub_build_device_context(0, 1,0,USB_SPEED_FULL,&out));
 C(!usb_hub_build_device_context(0, 1,16,USB_SPEED_FULL,&out));
 C(!usb_hub_build_device_context(0, 1,1,USB_SPEED_INVALID,&out));
 C(!usb_hub_build_device_context(0, 1,1,USB_SPEED_FULL,NULL));
 parent->hub_depth=USB_HUB_MAX_DEPTH;C(!usb_hub_build_device_context(0, 1,1,USB_SPEED_FULL,&out));
 C(usb_hub_calc_route_string(0, 0x4321,5)==0x54321);
 C(usb_hub_calc_route_string(0, 0x54321,6)==UINT32_MAX);
 C(usb_hub_calc_route_string(0, 0x301,2)==UINT32_MAX);
 C(usb_hub_calc_route_string(0, 0x100000,1)==UINT32_MAX);
 C(usb_hub_calc_route_string(0, 0,0)==UINT32_MAX);
 C(usb_hub_calc_route_string(0, 0,32)==UINT32_MAX);
 /* Hardware uses the same digit for these paths. Software must retain the
  * full child index and translator port for every attachment. */
 parent->speed=USB_SPEED_HIGH; parent->num_ports=31; parent->hub_depth=0;
 parent->route_string=0; parent->upstream_tt_slot=parent->upstream_tt_port=0;
 for(unsigned port=1;port<=31;port++){
    C(usb_hub_build_device_context(0,1,port,USB_SPEED_LOW,&out));
    C(out.port_on_parent==port && out.tt_port_num==port && out.tt_hub_slot_id==1);
    C(out.route_string==(port>15?15:port));
    C(publish_child(0,0,&out,port+1));
 }
 C(!usb_hub_build_device_context(0,1,32,USB_SPEED_LOW,&out));
 usb_hub_info_t snapshot=*parent;
 for(unsigned port=1;port<=31;port++){
    C(parent->child_slot[port]==port+1);
    C(detach_child(0,0,&snapshot,port) && !parent->child_slot[port]);
 }
 parent->speed=USB_SPEED_FULL; parent->hub_depth=1; parent->route_string=15;
 parent->upstream_tt_slot=7; parent->upstream_tt_port=31;
 C(usb_hub_build_device_context(0,1,30,USB_SPEED_LOW,&out));
 C(out.tt_hub_slot_id==7 && out.tt_port_num==31 && out.route_string==0xff);
 parent->is_usb3=1; parent->speed=USB_SPEED_SUPER;
 C(!usb_hub_build_device_context(0,1,16,USB_SPEED_SUPER,&out));
 C(usb_hub_build_device_context(0,1,15,USB_SPEED_SUPER,&out));
 for(unsigned i=0;i<USB_HUB_MAX_HUBS;i++)usb_hub_list[0][i].valid=1;
 C(USB_HUB_MAX_HUBS==63 && usb_hub_alloc_slot(0)<0);
 usb_hub_list[0][62].valid=0;
 C(usb_hub_alloc_slot(0)==62);
 uint8_t cfg[]={9,2,27,0,1,2,0,0xe0,50,9,4,3,0,1,9,0,1,0,9,4,3,1,1,9,0,2,0};
 uint8_t value=0,interface=0;
 C(hub_configuration(cfg,sizeof(cfg),&value,&interface) && value==2 && interface==3);
 for(unsigned n=0;n<sizeof(cfg);n++) C(!hub_configuration(cfg,n,&value,&interface));
 cfg[18]=0; C(!hub_configuration(cfg,sizeof(cfg),&value,&interface)); cfg[18]=9;
 cfg[12]=1; C(!hub_configuration(cfg,sizeof(cfg),&value,&interface)); cfg[12]=0;
 cfg[16]=2; C(!hub_configuration(cfg,sizeof(cfg),&value,&interface));
 printf("USB_HUB_OWNERSHIP_HOST checks=%u status=PASS\n",checks);
}
