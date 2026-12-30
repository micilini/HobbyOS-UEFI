#include "pci_dma.h"

#define PCI_CONFIG_BYTES 256u
#define PCI_EXPRESS_CAPABILITY 0x10u
#define PCI_EXPRESS_NO_SNOOP (1u << 11)

static uint16_t read16(volatile uint8_t *config, unsigned offset)
{
    return *(volatile uint16_t *)(config + offset);
}

static void write16(volatile uint8_t *config, unsigned offset, uint16_t value)
{
#ifdef HOBBYOS_PCI_DMA_HOST
#if !__STDC_HOSTED__
#error HOBBYOS_PCI_DMA_HOST requires a hosted test
#endif
    extern void pci_dma_host_write16(volatile uint16_t *, uint16_t);
    pci_dma_host_write16((volatile uint16_t *)(config + offset), value);
#else
    *(volatile uint16_t *)(config + offset) = value;
#endif
}

bool pci_dma_require_snoop(volatile void *configuration, size_t bytes,
                           pci_dma_coherence_t *out)
{
    if (!configuration || !out || bytes < PCI_CONFIG_BYTES ||
        ((uintptr_t)configuration & 3u)) return false;
    volatile uint8_t *config = configuration;
    if (read16(config, 0) == UINT16_MAX || (config[0x0e] & 0x7fu)) return false;
    pci_dma_coherence_t result = {0};
    uint64_t visited = 0;
    unsigned offset = (read16(config, 6) & (1u << 4)) ? config[0x34] : 0;
    while (offset) {
        if (offset < 0x40 || offset > 0xfc || (offset & 3u)) return false;
        uint64_t bit = UINT64_C(1) << (offset / 4);
        if (visited & bit) return false;
        visited |= bit;
        if (config[offset] == PCI_EXPRESS_CAPABILITY) {
            if (result.capability || offset > 0xf4 || !(config[offset + 2] & 15u))
                return false;
            result.capability = offset;
        }
        offset = config[offset + 1];
    }
    /* Validate the complete list before any configuration write. A conventional
     * PCI function without PCIe capability cannot issue PCIe No Snoop requests. */
    if (result.capability) {
        unsigned control = result.capability + 8u;
        result.before = read16(config, control);
        write16(config, control, result.before & (uint16_t)~PCI_EXPRESS_NO_SNOOP);
        result.after = read16(config, control);
        if (result.after != (result.before & (uint16_t)~PCI_EXPRESS_NO_SNOOP)) return false;
    }
    *out = result;
    return true;
}
