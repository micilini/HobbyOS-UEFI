#include "pci.h"
#include "pci_ecam.h"
#include "pci_dma.h"
#include "pci_descriptors.h"
#include "device_registry.h"
#include "../memory/mmio_mapping.h"
#include "../memory/physical_internal.h"
#include "../graphics/console.h"
#include "../libc/string.h"
#include "../core/idt.h"
#include "../apic/lapic.h"
#include "../smp/smp_topology.h"
#include "../drivers/usb/xhci/xhci.h"
#include "../drivers/timer.h"
#include "../drivers/serial.h"

#define CONSOLE_COLOR_DEBUG 0xFFAAAAAA
#define CONSOLE_COLOR_RED 0xFFFF0000
#define CONSOLE_COLOR_GREEN 0xFF00FF00

enum {
    PCI_COMMAND_MEMORY = 1u << 1, PCI_COMMAND_MASTER = 1u << 2,
    PCI_COMMAND_INTX_DISABLE = 1u << 10,
    PCI_STATUS_CAPABILITIES = 1u << 4, PCIE_TRANSACTIONS_PENDING = 1u << 5,
    PCIE_DEVICE_STATUS = 0x0au, PCI_MSIX_ENABLE = 1u << 15,
    PCI_DRAIN_POLL_LIMIT = 1000000u
};

typedef struct {
    uint64_t visited;
    uint8_t msi, msix, express;
    uint16_t msi_format, express_flags;
} pci_capabilities_t;

typedef enum {
    PCI_BOOT, PCI_MASKING, PCI_IRQ_MASKED, PCI_DRAINED, PCI_RESTORED
} pci_service_state_t;

typedef struct {
    pci_msi_snapshot_t msi, boot_msi;
    uint64_t function, base, bytes, generation;
    uint32_t id;
    unsigned hc;
    pci_capabilities_t capabilities;
    pci_service_state_t service;
    uint16_t stopped_command;
    bool control_busy;
} pci_controller_t;

static pci_controller_t controllers[XHCI_CONTROLLER_LIMIT];

static pci_controller_t *pci_controller(uint64_t source)
{
    if (!source) return NULL;
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i)
        if (source == __atomic_load_n(&controllers[i].function, __ATOMIC_ACQUIRE))
            return &controllers[i];
    return NULL;
}

/* Never wait behind a transition or hold an IRQ lock across a hardware poll. */
static bool pci_control_enter(pci_controller_t *c)
{
    return c && !__atomic_exchange_n(&c->control_busy, true, __ATOMIC_ACQUIRE);
}

static void pci_control_leave(pci_controller_t *c)
{
    __atomic_store_n(&c->control_busy, false, __ATOMIC_RELEASE);
}

/* A failed activation retains its reservation. The frozen discovery result
 * alone never authorizes DMA or interrupt reactivation. */
static const device_instance_t *pci_xhci_claim(const pci_controller_t *c)
{
    if (!c) return NULL;
    const device_instance_t *d = device_registry_find(c->id);
    if (!d || d->generation != c->generation || d->owner != d->id || !d->claimed ||
        d->resource_count != 2 || d->resources[0].kind != DEVICE_MMIO ||
        d->resources[0].first != c->base || d->resources[0].bytes != c->bytes ||
        d->resources[1].kind != DEVICE_VECTOR || d->resources[1].bytes != 1 ||
        d->resources[1].first != INT_VECTOR_XHCI + c->hc ||
        (d->state != DEVICE_STARTING && d->state != DEVICE_READY && d->state != DEVICE_FAILED))
        return NULL;
    return d;
}

static pci_controller_t *pci_control_claim(uint64_t source, uint32_t owner, uint64_t generation)
{
    pci_controller_t *c = pci_controller(source);
    const device_instance_t *d = pci_xhci_claim(c);
    return d && d->id == owner && d->generation == generation && pci_control_enter(c)
           ? c : NULL;
}

/* Initial attachment precedes any BAR mapping or controller reset. A live
 * reservation for another index must never authorize a second attachment. */
bool pci_xhci_activation_matches(unsigned hc, uint64_t base, uint64_t source,
                                 uint32_t owner, uint64_t generation)
{
    if (hc >= XHCI_CONTROLLER_LIMIT) return false;
    const pci_controller_t *c = pci_controller(source);
    const device_instance_t *d = pci_xhci_claim(c);
    return d && d->state == DEVICE_STARTING && c->hc == hc && c->base == base &&
           d->id == owner && d->generation == generation;
}

static mapping_view_t g_ecam_views[PCI_ECAM_WINDOW_LIMIT];
static unsigned g_ecam_count;

/* Enumeration and interrupt-time MSI access share persistent ECAM views.
 * Register reads never allocate, map, or wait while holding a driver lock. */
static void *pci_pointer(uint64_t physical, size_t bytes)
{
    for (unsigned i = 0; i < g_ecam_count; ++i) {
        const mapping_view_t *v = &g_ecam_views[i];
        if (physical >= v->physical && physical - v->physical < v->bytes &&
            bytes <= v->bytes - (physical - v->physical)) {
            void *cpu;
            if (owned_mapping_subview(v->handle, physical - v->physical, bytes, &cpu)) return cpu;
        }
    }
    return NULL;
}


static char *pci_progress_append_text(char *out, const char *text)
{
    while (*text)
        *out++ = *text++;
    return out;
}

