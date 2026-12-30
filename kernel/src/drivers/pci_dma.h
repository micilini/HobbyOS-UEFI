#ifndef HOBBYOS_PCI_DMA_H
#define HOBBYOS_PCI_DMA_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint16_t capability, before, after;
} pci_dma_coherence_t;

/* A present, naturally aligned conventional endpoint configuration mapping.
 * The caller owns the stopped controller. x86 PCI DMA is coherent provided
 * the endpoint cannot request No Snoop. No address translation is changed. */
bool pci_dma_require_snoop(volatile void *configuration, size_t bytes,
                           pci_dma_coherence_t *out);
#endif
