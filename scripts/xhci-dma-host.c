/* Actual PCI configuration and xHCI producers/consumer. Host seams observe
 * ordering and emulate a refused PCI register write; no device is emulated. */
#define HOBBYOS_USB_DMA_HOST 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/drivers/usb/xhci/xhci.c"
#include "../kernel/src/drivers/pci_dma.h"

static unsigned checks, writes, write_barriers, read_barriers, refuse;
#define CHECK(x) do { ++checks; assert(x); } while (0)
static _Alignas(4096) xhci_trb_t ring[256];
static _Alignas(4) unsigned char config[256];
static xhci_trb_t *watched[2], *incoming;
static unsigned watch_count, watch_index;
static uint64_t parameters[2];
static uint32_t statuses[2], controls[2];

uint64_t xhci_dma_address(unsigned hc, const void *pointer, size_t bytes)
{
    assert(hc == 0);
    CHECK(pointer >= (const void *)ring && bytes &&
          (const unsigned char *)pointer + bytes <= (const unsigned char *)(ring + 256));
    return UINT64_C(0x200000) + (uintptr_t)pointer - (uintptr_t)ring;
}

void xhci_dma_host_barrier(bool write)
{
    if (write) {
        ++write_barriers;
        CHECK(watch_index < watch_count);
        const xhci_trb_t *p = watched[watch_index];
        CHECK(p->Parameter == parameters[watch_index]);
        CHECK(p->Status == statuses[watch_index]);
        CHECK(p->Control == controls[watch_index]);
        ++watch_index;
    } else {
        ++read_barriers;
        CHECK(incoming && (incoming->Control & 1u));
        incoming->Parameter = UINT64_C(0xfedcba9876543210);
        incoming->Status = 0x12345678;
    }
}

void pci_dma_host_write16(volatile uint16_t *pointer, uint16_t value)
{
    ++writes;
    CHECK((volatile unsigned char *)pointer == config + 0x48);
    if (!refuse) *pointer = value;
}

static void pci_cases(void)
{
    pci_dma_coherence_t result, sentinel;
    memset(&sentinel, 0xa5, sizeof(sentinel));
    result = sentinel;
    CHECK(!pci_dma_require_snoop(NULL, sizeof(config), &result));
    CHECK(!pci_dma_require_snoop(config + 1, sizeof(config), &result));
    CHECK(!pci_dma_require_snoop(config, 255, &result));
    CHECK(!memcmp(&result, &sentinel, sizeof(result)));
    CHECK(pci_dma_require_snoop(config, sizeof(config), &result));
    CHECK(!result.capability && !writes);
    config[6] = 16; config[0x34] = 0x40;
    config[0x40] = 0x10; config[0x42] = 2;
    for (unsigned bits = 0; bits < 65536; ++bits) {
        memcpy(config + 0x48, &bits, 2);
        CHECK(pci_dma_require_snoop(config, sizeof(config), &result));
        CHECK(result.capability == 0x40 && result.before == bits &&
              result.after == (bits & ~(1u << 11)));
    }
    unsigned prior = writes;
    config[0x41] = 0x50; config[0x50] = 1;
    for (unsigned next = 1; next < 256; ++next) {
        config[0x51] = next;
        /* Reject malformed offsets, self/cyclic links and duplicate PCIe caps. */
        if (next >= 0x40 && !(next & 3u) && next != 0x40 && next != 0x50) continue;
        result = sentinel;
        CHECK(!pci_dma_require_snoop(config, sizeof(config), &result));
        CHECK(!memcmp(&result, &sentinel, sizeof(result)) && writes == prior);
    }
    config[0x51] = 0; config[0x50] = 0x10; config[0x52] = 1;
    CHECK(!pci_dma_require_snoop(config, sizeof(config), &result));
    CHECK(writes == prior);
    config[0x41] = 0; config[0x49] = 8; refuse = 1; result = sentinel;
    CHECK(!pci_dma_require_snoop(config, sizeof(config), &result));
    CHECK(!memcmp(&result, &sentinel, sizeof(result)) && writes == prior + 1);
    refuse = 0;
    config[0x34] = 0xf8; config[0xf8] = 0x10; config[0xfa] = 1;
    CHECK(!pci_dma_require_snoop(config, sizeof(config), &result));
    CHECK(writes == prior + 1);
}

static void producer_cases(void)
{
    xhci_driver[0].slot_ep0_rings[1] = ring;
    xhci_driver[0].slot_ep0_cycle[1] = 1;
    for (unsigned i = 0; i < 510; ++i) {
        unsigned index = i % 255;
        uint32_t cycle = xhci_driver[0].slot_ep0_cycle[1];
        watch_count = index == 254 ? 2 : 1; watch_index = 0;
        watched[0] = ring + index; parameters[0] = UINT64_C(0x445566778899aabb);
        statuses[0] = 64; controls[0] = ring[index].Control;
        watched[1] = ring + 255; parameters[1] = ring[255].Parameter;
        statuses[1] = ring[255].Status; controls[1] = ring[255].Control;
        CHECK(xhci_queue_trb(0, 1, 0x8899aabb, 0x44556677, 64, TRB_TYPE_NORMAL << 10)
              == 0x200000 + index * 16);
        CHECK(watch_index == watch_count);
        CHECK(ring[index].Control == ((TRB_TYPE_NORMAL << 10) | cycle));
    }
    xhci_driver[0].slot_kbd_rings[1] = ring; xhci_driver[0].slot_kbd_dci[1] = 3;
    xhci_driver[0].slot_kbd_enqueue[1] = 255; xhci_driver[0].slot_kbd_cycle[1] = 1;
    xhci_driver[0].slot_kbd_pending[1] = 3; xhci_driver[0].slot_kbd_ring_phys[1] = 0x200000;
    unsigned char buffer[64];
    xhci_driver[0].slot_kbd_buffers[1][0] = buffer;
    xhci_driver[0].slot_kbd_buffers_phys[1][0] = 0x300000;
    watched[0] = ring; parameters[0] = 0x300000; statuses[0] = 8; controls[0] = ring[0].Control;
    watched[1] = ring + 255; parameters[1] = 0x200000; statuses[1] = 0; controls[1] = ring[255].Control;
    watch_count = 2; watch_index = 0;
    xhci_queue_kbd_request_buf(0, 1, buffer);
    CHECK(watch_index == 2 && xhci_driver[0].slot_kbd_enqueue[1] == 1);
}

static void consumer_cases(void)
{
    xhci_trb_t event = {0}, result, sentinel;
    memset(&sentinel, 0xa5, sizeof(sentinel)); result = sentinel;
    incoming = &event;
    CHECK(!xhci_dma_read_event(&event, 1, &result));
    CHECK(!read_barriers && !memcmp(&result, &sentinel, sizeof(result)));
    event.Control = (TRB_TYPE_TRANSFER_EVENT << 10) | 1;
    CHECK(xhci_dma_read_event(&event, 1, &result));
    CHECK(read_barriers == 1 && result.Parameter == UINT64_C(0xfedcba9876543210) &&
          result.Status == 0x12345678 && result.Control == event.Control);
}

int main(void)
{
    pci_cases(); producer_cases(); consumer_cases();
    printf("XHCI_DMA_HOST checks=%u control_values=65536 ep0_publications=510 keyboard_wraps=1 barriers=%u/%u status=PASS\n",
           checks, write_barriers, read_barriers);
    return 0;
}