static char *pci_progress_append_u64(char *out, uint64_t value)
{
    char reverse[21];
    uint32_t count = 0;
    do {
        reverse[count++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (count)
        *out++ = reverse[--count];
    return out;
}

static void pci_progress(const char *stage, const char *detail)
{
    timer_clockevent_snapshot_t event = {0};
    (void)timer_clockevent_snapshot(&event);
    char line[208];
    char *p = pci_progress_append_text(line, "[BOOT][PROGRESS] stage=");
    p = pci_progress_append_text(p, stage);
    p = pci_progress_append_text(p, " monotonic_ms=");
    p = pci_progress_append_u64(p, timer_get_uptime_ms());
    p = pci_progress_append_text(p, " clockevent_ticks=");
    p = pci_progress_append_u64(p, event.total_ticks);
    if (detail && *detail) {
        p = pci_progress_append_text(p, " ");
        p = pci_progress_append_text(p, detail);
    }
    *p++ = '\n';
    *p = 0;
    serial_write_all(line);
}

static volatile uint16_t *pci_word(volatile uint8_t *config, unsigned offset)
{
    return (volatile uint16_t *)(config + offset);
}

/* Validate the complete conventional list. A bad list or a disappearing
 * PCIe capability cannot be treated as a conventional PCI endpoint.
 * An initially occupied word must not be read, even as a list header. */
static bool pci_capabilities_except(volatile uint8_t *config, pci_capabilities_t *out,
                                    uint64_t occupied)
{
    pci_capabilities_t caps = {0};
    uint16_t status = *pci_word(config, 6);
    if (status == UINT16_MAX || *pci_word(config, 4) == UINT16_MAX)
        return false;
    unsigned offset = 0;
    if (status & PCI_STATUS_CAPABILITIES)
    {
        offset = config[0x34];
        if (!offset)
            return false;
    }
    while (offset)
    {
        if (offset < 0x40 || offset > 0xfc || (offset & 3u) ||
            (occupied & (UINT64_C(1) << (offset / 4u))))
            return false;
        unsigned words = 1;
        uint16_t flags = *pci_word(config, offset + 2u);
        switch (config[offset])
        {
            case 0x05:
                if (caps.msi || flags == UINT16_MAX)
                    return false;
                caps.msi = offset;
                caps.msi_format = flags & (PCI_MSI_CTL_64BIT | PCI_MSI_CTL_PERVEC_MASK);
                words = (flags & PCI_MSI_CTL_64BIT) ? 4 : 3;
                if (flags & PCI_MSI_CTL_PERVEC_MASK) words += 2;
                break;
            case 0x10:
                if (caps.express || offset > 0xf4 || !(flags & 15u) || flags == UINT16_MAX)
                    return false;
                caps.express = offset;
                caps.express_flags = flags;
                words = 3;
                break;
            case 0x11:
                if (caps.msix || flags == UINT16_MAX || offset > 0xf4)
                    return false;
                caps.msix = offset;
                words = 3;
                break;
            case 0xff:
                return false;
        }
        /* Do not let another header alias a control, route or status word.
         * A short MSI can be masked but pci_program_msi rejects its route. */
        uint64_t range = ((UINT64_C(1) << words) - 1u) << (offset / 4u);
        if (occupied & range)
            return false;
        occupied |= range;
        caps.visited |= UINT64_C(1) << (offset / 4u);
        offset = config[offset + 1u];
    }
    *out = caps;
    return true;
}

static bool pci_capabilities(volatile uint8_t *config, pci_capabilities_t *out)
{
    return pci_capabilities_except(config, out, 0);
}

static volatile uint8_t *pci_xhci_config(const pci_controller_t *c);

static bool pci_alternate_irqs_quiet(pci_controller_t *c, volatile uint8_t *config)
{
    /* The HC enables its interrupter even in timer polling mode. A function
     * with an interrupt pin must not fall back to an unowned INTx line. */
    if (config[0x3d] && !(*pci_word(config, 4) & PCI_COMMAND_INTX_DISABLE))
        return false;
    return !c->capabilities.msix ||
           !(*pci_word(config, c->capabilities.msix + 2u) & PCI_MSIX_ENABLE);
}

static bool pci_irq_quiet(pci_controller_t *c, volatile uint8_t *config)
{
    return pci_alternate_irqs_quiet(c, config) &&
           (!c->capabilities.msi ||
            !(*pci_word(config, c->capabilities.msi + 2u) & PCI_MSI_CTL_ENABLE));
}

static bool pci_mask_msi(pci_controller_t *c, volatile uint8_t *config)
{
    if (c->capabilities.msi)
    {
        volatile uint16_t *control = pci_word(config, c->capabilities.msi + 2u);
        uint16_t value = *control;
        if (value == UINT16_MAX)
            return false;
        if (value & PCI_MSI_CTL_ENABLE)
            *control = (uint16_t)(value & ~PCI_MSI_CTL_ENABLE);
        c->msi.enabled = (*control & PCI_MSI_CTL_ENABLE) != 0;
    }
    return pci_irq_quiet(c, config);
}

bool pci_dma_prepare_coherent(uint64_t device_addr)
{
    pci_controller_t *c = pci_controller(device_addr);
    const device_instance_t *d = pci_xhci_claim(c);
    if (!d || !pci_control_enter(c))
        return false;
    pci_dma_coherence_t state;
    bool admitted = (c->service == PCI_BOOT && d->state == DEVICE_STARTING) ||
                    c->service == PCI_RESTORED;
    bool ready = admitted && pci_dma_require_snoop(pci_xhci_config(c), 256, &state);
    pci_control_leave(c);
    if (!ready) return false;
    char line[160];
    char *p = pci_progress_append_text(line, "[PCI][DMA] policy=coherent-snooped capability=");
    p = pci_progress_append_u64(p, state.capability);
    p = pci_progress_append_text(p, " before=");
    p = pci_progress_append_u64(p, state.before);
    p = pci_progress_append_text(p, " after=");
    p = pci_progress_append_u64(p, state.after);
    p = pci_progress_append_text(p, " status=PASS\n");
    *p = 0;
    serial_write_all(line);
    return true;
}

/* One message uses mask bit zero. Preserve the firmware mask and poll if
 * that message is blocked or the mask/pending pair does not fit in config. */
static bool pci_msi_vector_open(pci_controller_t *c, volatile uint8_t *config)
{
    if (!(c->capabilities.msi_format & PCI_MSI_CTL_PERVEC_MASK))
        return true;
    unsigned mask = c->capabilities.msi +
                    ((c->capabilities.msi_format & PCI_MSI_CTL_64BIT) ? 16u : 12u);
    return mask <= 256u - 8u && !(*(volatile uint32_t *)(config + mask) & 1u);
}

/* Configure one vector while masked. The saved destination is reused only
 * after a fresh stop proof. No MSI-X table is programmed by this driver. */
static bool pci_program_msi(pci_controller_t *c, volatile uint8_t *config, uint8_t vector, uint32_t destination_apic_id)
{
    unsigned offset = c->capabilities.msi;
    if (!offset || vector != INT_VECTOR_XHCI + c->hc || destination_apic_id > UINT8_MAX ||
        !pci_msi_vector_open(c, config))
        return false;
    volatile uint8_t *cap = config + offset;
    volatile uint16_t *msg_ctl_p = pci_word(cap, 2);
    uint16_t msg_ctl = *msg_ctl_p;
    bool is_64bit = (msg_ctl & PCI_MSI_CTL_64BIT) != 0;
    if (offset > 256u - (is_64bit ? 14u : 10u))
        return false;
    volatile uint32_t *msg_addr_lo_p = (volatile uint32_t *)(cap + 0x04);
    volatile uint32_t *msg_addr_hi_p = is_64bit ? (volatile uint32_t *)(cap + 0x08) : NULL;
    volatile uint16_t *msg_data_p = pci_word(cap, is_64bit ? 0x0c : 0x08);
    msg_ctl &= (uint16_t)~(PCI_MSI_CTL_ENABLE | PCI_MSI_CTL_MME_MASK);
    *msg_ctl_p = msg_ctl;
    if (*msg_ctl_p != msg_ctl)
        return false;
    *msg_addr_lo_p = 0xFEE00000u | (destination_apic_id << 12);
    if (msg_addr_hi_p)
        *msg_addr_hi_p = 0;
    *msg_data_p = (uint16_t)(vector & 0xFFu);
    return *msg_ctl_p == msg_ctl &&
           *msg_addr_lo_p == (0xFEE00000u | (destination_apic_id << 12)) &&
           (!msg_addr_hi_p || *msg_addr_hi_p == 0) && *msg_data_p == vector &&
           pci_msi_vector_open(c, config);
}

bool pci_msi_prepare(uint64_t device_addr, uint8_t vector, uint32_t destination_apic_id)
{
    pci_controller_t *c = pci_controller(device_addr);
    const device_instance_t *d = pci_xhci_claim(c);
    if (!d || d->state != DEVICE_STARTING || vector != INT_VECTOR_XHCI + c->hc || !pci_control_enter(c))
        return false;
    volatile uint8_t *config = pci_xhci_config(c);
    bool prepared = c->service == PCI_BOOT && config && pci_mask_msi(c, config) &&
                    pci_program_msi(c, config, vector, destination_apic_id);
    if (prepared)
    {
        c->boot_msi = (pci_msi_snapshot_t){
            .device_address = device_addr,
            .capability_address = device_addr + c->capabilities.msi,
            .destination_apic_id = destination_apic_id,
            .vector = vector, .prepared = 1
        };
        c->msi = c->boot_msi;
    }
    pci_control_leave(c);
    if (!prepared)
    {
        console_set_color(CONSOLE_COLOR_RED, CONSOLE_COLOR_BLACK);
        console_write_debug("[PCI] MSI preparation rejected.\n");
        return false;
    }
    console_set_color(CONSOLE_COLOR_GREEN, CONSOLE_COLOR_BLACK);
    console_write_debug("[PCI] MSI Prepared: vector=");
    console_print_dec_debug(vector);
    console_write_debug(" apic_id=");
    console_print_dec_debug(destination_apic_id);
    console_write_debug("\n");
    return true;
}

static bool pci_enable_service(pci_controller_t *c, bool allow_polling)
{
    const device_instance_t *d = pci_xhci_claim(c);
    bool polling = allow_polling && c->msi.polling;
    if (!d || (!c->msi.prepared && !polling) || c->msi.device_address != c->function ||
        !((c->service == PCI_BOOT && d->state == DEVICE_READY) || c->service == PCI_RESTORED) ||
        !xhci_interrupt_state_ready_on(c->hc))
        return false;
    volatile uint8_t *config = pci_xhci_config(c);
    if (!config ||
        (*pci_word(config, 4) & (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER)) !=
            (PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER))
        return false;
    if (polling)
        return pci_irq_quiet(c, config);
    if (!c->capabilities.msi || !pci_alternate_irqs_quiet(c, config) ||
        !pci_msi_vector_open(c, config))
        return false;
    volatile uint8_t *cap = config + c->capabilities.msi;
    bool wide = (c->capabilities.msi_format & PCI_MSI_CTL_64BIT) != 0;
    if (*(volatile uint32_t *)(cap + 4) != (0xFEE00000u | (c->msi.destination_apic_id << 12)) ||
        (wide && *(volatile uint32_t *)(cap + 8) != 0) ||
        *pci_word(cap, wide ? 12 : 8) != c->msi.vector)
        return false;
    volatile uint16_t *control = pci_word(config, c->capabilities.msi + 2u);
    uint16_t value = (*control & ~PCI_MSI_CTL_MME_MASK) | PCI_MSI_CTL_ENABLE;
    *control = value;
    c->msi.enabled = *control == value;
    if (c->msi.enabled && !pci_msi_vector_open(c, config))
    {
        if (pci_xhci_config(c) == config)
            (void)pci_mask_msi(c, config);
        return false;
    }
    return c->msi.enabled != 0;
}

bool pci_msi_enable(uint64_t device_addr)
{
    pci_controller_t *c = pci_controller(device_addr);
    if (!pci_control_enter(c)) return false;
    bool enabled = pci_enable_service(c, false);
    pci_control_leave(c);
    return enabled;
}

bool pci_msi_disable(uint64_t device_addr)
{
    pci_controller_t *c = pci_controller(device_addr);
    const device_instance_t *d = pci_xhci_claim(c);
    if (!d || !pci_control_enter(c)) return false;
    bool active = (c->service == PCI_BOOT && d->state == DEVICE_READY) ||
                  c->service == PCI_RESTORED;
    volatile uint8_t *config = active && c->capabilities.msi ? pci_xhci_config(c) : NULL;
    bool disabled = config && pci_mask_msi(c, config);
    pci_control_leave(c);
    return disabled;
}

static bool pci_release_interrupts(pci_controller_t *c, bool optional)
{
    if (!pci_control_enter(c)) return false;
    bool prepared = c->msi.prepared != 0;
    bool ok = (optional && !prepared && !c->msi.polling) || pci_enable_service(c, true);
    pci_control_leave(c);
    if (prepared && ok)
        console_write_debug("[PCI] MSI service release complete.\n");
    return ok;
}

bool pci_msi_enable_prepared_on(uint64_t source)
{
    return pci_release_interrupts(pci_controller(source), false);
}

bool pci_msi_enable_prepared(void)
{
    return pci_release_interrupts(&controllers[0], true);
}

static bool pci_snapshot(pci_controller_t *c, pci_msi_snapshot_t *out)
{
    if (!out || !pci_control_enter(c)) return false;
    *out = c->msi;
    pci_control_leave(c);
    return true;
}

bool pci_msi_snapshot_on(uint64_t source, pci_msi_snapshot_t *out)
{
    return pci_snapshot(pci_controller(source), out);
}

bool pci_msi_snapshot(pci_msi_snapshot_t *out)
{
    return pci_snapshot(&controllers[0], out);
}

bool pci_discovered_xhci_extent(uint64_t source, uint64_t *physical, uint64_t *bytes)
{
    pci_controller_t *c = pci_controller(source);
    if (!physical || !bytes || !pci_xhci_claim(c))
        return false;
    *physical = c->base;
    *bytes = c->bytes;
    return true;
}

typedef struct
{
    const pci_ecam_record_t *record;
    const char *scan;
    uint32_t id;
} pci_window_t;

typedef struct
{
    uint64_t physical, aperture, bytes;
    unsigned hc;
    uint32_t id, ecam;
    uint32_t bars[PCI_ENDPOINT_BARS];
    uint16_t vendor, device;
    uint8_t bus, slot, function, class_code, subclass, prog_if;
    uint8_t header_type, bar_count, line, pin, revision;
    bool matches_xhci;
    const char *xhci, *msi;
} pci_function_t;

enum { PCI_NEW, PCI_SCANNING, PCI_PUBLISHED };
static unsigned g_pci_state;
static pci_window_t g_windows[PCI_ECAM_RECORD_LIMIT];
static unsigned g_view_record[PCI_ECAM_WINDOW_LIMIT];
static pci_function_t g_functions[PCI_INVENTORY_LIMIT];
static unsigned g_records, g_present, g_omitted, g_errors, g_xhci_deferred;

/* Decode the saved words only. Assigning all ones to size a BAR would
 * modify a device whose driver has not acquired anything yet. */
typedef enum { BAR_NONE, BAR_IO, BAR_MMIO32, BAR_MMIO64, BAR_MMIO20, BAR_INVALID } pci_bar_kind_t;
typedef struct {
    uint64_t base;
    pci_bar_kind_t kind;
} pci_bar_t;

static pci_bar_t pci_bar(const pci_function_t *f, unsigned index)
{
    if (index >= f->bar_count)
        return (pci_bar_t){0};
    uint32_t low = f->bars[index];
    if (!low || low == UINT32_MAX)
        return (pci_bar_t){0};
    if (low & 1u)
        return (pci_bar_t){low & ~3u, BAR_IO};

    uint64_t base = low & ~15u;
    switch ((low >> 1) & 3u)
    {
        case 0: return (pci_bar_t){base, BAR_MMIO32};
        case 1: return (pci_bar_t){base, BAR_MMIO20};
        case 2:
            if (index + 1u < f->bar_count)
                return (pci_bar_t){base | ((uint64_t)f->bars[index+1] << 32), BAR_MMIO64};
            break;
    }
    return (pci_bar_t){low, BAR_INVALID};
}

/* Keep a conservative upper bound, never an inferred hardware size. A BAR
 * is naturally aligned and must end before the next assigned memory BAR.
 * The QEMU xHCI exposes a 16 KiB aperture even in a large free window. */
static uint64_t pci_register_bytes(const pci_function_t *item, uint64_t base)
{
    uint64_t bytes = item->vendor == 0x1b36 && item->device == 0x000d
                     ? UINT64_C(16384) : PCI_XHCI_REGISTER_BYTES;
    while (base & (bytes - 1u)) bytes >>= 1;
    for (unsigned i = 0; i < g_present; ++i) {
        const pci_function_t *f = &g_functions[i];
        for (unsigned j = 0; j < f->bar_count; ++j) {
            pci_bar_t other = pci_bar(f, j);
            if (other.kind == BAR_MMIO64) ++j;
            if (other.kind != BAR_MMIO64 && other.kind != BAR_MMIO32 &&
                other.kind != BAR_MMIO20) continue;
            if (other.base > base)
                while (bytes > other.base - base) bytes >>= 1;
        }
    }
    return bytes;
}

static void pci_match_drivers(void)
{
    unsigned next_hc = 0;
    for (unsigned i = 0; i < g_present; ++i)
    {
        pci_function_t *item = &g_functions[i];
        item->matches_xhci = item->class_code == 0x0c && item->subclass == 3 &&
                             item->prog_if == 0x30;
        uint32_t id = DEVICE_PCI_ID(i);
        if (!device_registry_add(id))
        {
            if (item->matches_xhci) item->xhci = "registration_failed";
            ++g_errors;
            continue;
        }
        item->id = id;
        if (!device_registry_depend(id, item->ecam))
        {
            if (item->matches_xhci) item->xhci = "dependency_failed";
            ++g_errors;
            continue;
        }
        if (!item->matches_xhci)
        {
            device_registry_refuse(id, DEVICE_NO_DRIVER);
            continue;
        }

        pci_bar_t bar = pci_bar(item, 0);
        uint64_t bytes = pci_register_bytes(item, bar.base);
        if (item->header_type || (bar.kind != BAR_MMIO32 && bar.kind != BAR_MMIO64) ||
            !bar.base || (bar.base & 4095u) || bytes < 4096u ||
            bar.base > PHYSICAL_ADDRESS_LIMIT - bytes ||
            !physical_device_extent_allowed(bar.base, bytes))
        {
            device_registry_refuse(id, DEVICE_INVALID_RESOURCE);
            item->xhci = "invalid_bar";
            ++g_errors;
            continue;
        }
        if (next_hc == XHCI_CONTROLLER_LIMIT) {
            device_registry_refuse(id, DEVICE_CAPACITY);
            item->xhci = "controller_limit";
            ++g_xhci_deferred;
            ++g_errors;
            continue;
        }
        item->hc = next_hc++;
        if (!device_registry_depend(id, DEVICE_IRQ_RUNTIME_ID) ||
            !device_registry_request(id, DEVICE_MMIO, bar.base, bytes) ||
            !device_registry_request(id, DEVICE_VECTOR, INT_VECTOR_XHCI + item->hc, 1))
        {
            item->xhci = "request_failed";
            ++g_errors;
            continue;
        }
        item->aperture = bar.base;
        item->bytes = bytes;
    }
}

static bool pci_function_matches(const pci_function_t *item, volatile uint8_t *config)
{
    const volatile PciDeviceHeader *header = (const volatile PciDeviceHeader *)config;
    return config && header->VendorID == item->vendor && header->DeviceID == item->device &&
           (header->HeaderType & 0x7fu) == item->header_type &&
           header->Class == item->class_code && header->Subclass == item->subclass &&
           header->ProgIF == item->prog_if && header->RevisionID == item->revision &&
           config[0x3d] == item->pin && item->pin <= 4 &&
           *(volatile uint32_t *)(config + 0x10) == item->bars[0] &&
           (!(item->bars[0] & 4u) || *(volatile uint32_t *)(config + 0x14) == item->bars[1]);
}

static volatile uint8_t *pci_xhci_config(const pci_controller_t *c)
{
    const pci_function_t *item = &g_functions[c->id - DEVICE_PCI_ID(0)];
    volatile uint8_t *config = pci_pointer(item->physical, 256);
    pci_capabilities_t caps;
    if (!pci_function_matches(item, config) || !pci_capabilities(config, &caps) ||
        caps.visited != c->capabilities.visited || caps.msi != c->capabilities.msi ||
        caps.msix != c->capabilities.msix || caps.express != c->capabilities.express ||
        caps.msi_format != c->capabilities.msi_format ||
        caps.express_flags != c->capabilities.express_flags)
        return NULL;
    return config;
}

bool pci_xhci_mask_irq(uint64_t source, uint32_t owner, uint64_t generation)
{
    pci_controller_t *c = pci_control_claim(source, owner, generation);
    if (!c) return false;
    bool drained = c->service == PCI_DRAINED;
    c->service = PCI_MASKING;
    volatile uint8_t *config = pci_xhci_config(c);
    bool quiet = config && pci_mask_msi(c, config) && pci_xhci_config(c) == config &&
                 pci_irq_quiet(c, config);
    if (quiet)
        c->service = drained ? PCI_DRAINED : PCI_IRQ_MASKED;
    pci_control_leave(c);
    return quiet;
}

static bool pci_transactions_idle(pci_controller_t *c, volatile uint8_t *config)
{
    /* PCIe reports outstanding non-posted requests. A conventional PCI
     * function has no such bit. Neither case replaces the HC halt proof. */
    return !c->capabilities.express ||
           !(*pci_word(config, c->capabilities.express + PCIE_DEVICE_STATUS) &
             PCIE_TRANSACTIONS_PENDING);
}

static bool pci_stopped(pci_controller_t *c, volatile uint8_t *config)
{
    return config && pci_xhci_config(c) == config && pci_irq_quiet(c, config) &&
           *pci_word(config, 4) == c->stopped_command && pci_transactions_idle(c, config);
}

static bool pci_drain_master(pci_controller_t *c, uint64_t deadline_ms)
{
    if (c->service != PCI_IRQ_MASKED && c->service != PCI_DRAINED)
        return false;
    c->service = PCI_IRQ_MASKED;
    volatile uint8_t *config = pci_xhci_config(c);
    if (!config) return false;
    volatile uint16_t *command = pci_word(config, 4);
    uint16_t before = *command;
    if (before == UINT16_MAX || !(before & PCI_COMMAND_MEMORY))
        return false;
    c->stopped_command = before & (uint16_t)~PCI_COMMAND_MASTER;
    if (before != c->stopped_command)
        *command = c->stopped_command;
    if (*command != c->stopped_command || !pci_irq_quiet(c, config))
        return false;
    for (unsigned poll = 0; poll < PCI_DRAIN_POLL_LIMIT; ++poll)
    {
        if (timer_get_uptime_ms() >= deadline_ms)
            return false;
        if (pci_transactions_idle(c, config))
        {
            if (!pci_stopped(c, config) || timer_get_uptime_ms() >= deadline_ms)
                return false;
            c->service = PCI_DRAINED;
            return true;
        }
        __asm__ volatile("pause");
    }
    return false;
}

bool pci_xhci_stop_dma(uint64_t source, uint32_t owner, uint64_t generation,
                       uint64_t deadline_ms)
{
    pci_controller_t *c = pci_control_claim(source, owner, generation);
    if (!c) return false;
    bool stopped = pci_drain_master(c, deadline_ms);
    pci_control_leave(c);
    return stopped;
}

bool pci_xhci_verify_stopped(uint64_t source, uint32_t owner, uint64_t generation)
{
    pci_controller_t *c = pci_control_claim(source, owner, generation);
    if (!c) return false;
    bool stopped = c->service == PCI_DRAINED && pci_stopped(c, pci_xhci_config(c));
    if (!stopped && c->service == PCI_DRAINED)
        c->service = PCI_MASKING;
    pci_control_leave(c);
    return stopped;
}

static bool pci_restore_master(pci_controller_t *c)
{
    if (c->service != PCI_DRAINED)
        return false;
    /* Consume the proof on every attempt, even if a readback fails. */
    c->service = PCI_IRQ_MASKED;
    volatile uint8_t *config = pci_xhci_config(c);
    pci_dma_coherence_t coherence;
    if (!pci_stopped(c, config) || !pci_dma_require_snoop(config, 256, &coherence))
        return false;
    if (c->boot_msi.prepared &&
        !pci_program_msi(c, config, c->boot_msi.vector, c->boot_msi.destination_apic_id))
        return false;
    if (!pci_stopped(c, config))
        return false;

    volatile uint16_t *command = pci_word(config, 4);
    uint16_t running = c->stopped_command | PCI_COMMAND_MASTER;
    *command = running;
    if (*command != running || pci_xhci_config(c) != config || !pci_irq_quiet(c, config))
    {
        if (pci_xhci_config(c) == config)
            *command = c->stopped_command;
        return false;
    }
    c->msi = c->boot_msi;
    c->service = PCI_RESTORED;
    return true;
}

bool pci_xhci_restore_master(uint64_t source, uint32_t owner, uint64_t generation)
{
    pci_controller_t *c = pci_control_claim(source, owner, generation);
    if (!c) return false;
    bool restored = pci_restore_master(c);
    pci_control_leave(c);
    return restored;
}

static bool pci_start_xhci(pci_function_t *item)
{
    pci_controller_t *c = &controllers[item->hc];
    c->hc = item->hc;
    volatile uint8_t *config = pci_pointer(item->physical, 256);
    if (!pci_function_matches(item, config) || !pci_capabilities(config, &c->capabilities))
    {
        item->xhci = "configuration_changed";
        return false;
    }

    /* Disable legacy delivery before clearing a firmware MSI route. Never
     * enable bus mastering to discover whether interrupts can be silenced.
     * Use 16-bit accesses because Status is adjacent and write-one-to-clear. */
    c->id = item->id;
    volatile uint16_t *command = pci_word(config, 4);
    uint16_t original = *command;
    if (item->pin && !(original & PCI_COMMAND_INTX_DISABLE))
    {
        original |= PCI_COMMAND_INTX_DISABLE;
        *command = original;
    }
    if (*command != original || !pci_alternate_irqs_quiet(c, config) ||
        !pci_mask_msi(c, config) || pci_xhci_config(c) != config || !pci_irq_quiet(c, config))
        goto irq_unverified;

    const uint16_t memory_and_master = PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER;
    *command = original | memory_and_master;
    if (*command != (original | memory_and_master))
    {
        *command = original;
        item->xhci = "command_failed";
        return false;
    }

    c->generation = device_registry_find(item->id)->generation;
    c->base = item->aperture;
    c->bytes = item->bytes;
    __atomic_store_n(&c->function, item->physical, __ATOMIC_RELEASE);
    console_write_debug("[PCI] Preparing MSI in masked service state...\n");
    bool prepared = pci_msi_prepare(item->physical, INT_VECTOR_XHCI + c->hc, g_bsp_apic_id);
    /* An unavailable route and a failed mask both return false. Neither
     * starting the HC nor polling is safe without positive readback. */
    if (pci_xhci_config(c) != config)
        goto irq_unverified;
    if (!pci_irq_quiet(c, config) || *command != (original | memory_and_master))
    {
        *command = original;
        goto irq_unverified;
    }
    item->msi = prepared ? "prepared" : "unavailable";
    if (!prepared)
    {
        c->boot_msi = (pci_msi_snapshot_t){ .device_address = item->physical, .polling = 1 };
        c->msi = c->boot_msi;
        console_write_debug("[PCI] IRQ sources disabled. Using timer polling.\n");
    }

    pci_progress("PCI_SCAN_PROGRESS", "component=xhci action=begin");
    if (!xhci_init(c->hc, item->aperture, item->physical, item->id, c->generation))
    {
        /* Boot service release must skip this driver. Recovery may re-arm
         * only the saved route, after an independently confirmed stop. */
        c->msi.prepared = 0;
        c->msi.polling = 0;
        item->xhci = "start_failed";
        pci_progress("PCI_SCAN_PROGRESS", "component=xhci action=failed");
        return false;
    }
    item->xhci = "started";
    pci_progress("PCI_SCAN_PROGRESS", "component=xhci action=complete");
    return true;

irq_unverified:
    __atomic_store_n(&c->function, 0, __ATOMIC_RELEASE);
    c->msi = c->boot_msi = (pci_msi_snapshot_t){0};
    item->msi = "unsafe";
    item->xhci = "irq_unverified";
    return false;
}

unsigned pci_xhci_planned_count(void)
{
    unsigned count = 0;
    for (unsigned i = 0; i < g_present; ++i)
        if (g_functions[i].aperture) ++count;
    return count;
}

static void pci_activate_drivers(void)
{
    for (unsigned i = 0; i < g_present; ++i)
    {
        pci_function_t *item = &g_functions[i];
        if (!item->aperture)
            continue;
        if (!device_registry_begin(item->id))
        {
            const device_instance_t *d = device_registry_find(item->id);
            item->xhci = d && d->state == DEVICE_WAITING ? "waiting" : "reservation_failed";
            ++g_errors;
            continue;
        }
        bool started = pci_start_xhci(item);
        if (!device_registry_finish(item->id, started) || !started)
            ++g_errors;
    }
}

static bool pci_scan_window(unsigned view_index)
{
    const mapping_view_t *view = &g_ecam_views[view_index];
    const pci_window_t *window = &g_windows[g_view_record[view_index]];
    const pci_ecam_record_t *r = window->record;
    /* The view starts at base + (start_bus << 20). Widen before advancing
     * past the inclusive end so that 255 terminates rather than wrapping. */
    for (unsigned bus = r->start_bus; bus <= r->end_bus; ++bus)
    {
        for (unsigned slot = 0; slot < 32u; ++slot)
        {
            unsigned functions = 1;
            for (unsigned fn = 0; fn < functions; ++fn)
            {
                size_t offset = ((bus - r->start_bus) << 20) | (slot << 15) | (fn << 12);
                void *config;
                if (!owned_mapping_subview(view->handle, offset, 256, &config) || !config)
                    return false;
                const volatile PciDeviceHeader *header = config;
                uint16_t vendor = header->VendorID;
                if (vendor == UINT16_MAX || !vendor)
                    continue;
                if (!fn && (header->HeaderType & 0x80u))
                    functions = 8;
                if (g_present == PCI_INVENTORY_LIMIT)
                {
                    ++g_omitted;
                    continue;
                }

                pci_function_t *item = &g_functions[g_present++];
                *item = (pci_function_t){
                    .physical = view->physical + offset, .ecam = window->id,
                    .vendor = vendor, .device = header->DeviceID,
                    .bus = bus, .slot = slot, .function = fn,
                    .class_code = header->Class, .subclass = header->Subclass,
                    .header_type = header->HeaderType & 0x7fu, .revision = header->RevisionID,
                    .prog_if = header->ProgIF, .xhci = "none", .msi = "none"
                };
                volatile uint8_t *raw = config;
                /* Line and pin are firmware observations, not routed GSIs. */
                item->line = raw[0x3c];
                item->pin = raw[0x3d];
                switch (item->header_type)
                {
                    case 0: item->bar_count = PCI_ENDPOINT_BARS; break;
                    case 1: item->bar_count = 2; break;
                    case 2: item->bar_count = 1; break;
                }
                volatile uint32_t *bars = (volatile uint32_t *)(raw + 0x10);
                for (unsigned n = 0; n < item->bar_count; ++n)
                    item->bars[n] = bars[n];
            }
        }
    }
    return true;
}

static const char *pci_map_window(unsigned index)
{
    const pci_ecam_record_t *r = g_windows[index].record;
    uint32_t id = DEVICE_ECAM_ID(r->start_bus);
    if (!device_registry_add(id))
        return "registration_failed";
    g_windows[index].id = id;
    mmio_origin_t origin;
    if (r->segment || g_ecam_count >= PCI_ECAM_WINDOW_LIMIT ||
        !mmio_origin_resolve(MMIO_PCI_ECAM, r->source, &origin) ||
        origin.kind != MMIO_PCI_ECAM || origin.source != r->source ||
        origin.physical != r->first || origin.bytes != r->bytes)
    {
        device_registry_refuse(id, DEVICE_INVALID_RESOURCE);
        return "origin_failed";
    }
    if (!device_registry_request(id, DEVICE_MMIO, origin.physical, origin.bytes) ||
        !device_registry_begin(id))
        return "reservation_failed";

    mapping_view_t view;
    if (mmio_mapping_acquire(&origin, CACHE_UNCACHED_MINUS, &view) != MAPPING_OK)
    {
        device_registry_finish(id, false);
        return "mapping_failed";
    }
    if (!view.cpu || view.physical != r->first || view.bytes != r->bytes)
    {
        (void)owned_mapping_release(view.handle);
        device_registry_finish(id, false);
        return "invalid_view";
    }
    if (!device_registry_finish(id, true))
    {
        (void)owned_mapping_release(view.handle);
        return "registration_failed";
    }
    g_ecam_views[g_ecam_count] = view;
    g_view_record[g_ecam_count++] = index;
    return NULL;
}

static void pci_discover(void)
{
    pci_ecam_init();
    g_records = pci_ecam_count();
    if (!g_records)
    {
        console_set_color(CONSOLE_COLOR_RED, CONSOLE_COLOR_BLACK);
        console_write_debug("[PCI] Error: ACPI MCFG Table not found!\n");
        return;
    }
    console_write_debug("PCI: MCFG Table found. Parsing entries...\n");

    /* Catalog rows are immutable from pci_ecam_init onward. Preserve the
     * firmware order for reports and use ascending BDF order for probing. */
    for (unsigned i = 0; i < g_records; ++i)
    {
        const pci_ecam_record_t *r = pci_ecam_at(i);
        g_windows[i] = (pci_window_t){ .record = r, .scan = "skipped" };
        if (r->status != PCI_ECAM_READY && r->status != PCI_ECAM_DUPLICATE &&
            r->status != PCI_ECAM_CONTAINED)
            ++g_errors;
    }
    for (unsigned bus = 0; bus <= UINT8_MAX; ++bus)
    {
        for (unsigned i = 0; i < g_records; ++i)
        {
            const pci_ecam_record_t *r = g_windows[i].record;
            if (r->status != PCI_ECAM_READY || r->start_bus != bus)
                continue;
            const char *failure = pci_map_window(i);
            if (failure)
            {
                g_windows[i].scan = failure;
                ++g_errors;
            }
        }
    }

    /* Publish no additional views once a driver may read them. */
    if (!g_ecam_count)
        pci_progress("PCI_SCAN_PROGRESS", "component=segment action=skipped");
    for (unsigned i = 0; i < g_ecam_count; ++i)
    {
        pci_progress("PCI_SCAN_PROGRESS", "component=segment action=begin");
        bool complete = pci_scan_window(i);
        g_windows[g_view_record[i]].scan = complete ? "complete" : "access_failed";
        if (!complete)
            ++g_errors;
    }
}

static const char *pci_status(void)
{
    if (!g_records)
        return "MCFG_MISSING";
    return (g_omitted || g_errors) ? "PARTIAL" : "COMPLETE";
}

static void pci_describe_bars(const pci_function_t *item, char *text, size_t bytes)
{
    static const char *const names[] = { "none", "io", "mmio32", "mmio64", "mmio20", "invalid" };
    size_t used = 0;
    for (unsigned i = 0; i < item->bar_count; ++i)
    {
        pci_bar_t bar = pci_bar(item, i);
        if (bar.kind == BAR_NONE)
            continue;
        int n = ksnprintf(text + used, bytes - used, "%s%u:%s@0x%llx", used ? "," : "",
                          i, names[bar.kind], (unsigned long long)bar.base);
        if (n < 0 || (size_t)n >= bytes - used)
        {
            ksnprintf(text, bytes, "overflow");
            return;
        }
        used += (size_t)n;
        if (bar.kind == BAR_MMIO64)
            ++i;
    }
    if (!used)
        ksnprintf(text, bytes, "none");
}

static void pci_report_owner(uint32_t id, char *text, size_t bytes)
{
    const device_instance_t *d = id ? device_registry_find(id) : NULL;
    ksnprintf(text, bytes, "id=%u generation=%llu state=%s reason=%s owner=%u supplier=%u claimed=%u",
              id, (unsigned long long)(d ? d->generation : 0),
              d ? device_state_name(d->state) : "unregistered",
              d ? device_reason_name(d->reason) : "registration_failed",
              d ? d->owner : 0, d ? d->supplier : 0, d && d->claimed ? 1u : 0u);
}

static void pci_report_ecam(unsigned index, const char *source, bool command)
{
    const pci_window_t *w = &g_windows[index];
    char owner[192], line[336];
    pci_report_owner(w->id, owner, sizeof(owner));
    ksnprintf(line, sizeof(line), "[PCI_ECAM] source=%s index=%u %s first=0x%llx bytes=0x%llx\n",
              source, index, owner, (unsigned long long)w->record->first,
              (unsigned long long)w->record->bytes);
    serial_write_all(line);
    if (command)
    {
        ksnprintf(line, sizeof(line), "  ECAM %s\n", owner);
        console_write(line);
    }
}

static void pci_report_instance(const pci_function_t *f, const char *source, bool command)
{
    char owner[192], bars[PCI_ENDPOINT_BARS * 32u + 1u], line[608];
    pci_report_owner(f->id, owner, sizeof(owner));
    pci_describe_bars(f, bars, sizeof(bars));
    const char *driver = f->matches_xhci ? "xhci" : "none";
    uint32_t irq = f->aperture ? DEVICE_IRQ_RUNTIME_ID : 0;
    uint64_t bytes = f->bytes;
    unsigned vector = f->aperture ? INT_VECTOR_XHCI + f->hc : 0;
    ksnprintf(line, sizeof(line),
              "[PCI_INSTANCE] source=%s bdf=0000:%02x:%02x.%u %s driver=%s ecam=%u irq=%u "
              "mmio=0x%llx bytes=0x%llx vector=%u line=%u pin=%u bars=%s\n",
              source, f->bus, f->slot, f->function, owner, driver, f->ecam, irq,
              (unsigned long long)f->aperture, (unsigned long long)bytes,
              vector, f->line, f->pin, bars);
    serial_write_all(line);
    if (command)
    {
        ksnprintf(line, sizeof(line),
                  "  driver=%s %s\n  ecam=%u irq=%u line=%u pin=%u bars=%s\n",
                  driver, owner, f->ecam, irq, f->line, f->pin, bars);
        console_write(line);
        if (f->aperture)
        {
            ksnprintf(line, sizeof(line), "  mmio=0x%llx bytes=0x%llx vector=%u\n",
                      (unsigned long long)f->aperture, (unsigned long long)bytes, vector);
            console_write(line);
        }
    }
}

/* Only the source tag differs between the boot record and a shell query.
 * The interactive labels and serial facts are both from this snapshot. */
static void pci_report(bool command)
{
    const char *source = command ? "command" : "boot";
    char line[512];
    ksnprintf(line, sizeof(line), "[PCI][BEGIN] source=%s records=%u functions=%u\n",
              source, g_records, g_present);
    serial_write_all(line);
    for (unsigned i = 0; i < g_records; ++i)
    {
        const pci_ecam_record_t *r = g_windows[i].record;
        const char *decision = pci_ecam_status_name(r->status);
        const char *scan = g_windows[i].scan;
        const char *acpi = acpi_table_status_name(r->acpi_status);
        ksnprintf(line, sizeof(line),
                  "[PCI][MCFG] source=%s index=%u table_index=%u table=0x%llx length=%u "
                  "table_copies=%u entry_index=%u entry=0x%llx copies=%u segment=%u start=%u "
                  "end=%u base=0x%llx first=0x%llx bytes=0x%llx canonical=0x%llx "
                  "acpi=%s decision=%s scan=%s\n",
                  source, i, r->table_index, (unsigned long long)r->table_physical, r->table_bytes,
                  r->table_copies, r->entry_index, (unsigned long long)r->source, r->copies,
                  r->segment, r->start_bus, r->end_bus, (unsigned long long)r->base,
                  (unsigned long long)r->first, (unsigned long long)r->bytes,
                  (unsigned long long)r->canonical_source, acpi, decision, scan);
        serial_write_all(line);
        if (command)
        {
            ksnprintf(line, sizeof(line),
                      "MCFG[%u] table=0x%llx length=%u copies=%u acpi=%s\n",
                      r->table_index, (unsigned long long)r->table_physical,
                      r->table_bytes, r->table_copies, acpi);
            console_write(line);
            if (r->entry_index != PCI_ECAM_NO_ENTRY)
            {
                ksnprintf(line, sizeof(line),
                          "  entry[%u]=0x%llx segment=%u buses=%u..%u base=0x%llx\n"
                          "  first=0x%llx bytes=0x%llx copies=%u canonical=0x%llx\n",
                          r->entry_index, (unsigned long long)r->source, r->segment,
                          r->start_bus, r->end_bus, (unsigned long long)r->base,
                          (unsigned long long)r->first, (unsigned long long)r->bytes,
                          r->copies, (unsigned long long)r->canonical_source);
                console_write(line);
            }
            ksnprintf(line, sizeof(line), "  decision=%s scan=%s\n", decision, scan);
            console_write(line);
        }
        if (r->status == PCI_ECAM_READY)
            pci_report_ecam(i, source, command);
    }
    for (unsigned i = 0; i < g_present; ++i)
    {
        const pci_function_t *f = &g_functions[i];
        ksnprintf(line, sizeof(line),
                  "[PCI][FUNCTION] source=%s index=%u bdf=0000:%02x:%02x.%u "
                  "vendor=0x%04x device=0x%04x class=0x%02x subclass=0x%02x progif=0x%02x "
                  "physical=0x%llx xhci=%s msi=%s\n",
                  source, i, f->bus, f->slot, f->function, f->vendor, f->device,
                  f->class_code, f->subclass, f->prog_if, (unsigned long long)f->physical,
                  f->xhci, f->msi);
        serial_write_all(line);
        if (command)
        {
            ksnprintf(line, sizeof(line), "0000:%02x:%02x.%u  %04x:%04x  %s / %s / %s\n",
                      f->bus, f->slot, f->function, f->vendor, f->device,
                      pci_get_vendor_name(f->vendor), pci_get_device_name(f->vendor, f->device),
                      pci_get_class_name(f->class_code));
            console_write(line);
            if (f->matches_xhci)
            {
                ksnprintf(line, sizeof(line), "  xhci=%s msi=%s\n", f->xhci, f->msi);
                console_write(line);
            }
        }
        pci_report_instance(f, source, command);
    }
    ksnprintf(line, sizeof(line),
              "[PCI][END] source=%s status=%s records=%u windows=%u functions=%u "
              "omitted=%u errors=%u xhci_deferred=%u\n",
              source, pci_status(), g_records, g_ecam_count, g_present,
              g_omitted, g_errors, g_xhci_deferred);
    serial_write_all(line);
    if (command)
        console_write(line);
}

void pci_init(void)
{
    unsigned expected = PCI_NEW;
    if (!__atomic_compare_exchange_n(&g_pci_state, &expected, PCI_SCANNING, false,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;
    pci_progress("PCI_BEGIN", "source=MCFG");
    console_set_color(CONSOLE_COLOR_DEBUG, CONSOLE_COLOR_BLACK);
    console_write_debug("PCI: Searching for ACPI MCFG table...\n");
    pci_discover();
    pci_match_drivers();
    pci_activate_drivers();
    if (!device_registry_freeze())
    {
        serial_write_all("[PCI_REGISTRY] source=boot status=FREEZE_FAILED\n");
        pci_progress("PCI_SCAN_COMPLETE", "status=PARTIAL");
        return;
    }
    pci_report(false);
    char detail[40];
    ksnprintf(detail, sizeof(detail), "status=%s", pci_status());
    pci_progress("PCI_SCAN_COMPLETE", detail);
    __atomic_store_n(&g_pci_state, PCI_PUBLISHED, __ATOMIC_RELEASE);
}

bool pci_inventory_summary(pci_summary_t *out)
{
    if (!out || __atomic_load_n(&g_pci_state, __ATOMIC_ACQUIRE) != PCI_PUBLISHED ||
        !device_registry_frozen()) return false;
    *out = (pci_summary_t){
        .status = pci_status(), .functions = g_present, .omitted = g_omitted,
        .errors = g_errors, .deferred = g_xhci_deferred, .controllers = pci_xhci_planned_count()
    };
    return true;
}

void *pci_root_reset_byte(uint8_t slot, uint8_t function, uint16_t offset)
{
    /* Exclude the standard configuration header, including COMMAND, BARs
     * and bridge routing. Only functions without a driver may participate. */
    if (slot >= 32 || function >= 8 || offset < 0x40 || offset >= 4096 ||
        __atomic_load_n(&g_pci_state, __ATOMIC_ACQUIRE) != PCI_PUBLISHED ||
        !device_registry_frozen())
        return NULL;

    const pci_function_t *item = NULL;
    for (unsigned i = 0; i < g_present; ++i)
    {
        const pci_function_t *f = &g_functions[i];
        if (!f->bus && f->slot == slot && f->function == function)
        {
            if (item || f->id != DEVICE_PCI_ID(i)) return NULL;
            item = f;
        }
    }
    if (!item || item->header_type > 1 || item->matches_xhci || item->ecam != DEVICE_ECAM_ID(0))
        return NULL;
    const device_instance_t *d = device_registry_find(item->id);
    const device_instance_t *owner = device_registry_find(item->ecam);
    if (!d || d->claimed || d->state != DEVICE_REFUSED || d->reason != DEVICE_NO_DRIVER ||
        d->dependency_count != 1 || d->dependencies[0] != item->ecam ||
        !owner || owner->state != DEVICE_READY || !owner->claimed || owner->owner != item->ecam ||
        owner->resource_count != 1 || owner->resources[0].kind != DEVICE_MMIO)
        return NULL;

    /* The successful scan pins this entire window. Do not take a mapping
     * lock or create a new view after the other processors have parked. */
    for (unsigned i = 0; i < g_ecam_count; ++i)
    {
        const pci_window_t *w = &g_windows[g_view_record[i]];
        if (w->id != item->ecam) continue;
        const mapping_view_t *v = &g_ecam_views[i];
        uint64_t first, bytes;
        size_t page = ((size_t)slot << 15) | ((size_t)function << 12);
        if (strcmp(w->scan, "complete") || w->record->segment || w->record->start_bus ||
            !pci_ecam_extent(w->record->source, &first, &bytes) ||
            first != owner->resources[0].first || bytes != owner->resources[0].bytes ||
            first != v->physical || bytes != v->bytes || !v->cpu ||
            page + 4096 > bytes || item->physical != first + page)
            return NULL;
        uint8_t *config = (uint8_t *)v->cpu + page;
        /* Exclude the reset word from the capability walk. It must not
         * overlap a capability header or known interrupt control block.
         * Legacy PCI functions do not decode extended configuration. */
        uint64_t reserved = offset < 256 ? UINT64_C(1) << (offset / 4) : 0;
        pci_capabilities_t caps;
        if (!pci_function_matches(item, config) ||
            !pci_capabilities_except(config, &caps, reserved) ||
            (offset >= 256 && !caps.express))
            return NULL;
        return config + offset;
    }
    return NULL;
}

void pci_list_devices(void)
{
    if (__atomic_load_n(&g_pci_state, __ATOMIC_ACQUIRE) != PCI_PUBLISHED ||
        !device_registry_frozen())
    {
        console_write("[PCI] Inventory not available.\n");
        return;
    }
    pci_report(true);
}
