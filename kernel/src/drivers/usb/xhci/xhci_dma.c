#include "xhci_dma.h"
#include "../../../core/panic.h"

static dma_session_t controller[XHCI_CONTROLLER_LIMIT];

uint64_t xhci_dma_capability_limit(uint32_t hccparams1)
{ return (hccparams1 & 1u) ? UINT64_MAX : UINT32_MAX; }

bool xhci_dma_session_open(unsigned hc, uint32_t id, uint64_t generation, uint32_t hccparams1)
{
    return hc < XHCI_CONTROLLER_LIMIT && dma_session_open(&controller[hc], (dma_owner_t){id, generation},
                            xhci_dma_capability_limit(hccparams1));
}

bool xhci_dma_session_close(unsigned hc, uint32_t id, uint64_t generation)
{
    return hc < XHCI_CONTROLLER_LIMIT && dma_session_close(&controller[hc], (dma_owner_t){id, generation});
}

bool xhci_dma_session_retire(unsigned hc, uint32_t id, uint64_t generation, bool stopped, bool drained)
{
    return hc < XHCI_CONTROLLER_LIMIT && dma_session_retire(&controller[hc], (dma_owner_t){id, generation}, stopped, drained);
}

bool xhci_dma_session_snapshot(unsigned hc, uint32_t id, uint64_t generation, xhci_dma_snapshot_t *out)
{
    return hc < XHCI_CONTROLLER_LIMIT && dma_session_snapshot(&controller[hc], (dma_owner_t){id, generation}, out);
}

#if __STDC_HOSTED__
bool xhci_dma_initialize(uint32_t hccparams1)
{
    return xhci_dma_session_open(0, 1, 1, hccparams1);
}
#endif

void *xhci_dma_allocate(unsigned hc, size_t bytes, size_t alignment)
{
    dma_buffer_t buffer;
    if (hc >= XHCI_CONTROLLER_LIMIT || dma_session_allocate(&controller[hc], bytes, alignment, true, &buffer) != MAPPING_OK) return NULL;
    return buffer.cpu;
}

uint64_t xhci_dma_address(unsigned hc, const void *cpu, size_t bytes)
{
    dma_buffer_t buffer;
    uint64_t address;
    if (hc >= XHCI_CONTROLLER_LIMIT || !dma_session_lookup(&controller[hc], cpu, bytes, &buffer, &address))
        kpanic("xHCI address is outside an owned device buffer");
    return address;
}

void *xhci_dma_cpu(unsigned hc, uint64_t device_address, size_t bytes)
{
    void *cpu;
    if (hc >= XHCI_CONTROLLER_LIMIT || !dma_session_device_view(&controller[hc], device_address, bytes, &cpu))
        kpanic("xHCI device context is outside an owned buffer");
    return cpu;
}

void *xhci_transfer_allocate(unsigned hc, size_t bytes)
{
    dma_buffer_t buffer;
    if (hc >= XHCI_CONTROLLER_LIMIT || dma_session_allocate(&controller[hc], bytes, 64, false, &buffer) != MAPPING_OK) return NULL;
    return buffer.cpu;
}

bool xhci_transfer_release(unsigned hc, void *cpu)
{
    dma_buffer_t buffer;
    uint64_t address;
    return hc < XHCI_CONTROLLER_LIMIT && dma_session_lookup(&controller[hc], cpu, 1, &buffer, &address) && cpu == buffer.cpu &&
           dma_session_release(&controller[hc], buffer.handle);
}

bool xhci_transfer_begin(unsigned hc, void *cpu, size_t bytes, dma_buffer_t *buffer, uint64_t *address)
{
    return hc < XHCI_CONTROLLER_LIMIT && dma_session_begin(&controller[hc], cpu, bytes, buffer, address);
}

void xhci_transfer_finish(unsigned hc, const dma_buffer_t *buffer, bool completed)
{
    /* A late or duplicate observation cannot complete a different handle. */
    if (hc >= XHCI_CONTROLLER_LIMIT) return;
    (void)dma_session_finish(&controller[hc], buffer, completed);
}

bool xhci_retain_port_status(unsigned hc, const dma_buffer_t *buffer)
{
    return hc < XHCI_CONTROLLER_LIMIT && buffer && buffer->requested_bytes == 4 &&
           dma_session_retain_rejected(&controller[hc], buffer);
}

bool xhci_isolate_retained_status(unsigned hc, const dma_buffer_t *buffer)
{
    return hc < XHCI_CONTROLLER_LIMIT && buffer && buffer->requested_bytes == 4 &&
           dma_session_isolate_retained(&controller[hc], buffer);
}
