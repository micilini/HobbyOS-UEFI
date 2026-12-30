#ifndef XHCI_DMA_H
#define XHCI_DMA_H
#include "../../../memory/dma_buffer.h"

/* Owned WB RAM on the x86 coherent PCI DMA platform, with PCIe No Snoop
 * disabled before controller start. These are ordering boundaries, not cache
 * maintenance: neither CLFLUSH support nor a cache-line size is required.
 * Write before publishing a cycle bit or ringing a doorbell; read after
 * observing device ownership/completion, before consuming the payload. */
static inline void xhci_dma_write_barrier(void)
{
    __asm__ volatile("mfence" ::: "memory");
#ifdef HOBBYOS_USB_DMA_HOST
#if !__STDC_HOSTED__
#error HOBBYOS_USB_DMA_HOST requires a hosted test
#endif
    extern void xhci_dma_host_barrier(bool write);
    xhci_dma_host_barrier(true);
#endif
}

static inline void xhci_dma_read_barrier(void)
{
    __asm__ volatile("lfence" ::: "memory");
#ifdef HOBBYOS_USB_DMA_HOST
    extern void xhci_dma_host_barrier(bool write);
    xhci_dma_host_barrier(false);
#endif
}

uint64_t xhci_dma_capability_limit(uint32_t hccparams1);
bool xhci_dma_initialize(uint32_t hccparams1);
void *xhci_dma_allocate(size_t bytes, size_t alignment);
uint64_t xhci_dma_address(const void *cpu, size_t bytes);
void *xhci_dma_cpu(uint64_t device_address, size_t bytes);
void *xhci_transfer_allocate(size_t bytes);
bool xhci_transfer_release(void *cpu);
bool xhci_transfer_begin(void *cpu, size_t bytes, dma_buffer_t *buffer, uint64_t *address);
void xhci_transfer_finish(const dma_buffer_t *buffer, bool completed);
#endif
