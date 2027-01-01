#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/drivers/usb/xhci/xhci.h"
#include "../kernel/src/drivers/usb/xhci/usb_hub.h"
static unsigned wire_length, allocations, releases;
static uint8_t reply[12];
static bool fail;
bool xhci_enumeration_allowed(unsigned hc) { assert(hc == 0);return true; }
void *xhci_transfer_allocate(unsigned hc, size_t bytes)
{ assert(!hc && bytes==16); ++allocations; return calloc(1,bytes); }
bool xhci_transfer_release(unsigned hc, void *cpu)
{ assert(!hc && cpu); ++releases; free(cpu);return true; }
int xhci_control_transfer(unsigned hc, uint8_t slot, usb_setup_packet_t *setup, void *data)
{
    assert(!hc && slot==1 && setup->RequestType==0xa0 && setup->Request==6 && !setup->Index);
    wire_length=setup->Length;
    assert((wire_length==9 && setup->Value==0x2900) || (wire_length==12 && setup->Value==0x2a00));
    memcpy(data,reply,wire_length);
    return !fail;
}
void console_write_debug(const char *s){(void)s;}
static void trial(bool ss, uint8_t length, uint8_t type, uint8_t ports, bool expected)
{
    uint8_t output[20];
    memset(output,0xcd,sizeof(output));
    memset(reply,0xab,sizeof(reply));
    reply[0]=length; reply[1]=type; reply[2]=ports;
    assert(usb_hub_get_descriptor(0,1,ss,output)==expected);
    assert(allocations==releases && wire_length==(ss?12u:9u));
    size_t copied=expected?(ss?sizeof(usb3_hub_descriptor_t):sizeof(usb_hub_descriptor_t)):0;
    assert(!memcmp(output,reply,copied));
    for(size_t i=copied;i<sizeof(output);i++)assert(output[i]==0xcd);
}
int main(void)
{
    for(unsigned count=0;count<256;count++) {
        trial(false,7+2*(count/8+1),0x29,count,count>=1 && count<=31);
        trial(true,12,0x2a,count,count>=1 && count<=15);
    }
    trial(false,8,0x29,4,false);
    trial(true,11,0x2a,4,false);
    trial(true,13,0x2a,4,false);
    trial(false,9,0x2a,4,false);
    trial(true,12,0x29,4,false);
    fail=true;
    trial(false,9,0x29,4,false);
    trial(true,12,0x2a,4,false);
    assert(allocations==519);
    puts("USB_HUB_BUFFER_HOST wire_sizes=9,12 descriptors=519 bounded_output=PASS");
}
