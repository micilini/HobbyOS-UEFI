#ifndef XHCI_SLOT_PAGES_H
#define XHCI_SLOT_PAGES_H

#include "xhci_dma.h"
#include "xhci.h"
#include "../../../libc/memory.h"

/* Pages stay owned by the DMA session, never by a caller or a keyboard.
 * Adjacent connections also get distinct ring addresses. Reuse requires
 * Disable Slot completion, event retirement and exclusive setup below. */
enum {
    SLOT_DEVICE_CONTEXT, SLOT_ADDRESS_CONTEXT, SLOT_CONTROL_RING,
    SLOT_EVALUATE_CONTEXT, SLOT_INTERRUPT_RING, SLOT_INTERRUPT_CONTEXT,
    SLOT_REPORT_BASE, SLOT_PAGE_COUNT = SLOT_REPORT_BASE + XHCI_KBD_PIPE_DEPTH
};

typedef struct {
    void *pages[2][SLOT_PAGE_COUNT];
    uint32_t issued;
    unsigned bank;
    bool configuring, disconnected;
    /* A consumed transfer error fences this EP0 until Disable Slot. The
     * retained page survives bank rotation until controller retirement. */
    bool control_blocked;
    mapping_handle_t retained_control;
} xhci_slot_pages_t;
_Static_assert(SLOT_PAGE_COUNT <= 32, "slot page mask");
static xhci_slot_pages_t slot_pages[XHCI_CONTROLLER_LIMIT][64];

/* Use only inside the single enumerator's claim on this slot. Disable
 * cannot retire its banks until the enumerator returns the claim. */
static void *xhci_slot_page(unsigned hc, uint8_t slot, unsigned role)
{
    if (hc >= XHCI_CONTROLLER_LIMIT || !slot || slot >= 64 || role >= SLOT_PAGE_COUNT)
        return NULL;
    xhci_slot_pages_t *s = &slot_pages[hc][slot];
    uint32_t bit = 1u << role;
    if (!s->configuring || (s->issued & bit)) return NULL;
    void **page = &s->pages[s->bank][role];
    if (!*page) *page = xhci_dma_allocate(hc, 4096, 4096);
    if (!*page) return NULL;
    s->issued |= bit;
    memset(*page, 0, 4096);
    return *page;
}

#endif
