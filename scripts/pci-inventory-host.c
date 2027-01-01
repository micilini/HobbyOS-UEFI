/* Hosted x86-64 fixture. The production scanner, ECAM catalog, formatter,
 * device names, MSI and coherent DMA code are linked unchanged. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../kernel/src/core/interrupt_vectors.h"
#include "../kernel/src/drivers/device_registry.h"
#include "../kernel/src/drivers/pci.h"
#include "../kernel/src/drivers/pci_ecam.h"
#include "../kernel/src/drivers/serial.h"
#include "../kernel/src/drivers/timer.h"
#include "../kernel/src/drivers/usb/xhci/xhci.h"
#include "../kernel/src/graphics/console.h"
#include "../kernel/src/memory/mmio_mapping.h"
#include "../kernel/src/memory/physical_internal.h"

enum { NONE, START, PREPARE_32, PREPARE_64 };
enum { N_TABLES = 4, TABLE_BYTES = 16384, N_CONFIGS = 1100 };
typedef struct {
    uint64_t address;
    uint64_t generation;
    uint32_t id;
    unsigned action, hc;
    _Alignas(8) uint8_t data[256];
    uint8_t original[256], activated[256];
} endpoint_t;

static AcpiTableEntry links[N_TABLES];
static uint8_t tables[N_TABLES][TABLE_BYTES];
static endpoint_t endpoints[N_CONFIGS];
static _Alignas(8) uint8_t absent[256];
static mapping_view_t views[PCI_ECAM_WINDOW_LIMIT];
static uint32_t supplier_ids[PCI_ECAM_WINDOW_LIMIT];
static device_instance_t snapshot[DEVICE_REGISTRY_LIMIT];
static unsigned nlinks, nconfigs, origins, mappings, releases, accesses, starts, missing;
static unsigned running_checks;
static const char *fault;
static bool sealed, interrupt_ready[XHCI_CONTROLLER_LIMIT];
static endpoint_t *bindings[XHCI_CONTROLLER_LIMIT];
static unsigned candidates;
uint32_t g_bsp_apic_id;

/* Observe attempted mutation too. An extra call rejected by the frozen
 * registry would be invisible to an ordinary before/after byte comparison. */
#define CHECK_MUTATION(name, params, args)            \
    bool __real_device_registry_##name params;        \
    bool __wrap_device_registry_##name params         \
    {                                                \
        assert(!sealed && !device_registry_frozen());\
        return __real_device_registry_##name args;   \
    }
CHECK_MUTATION(add, (uint32_t id), (id))
CHECK_MUTATION(request, (uint32_t id, device_resource_kind_t k, uint64_t first, uint64_t n),
               (id, k, first, n))
CHECK_MUTATION(depend, (uint32_t id, uint32_t supplier), (id, supplier))
CHECK_MUTATION(refuse, (uint32_t id, device_reason_t reason), (id, reason))
CHECK_MUTATION(finish, (uint32_t id, bool success), (id, success))
CHECK_MUTATION(freeze, (void), ())
void __real_device_registry_refresh(void);
void __wrap_device_registry_refresh(void)
{
    assert(!sealed && !device_registry_frozen());
    __real_device_registry_refresh();
}
bool __real_device_registry_begin(uint32_t id);
bool __wrap_device_registry_begin(uint32_t id)
{
    assert(!sealed && !device_registry_frozen());
    if (id >= DEVICE_PCI_ID(0) && id < DEVICE_PCI_ID(PCI_INVENTORY_LIMIT)) {
        const device_instance_t *d = device_registry_find(id);
        assert(d && !d->claimed && d->resource_count == 2 && d->dependency_count == 2);
        assert(d->resources[0].kind == DEVICE_MMIO &&
               (d->resources[0].bytes == (1u << 20) || d->resources[0].bytes == 16384u));
        assert(d->resources[1].kind == DEVICE_VECTOR && d->resources[1].bytes == 1 &&
               candidates < XHCI_CONTROLLER_LIMIT &&
               d->resources[1].first == INT_VECTOR_XHCI + candidates);
        ++candidates;
        assert(d->dependencies[1] == DEVICE_IRQ_RUNTIME_ID);
        for (unsigned i = 0; i < nconfigs; ++i)
            assert(!memcmp(endpoints[i].data,
                           endpoints[i].id ? endpoints[i].activated : endpoints[i].original, 256));
    }
    return __real_device_registry_begin(id);
}

static void providers(void)
{
    if (strcmp(fault, "no-irq")) {
        assert(device_registry_add(DEVICE_IRQ_RUNTIME_ID));
        if (strcmp(fault, "pending-irq")) {
            assert(device_registry_begin(DEVICE_IRQ_RUNTIME_ID));
            assert(device_registry_finish(DEVICE_IRQ_RUNTIME_ID, strcmp(fault, "failed-irq") != 0));
        }
    }
    bool vector = !strcmp(fault, "vector-owner");
    bool ecam = !strcmp(fault, "ecam-owner");
    if (vector || ecam || !strcmp(fault, "bar-owner") || !strcmp(fault, "alternative")) {
        uint32_t id = DEVICE_ACPI_ID(0);
        assert(device_registry_add(id));
        if (vector)
            assert(device_registry_request(id, DEVICE_VECTOR, INT_VECTOR_XHCI, 1));
        else
            assert(device_registry_request(id, DEVICE_MMIO,
                    ecam ? UINT64_C(0xe0080000) : UINT64_C(0x1a0080000), 4096));
        assert(device_registry_begin(id) && device_registry_finish(id, true));
    }
}

static void read_exact(void *out, size_t bytes)
{
    assert(fread(out, 1, bytes, stdin) == bytes);
}

static void input(void)
{
    read_exact(&g_bsp_apic_id, 4);
    read_exact(&nlinks, 4);
    read_exact(&nconfigs, 4);
    assert(nlinks <= N_TABLES && nconfigs <= N_CONFIGS);
    for (unsigned i = 0; i < nlinks; ++i) {
        AcpiTableEntry *link = &links[i];
        read_exact(&link->physical, 8);
        read_exact(&link->length, 4);
        assert(link->length >= 36 && link->length <= TABLE_BYTES);
        read_exact(tables[i], link->length);
        link->index = i;
        link->revision = tables[i][8];
        memcpy(link->signature, tables[i], 4);
        uint8_t sum = 0;
        for (unsigned j = 0; j < link->length; ++j)
            sum += tables[i][j];
        link->status = sum ? ACPI_TABLE_CHECKSUM : ACPI_TABLE_OK;
        if (!sum)
            link->table = (AcpiSdtHeader *)tables[i];
    }
    for (unsigned i = 0; i < nconfigs; ++i) {
        endpoint_t *d = &endpoints[i];
        read_exact(&d->address, 8);
        read_exact(&d->action, 4);
        read_exact(d->data, sizeof(d->data));
        memcpy(d->original, d->data, sizeof(d->data));
    }
    assert(getchar() == EOF);
    memset(absent, 0xff, sizeof(absent));
}

unsigned acpi_inventory_count(void) { assert(!sealed); return nlinks; }
const AcpiTableEntry *acpi_inventory_at(unsigned i)
{
    assert(!sealed);
    return i < nlinks ? &links[i] : NULL;
}
const char *acpi_table_status_name(AcpiTableStatus status)
{
    assert(status == ACPI_TABLE_OK || status == ACPI_TABLE_CHECKSUM);
    return status == ACPI_TABLE_OK ? "ok" : "checksum";
}

bool physical_device_extent_allowed(uint64_t first, uint64_t bytes)
{
    assert(!sealed && bytes);
    return first >= 0x80000000u;
}

bool mmio_origin_resolve(mmio_origin_kind_t kind, uint64_t source, mmio_origin_t *out)
{
    assert(!sealed && kind == MMIO_PCI_ECAM && source);
    ++origins;
    *out = (mmio_origin_t){.kind = kind, .source = source, .generation = 42};
    assert(pci_ecam_extent(source, &out->physical, &out->bytes));
    if (origins == 1 && !strcmp(fault, "origin")) return false;
    if (origins == 1 && !strcmp(fault, "drift")) out->physical += 4096;
    return true;
}

mapping_status_t mmio_mapping_acquire(const mmio_origin_t *o, cache_attribute_t cache,
                                      mapping_view_t *out)
{
    assert(!sealed && o->kind == MMIO_PCI_ECAM && o->generation == 42);
    assert(cache == CACHE_UNCACHED_MINUS && mappings < PCI_ECAM_WINDOW_LIMIT);
    const device_instance_t *d = NULL;
    for (unsigned i = 0; i < pci_ecam_count(); ++i) {
        const pci_ecam_record_t *r = pci_ecam_at(i);
        if (r->status == PCI_ECAM_READY && r->source == o->source)
            d = device_registry_find(DEVICE_ECAM_ID(r->start_bus));
    }
    assert(d && d->state == DEVICE_STARTING && d->claimed && d->owner == d->id);
    assert(d->resource_count == 1 && d->resources[0].kind == DEVICE_MMIO &&
           d->resources[0].first == o->physical && d->resources[0].bytes == o->bytes);
    if (origins == 1 && !strcmp(fault, "mapping")) return MAPPING_EXHAUSTED;
    unsigned i = mappings++;
    supplier_ids[i] = d->id;
    *out = (mapping_view_t){ .physical = o->physical, .bytes = o->bytes,
        .handle = { .generation = 42, .slot = i }, .cpu = absent };
    if (origins == 1 && !strcmp(fault, "view")) out->bytes -= 4096;
    views[i] = *out;
    return MAPPING_OK;
}

mapping_status_t owned_mapping_release(mapping_handle_t h)
{
    assert(!sealed && h.generation == 42 && h.slot == 0 && !strcmp(fault, "view"));
    ++releases;
    return MAPPING_OK;
}

static endpoint_t *endpoint(uint64_t address)
{
    for (unsigned i = 0; i < nconfigs; ++i)
        if (endpoints[i].address == address)
            return &endpoints[i];
    return NULL;
}

bool owned_mapping_subview(mapping_handle_t h, size_t offset, size_t bytes, void **cpu)
{
    assert(!sealed && h.generation == 42 && h.slot < mappings);
    const device_instance_t *supplier = device_registry_find(supplier_ids[h.slot]);
    assert(supplier && supplier->state == DEVICE_READY && supplier->claimed);
    const mapping_view_t *v = &views[h.slot];
    assert(offset < v->bytes && bytes <= v->bytes - offset);
    unsigned reg = offset & 4095u;
    assert(reg + bytes <= 256);
    ++accesses;
    if (h.slot == 0 && !strcmp(fault, "access")) return false;
    endpoint_t *d = endpoint(v->physical + offset - reg);
    if (device_registry_find(DEVICE_PCI_ID(0))) {
        assert(d && (d->action || !strcmp(fault, "command-refused") || !strncmp(fault, "irq-", 4) ||
                     !strcmp(fault, "bar-switch") || !strcmp(fault, "inaccessible")));
        if (!strncmp(fault, "irq-", 4) && !d->action && strcmp(fault, "irq-rearmed"))
            assert(!(d->data[4] & 4));
        if (!strcmp(fault, "irq-rearmed") && (d->data[4] & 4) && ++running_checks == 2)
            d->data[0x5a] |= 1;
        if (!strcmp(fault, "bar-switch"))
            d->original[20] = d->data[20] = 2;
        if (!strcmp(fault, "inaccessible"))
            return false;
    } else {
        assert(!starts);
    }
    *cpu = (d ? d->data : absent) + reg;
    return true;
}

bool xhci_interrupt_state_ready_on(unsigned hc)
{
    assert(hc < XHCI_CONTROLLER_LIMIT && bindings[hc]);
    return interrupt_ready[hc];
}

static unsigned msi_offset(const endpoint_t *d)
{
    unsigned offset = d->original[0x34];
    if (offset == 0x40) offset = d->original[0x41];
    assert(!offset || (offset <= 0xfc && d->data[offset] == 5));
    return offset;
}

static unsigned mask_offset(const endpoint_t *d)
{
    unsigned offset = msi_offset(d);
    assert(offset && (d->data[offset+3] & 1));
    return offset + ((d->data[offset+2] & 0x80) ? 16 : 12);
}

bool xhci_init(unsigned hc, uint64_t base, uint64_t source, uint32_t id, uint64_t generation)
{
    endpoint_t *d = endpoint(source);
    assert(!sealed && d && d->action != NONE && !d->id);
    assert(hc < XHCI_CONTROLLER_LIMIT && !bindings[hc]);
    d->hc = hc;
    d->id = id;
    d->generation = generation;
    bindings[hc] = d;
    const device_instance_t *owner = NULL;
    for (unsigned i = 0; i < device_registry_count(); ++i) {
        const device_instance_t *entry = device_registry_at(i);
        if (entry->state == DEVICE_STARTING) {
            assert(!owner && entry->claimed && entry->owner == entry->id);
            owner = entry;
        }
    }
    assert(owner && owner->resources[0].first == base);
    assert(owner->id == id && owner->generation == generation);
    assert(device_registry_find(owner->dependencies[0])->state == DEVICE_READY);
    assert(device_registry_find(DEVICE_IRQ_RUNTIME_ID)->state == DEVICE_READY);
    assert(owner->resources[1].first == INT_VECTOR_XHCI + hc);
    unsigned before = accesses;
    assert(hc < pci_xhci_planned_count() && pci_xhci_planned_count() <= XHCI_CONTROLLER_LIMIT);
    assert(pci_xhci_activation_matches(hc, base, source, id, generation));
    assert(!pci_xhci_activation_matches(XHCI_CONTROLLER_LIMIT, base, source, id, generation));
    assert(!pci_xhci_activation_matches(hc ^ 1u, base, source, id, generation));
    assert(!pci_xhci_activation_matches(hc, base ^ 4096u, source, id, generation));
    assert(!pci_xhci_activation_matches(hc, base, source ^ 4096u, id, generation));
    assert(!pci_xhci_activation_matches(hc, base, source, id + 1, generation));
    assert(!pci_xhci_activation_matches(hc, base, source, id, generation + 1));
    for (unsigned i = 0; i < hc; ++i) {
        const endpoint_t *other = bindings[i];
        if (!other) continue;
        const device_instance_t *prior = device_registry_find(other->id);
        uint64_t prior_base = prior->resources[0].first;
        assert(!pci_xhci_activation_matches(hc, prior_base, other->address, id, generation));
        assert(!pci_xhci_activation_matches(hc, base, source, other->id, other->generation));
        assert(!pci_xhci_activation_matches(i, prior_base, other->address, other->id, other->generation));
    }
    assert(accesses == before);
    assert(!pci_msi_prepare(source, INT_VECTOR_XHCI + (hc ^ 1u), g_bsp_apic_id));
    ++starts;
    uint64_t physical, bytes;
    assert(pci_discovered_xhci_extent(source, &physical, &bytes));
    assert(physical == base && bytes == owner->resources[0].bytes);
    uint64_t bar;
    memcpy(&bar, d->original + 16, 8);
    assert(base == (bar & ~UINT64_C(15)));
    assert(d->data[4] == 7 && d->data[5] == 4);
    assert(!memcmp(d->data + 6, d->original + 6, 2));
    /* An interrupt source left on is a failure even when polling was chosen. */
    unsigned cap = msi_offset(d);
    assert((!cap || !(d->data[cap+2] & 1)) && !(d->data[0x73] & 0x80));
    if (strstr(fault, "pvm")) {
        unsigned mask = mask_offset(d);
        assert(mask <= 256 && !memcmp(d->data+mask, d->original+mask, 256-mask));
    }
    pci_msi_snapshot_t msi;
    assert(pci_msi_snapshot_on(source, &msi) && !msi.enabled);
    assert((msi.prepared != 0) == (d->action >= PREPARE_32));
    assert(msi.polling == (d->action == START) && msi.device_address == source);
    assert(!pci_msi_enable_prepared_on(source));
    if (msi.prepared) {
        assert(cap && msi.device_address == source && msi.capability_address == source + cap);
        assert(msi.destination_apic_id == g_bsp_apic_id && msi.vector == INT_VECTOR_XHCI + hc);
        uint32_t low;
        memcpy(&low, &d->data[cap+4], 4);
        assert(low == (0xfee00000u | (g_bsp_apic_id << 12)));
        unsigned data = cap + (d->action == PREPARE_64 ? 12 : 8);
        assert(d->data[data] == INT_VECTOR_XHCI + hc && !d->data[data + 1]);
        if (d->action == PREPARE_64)
            assert(!memcmp(d->data + cap + 8, "\0\0\0\0", 4));
    }
    assert(pci_dma_prepare_coherent(source));
    assert(d->data[0x49] == 0 && d->data[0x48] == 1);
    bool failed = !strcmp(fault, "life-failed") || !strcmp(fault, "life-poll-failed") ||
                  (!strcmp(fault, "multi-failed") && hc==0);
    if (failed) {
        assert(pci_xhci_mask_irq(source, id, generation));
        assert(pci_xhci_stop_dma(source, id, generation, 100));
    }
    memcpy(d->activated, d->data, 256);
    interrupt_ready[hc] = !failed && strcmp(fault, "life-unproven");
    return interrupt_ready[hc];
}

void serial_write_all(const char *s) { fputs(s, stdout); }
void console_set_color(uint32_t a, uint32_t b) { (void)a; (void)b; }
void console_print_dec_debug(uint64_t n) { (void)n; }
void console_write_debug(const char *s)
{
    if (!strcmp(s, "[PCI] Error: ACPI MCFG Table not found!\n")) ++missing;
}
void console_write(const char *s)
{
    if (!sealed) {
        assert(!strcmp(s, "[PCI] Inventory not available.\n"));
        return;
    }
    printf("SCREEN %s", s);
}
bool timer_clockevent_snapshot(timer_clockevent_snapshot_t *out)
{
    assert(!sealed);
    out->total_ticks = 24;
    return true;
}
static unsigned clock_reads;
static uint8_t *timed_config;

static void restart_peer(endpoint_t *d)
{
    uint64_t address = d->address;
    bool msi = d->action >= PREPARE_32;
    pci_msi_snapshot_t irq;
    assert(pci_msi_snapshot_on(address, &irq) && irq.device_address == address);
    assert(irq.enabled == msi && irq.polling == !msi);
    interrupt_ready[d->hc] = false;
    assert(pci_xhci_mask_irq(address, d->id, d->generation) && !(d->data[0x5a] & 1));
    assert(pci_xhci_stop_dma(address, d->id, d->generation, 100) && !(d->data[4] & 4));
    assert(pci_xhci_verify_stopped(address, d->id, d->generation));
    assert(pci_xhci_restore_master(address, d->id, d->generation) && (d->data[4] & 4));
    assert(!pci_msi_enable_prepared_on(address));
    interrupt_ready[d->hc] = true;
    assert(pci_msi_enable_prepared_on(address));
    assert(pci_msi_snapshot_on(address, &irq) && irq.enabled == msi);
    if (msi) assert(irq.vector == INT_VECTOR_XHCI + d->hc);
}

uint64_t timer_get_uptime_ms(void)
{
    assert(!sealed);
    if (!timed_config)
        return 22;
    ++clock_reads;
    assert(!(timed_config[4] & 4) && !(timed_config[0x5a] & 1));
    if (!strcmp(fault, "life-frozen-clock"))
        return 22;
    if (clock_reads == 3) {
        if (!strcmp(fault, "life-pending"))
            timed_config[0x4a] = 0;
        if (!strcmp(fault, "life-drift")) {
            timed_config[20] ^= 1;
            timed_config[0x4a] = 0;
        }
        if (!strcmp(fault, "life-master-returns")) {
            timed_config[4] |= 4;
            timed_config[0x4a] = 0;
        }
    }
    if (clock_reads == 1) {
        const device_instance_t *d = device_registry_find(DEVICE_PCI_ID(0));
        uint64_t address = endpoints[0].address;
        assert(!pci_xhci_restore_master(address, d->id, d->generation));
        assert(!pci_xhci_mask_irq(address, d->id, d->generation));
        assert(!pci_msi_enable(address));
        if (!strcmp(fault, "multi-stuck")) {
            /* Another controller must be able to complete a full stop and
             * restart during this controller's transaction drain. */
            uint8_t *busy = timed_config;
            timed_config = NULL;
            restart_peer(bindings[1]);
            timed_config = busy;
            assert(!pci_msi_enable_prepared_on(address));
        }
    }
    return 22 + clock_reads;
}

static void lifecycle(endpoint_t *d)
{
    const device_instance_t *entry = device_registry_find(DEVICE_PCI_ID(0));
    bool stopped = !strcmp(fault, "life-failed") || !strcmp(fault, "life-poll-failed");
    bool failed = stopped || !strcmp(fault, "life-unproven");
    bool msi = d->action >= PREPARE_32;
    uint64_t address = d->address;
    assert(entry && entry->state == (failed ? DEVICE_FAILED : DEVICE_READY));
    uint64_t gen = entry->generation;
    uint32_t id = entry->id;
    uint8_t *c = d->data;
    uint64_t base, bytes;
    assert(entry->claimed && entry->owner == id && entry->resource_count == 2);
    assert(pci_discovered_xhci_extent(address, &base, &bytes));
    assert(base == entry->resources[0].first && bytes == (1u << 20));

    uint8_t original[256];
    memcpy(original, c, sizeof(original));
    unsigned before = accesses;
    assert(!pci_xhci_mask_irq(address + 4096, id, gen));
    assert(!pci_xhci_mask_irq(address, id + 1, gen));
    assert(!pci_xhci_mask_irq(address, id, gen + 1));
    assert(!pci_xhci_stop_dma(address, id + 1, gen, 100));
    assert(!pci_xhci_stop_dma(address, id, gen + 1, 100));
    assert(!pci_xhci_verify_stopped(address + 4096, id, gen));
    assert(!pci_xhci_verify_stopped(address, id + 1, gen));
    assert(!pci_xhci_verify_stopped(address, id, gen + 1));
    assert(!pci_xhci_restore_master(address, id + 1, gen));
    assert(!pci_xhci_restore_master(address, id, gen + 1));
    assert(accesses == before && !memcmp(original, c, sizeof(original)));

    pci_msi_snapshot_t irq;
    assert(pci_msi_snapshot(&irq) && !irq.enabled);
    assert(irq.prepared == (msi && !failed));
    assert(irq.polling == (!msi && !failed));
    assert(pci_xhci_verify_stopped(address, id, gen) == stopped);
    if (failed) {
        interrupt_ready[0] = true;
        assert(pci_msi_enable_prepared() && !(c[0x5a] & 1));
        assert(!pci_msi_enable(address) && !pci_dma_prepare_coherent(address));
    } else {
        assert(pci_msi_enable_prepared() && !!(c[0x5a] & 1) == msi);
    }
    if (!stopped) {
        assert(!pci_xhci_restore_master(address, id, gen));
        assert(!pci_xhci_stop_dma(address, id, gen, 100));
    }

    if (!strcmp(fault, "life-identity")) {
        const unsigned changed[] = {0, 2, 8, 9, 10, 11, 14, 16, 20, 0x34, 0x40, 0x41, 0x42, 0x58};
        for (unsigned i = 0; i < sizeof(changed) / sizeof(*changed); ++i) {
            c[changed[i]] ^= 1;
            memcpy(original, c, 256);
            assert(!pci_xhci_mask_irq(address, id, gen));
            assert(!memcmp(original, c, 256));
            c[changed[i]] ^= 1;
        }
        c[6] ^= 0x10;
        assert(!pci_xhci_mask_irq(address, id, gen));
        c[6] ^= 0x10;
        c[0x41] = 0x40;
        assert(!pci_xhci_mask_irq(address, id, gen));
        c[0x41] = 0x58;
        assert(c[0x5a] & 1);
    }
    if (!strcmp(fault, "life-msix")) {
        c[0x73] = 0x80;
        assert(!pci_xhci_mask_irq(address, id, gen));
        assert(!pci_xhci_stop_dma(address, id, gen, 100));
        assert(!pci_xhci_restore_master(address, id, gen));
        assert(c[0x73] == 0x80);
        c[0x73] = 0;
    }
    interrupt_ready[0] = false;
    bool quiet = pci_xhci_mask_irq(address, id, gen);
    if (!strcmp(fault, "life-mask-refused")) {
        assert(!quiet && (c[0x5a] & 1));
        assert(!pci_xhci_stop_dma(address, id, gen, 100));
        assert(!pci_xhci_restore_master(address, id, gen));
        return;
    }
    assert(quiet && !(c[0x5a] & 1) && pci_msi_snapshot(&irq) && !irq.enabled);
    assert(!pci_msi_enable(address));
    if (!strcmp(fault, "life-timeout") || !strcmp(fault, "life-frozen-clock") ||
        !strcmp(fault, "life-pending") || !strcmp(fault, "life-drift") ||
        !strcmp(fault, "life-master-returns"))
        c[0x4a] = 0x20;
    timed_config = strcmp(fault, "life-stop-refused") ? c : NULL;
    bool drained = pci_xhci_stop_dma(address, id, gen,
                                    !strcmp(fault, "life-deadline") ? 24 : 28);
    timed_config = NULL;
    if (!strcmp(fault, "life-deadline")) {
        assert(!drained && clock_reads == 2 && !pci_xhci_restore_master(address, id, gen));
        return;
    }
    if (!strcmp(fault, "life-stop-refused")) {
        assert(!drained && (c[4] & 4) && !pci_xhci_restore_master(address, id, gen));
        return;
    }
    if (!strcmp(fault, "life-timeout") || !strcmp(fault, "life-frozen-clock") ||
        !strcmp(fault, "life-drift") || !strcmp(fault, "life-master-returns")) {
        assert(!drained && !pci_xhci_restore_master(address, id, gen));
        if (!strcmp(fault, "life-timeout")) assert(clock_reads == 6);
        if (!strcmp(fault, "life-frozen-clock")) assert(clock_reads == 1000000);
        return;
    }
    if (!strcmp(fault, "life-pending")) assert(clock_reads == 4);
    assert(drained && c[4] == 3 && c[5] == 4);
    assert(!memcmp(c+6, d->original+6, 2));
    assert(!pci_dma_prepare_coherent(address));
    assert(pci_xhci_verify_stopped(address, id, gen));
    assert(pci_xhci_stop_dma(address, id, gen, 100));
    if (!strcmp(fault, "life-verify")) {
        const unsigned changed[] = {0, 2, 4, 8, 16, 20, 0x3d, 0x41, 0x42, 0x4a, 0x5a, 0x73};
        for (unsigned i = 0; i < sizeof(changed) / sizeof(*changed); ++i) {
            unsigned index = changed[i];
            unsigned mask = index == 4 ? 4 : index == 0x4a ? 0x20 : index == 0x73 ? 0x80 : 1;
            assert(pci_xhci_verify_stopped(address, id, gen));
            c[index] ^= mask;
            memcpy(original, c, 256);
            assert(!pci_xhci_verify_stopped(address, id, gen));
            assert(!memcmp(original, c, 256));
            c[index] ^= mask;
            assert(!pci_xhci_verify_stopped(address, id, gen));
            assert(!pci_xhci_restore_master(address, id, gen));
            assert(pci_xhci_mask_irq(address, id, gen));
            assert(pci_xhci_stop_dma(address, id, gen, 100));
        }
    }
    if (!strcmp(fault, "life-recheck")) {
        const unsigned changed[] = {0, 2, 4, 8, 16, 20, 0x41, 0x42, 0x4a, 0x5a};
        for (unsigned i = 0; i < sizeof(changed) / sizeof(*changed); ++i) {
            unsigned index = changed[i];
            unsigned mask = index == 0x4a ? 0x20 : 1;
            c[index] ^= mask;
            memcpy(original, c, 256);
            assert(!pci_xhci_restore_master(address, id, gen) && !memcmp(original, c, 256));
            c[index] ^= mask;
            assert(!pci_xhci_restore_master(address, id, gen));
            assert(pci_xhci_stop_dma(address, id, gen, 100));
        }
    }
    if (c[0x34] == 0x40)
        c[0x49] = 8;
    if (msi)
        memset(c + 0x5c, 0xab, d->action == PREPARE_64 ? 10 : 6);
    assert(pci_xhci_verify_stopped(address, id, gen));
    if (strstr(fault, "pvm")) {
        unsigned mask = mask_offset(d);
        c[mask] |= 1;
        assert(!pci_xhci_restore_master(address, id, gen));
        assert((c[mask] & 1) && !(c[4] & 4) && !(c[0x5a] & 1));
        c[mask] &= ~1u;
        assert(!pci_xhci_restore_master(address, id, gen));
        assert(pci_xhci_stop_dma(address, id, gen, 100));
    }
    bool restored = pci_xhci_restore_master(address, id, gen);
    if (!strcmp(fault, "life-restore-refused") || !strcmp(fault, "life-route-refused")) {
        assert(!restored && c[4] == 3 && !(c[0x5a] & 1));
        assert(!pci_xhci_restore_master(address, id, gen));
        return;
    }
    assert(restored && c[4] == 7 && c[5] == 4 && c[0x49] == 0);
    assert(!pci_xhci_verify_stopped(address, id, gen));
    assert(!pci_xhci_restore_master(address, id, gen));
    assert(!memcmp(c+6, d->original+6, 2));
    assert(pci_msi_snapshot(&irq) && irq.prepared == msi && !irq.enabled);
    assert(irq.polling == !msi);
    assert(!pci_msi_enable_prepared() && !(c[0x5a] & 1));
    if (msi) {
        uint32_t addr;
        memcpy(&addr, c + 0x5c, 4);
        assert(addr == (0xfee00000u | (g_bsp_apic_id << 12)));
        assert(c[d->action == PREPARE_64 ? 0x64 : 0x60] == INT_VECTOR_XHCI);
    }
    assert(pci_dma_prepare_coherent(address));
    interrupt_ready[0] = true;
    if (!strcmp(fault, "life-route")) {
        unsigned changed[] = {4, 0x5c, 0x60, 0x64};
        for (unsigned i = 0; i < sizeof(changed)/sizeof(*changed); ++i) {
            unsigned index = changed[i];
            unsigned mask = index == 4 ? 4 : 1;
            c[index] ^= mask;
            assert(!pci_msi_enable_prepared() && !(c[0x5a] & 1));
            c[index] ^= mask;
        }
    }
    assert(pci_msi_enable_prepared() && !!(c[0x5a] & 1) == msi);
    assert(pci_xhci_mask_irq(address, id, gen));
    assert(pci_xhci_stop_dma(address, id, gen, 100));
    assert(!(c[4] & 4) && !(c[0x5a] & 1));
}


static void verify_polling(endpoint_t *d)
{
    uint8_t *c = d->data;
    unsigned cap = msi_offset(d);
    assert(pci_msi_enable_prepared_on(d->address));
    assert(!pci_msi_enable(d->address) && !(c[0x5a] & 1));
    if (c[0x3d]) {
        assert(c[5] & 4);
        c[5] &= ~4u;
        assert(!pci_msi_enable_prepared_on(d->address) && !(c[5] & 4));
        c[5] |= 4;
    }
    if (cap) {
        c[cap+2] |= 1;
        assert(!pci_msi_enable_prepared_on(d->address) && (c[cap+2] & 1));
        c[cap+2] &= ~1u;
        if (strstr(fault, "pvm")) {
            unsigned mask = mask_offset(d);
            if (mask <= 248) {
                assert(c[mask] & 1);
                c[mask] &= ~1u;
                assert(pci_msi_enable_prepared_on(d->address) && !(c[cap+2] & 1));
                c[mask] |= 1;
            }
            assert(!memcmp(c+cap+4, d->original+cap+4, 256-cap-4));
        }
    }
    if (c[0x70] == 0x11) {
        c[0x73] |= 0x80;
        assert(!pci_msi_enable_prepared_on(d->address) && (c[0x73] & 0x80));
        c[0x73] &= ~0x80u;
    }
    c[16] ^= 16;
    assert(!pci_msi_enable_prepared_on(d->address));
    c[16] ^= 16;
    assert(pci_msi_enable_prepared_on(d->address));
}

static void multi_lifecycle(void)
{
    endpoint_t *primary = bindings[0];
    bool failed = !strcmp(fault, "multi-failed");
    pci_msi_snapshot_t irq;
    assert(primary && starts >= 2 && pci_msi_snapshot(&irq));
    assert(irq.device_address == primary->address);
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        endpoint_t *d = bindings[i];
        if (!d) continue;
        assert(!memcmp(d->activated, d->data, 256));
        assert(pci_msi_snapshot_on(d->address, &irq) && !irq.enabled);
        assert(irq.device_address == d->address);
        for (unsigned j = 0; j < XHCI_CONTROLLER_LIMIT; ++j) {
            endpoint_t *other = bindings[j];
            if (!other || other == d) continue;
            unsigned before = accesses;
            assert(!pci_xhci_mask_irq(d->address, other->id, other->generation));
            assert(!pci_xhci_stop_dma(d->address, d->id, other->generation, 100));
            assert(!pci_xhci_verify_stopped(d->address, other->id, d->generation));
            assert(!pci_xhci_restore_master(d->address, other->id, other->generation));
            assert(accesses == before);
        }
        if (!i && failed) {
            assert(!pci_msi_enable_prepared_on(d->address) && !(d->data[4] & 4));
            continue;
        }
        interrupt_ready[i] = false;
        assert(!pci_msi_enable_prepared_on(d->address));
        interrupt_ready[i] = true;
        assert(pci_msi_enable_prepared_on(d->address));
    }
    uint8_t secondary[256];
    if (failed) {
        memcpy(secondary, bindings[1]->data, 256);
        assert(pci_xhci_verify_stopped(primary->address, primary->id, primary->generation));
        assert(pci_xhci_restore_master(primary->address, primary->id, primary->generation));
        assert(!pci_msi_enable_prepared_on(primary->address));
        interrupt_ready[0] = true;
        assert(pci_msi_enable_prepared_on(primary->address));
        assert(!memcmp(secondary, bindings[1]->data, 256));
    }
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        endpoint_t *d = bindings[i];
        if (!d) continue;
        endpoint_t *peer = i ? primary : (bindings[1] ? bindings[1] : bindings[2]);
        memcpy(secondary, peer->data, 256);
        restart_peer(d);
        assert(!memcmp(secondary, peer->data, 256));
    }
    assert(pci_msi_snapshot(&irq) && irq.device_address == primary->address && irq.enabled);
    if (!strcmp(fault, "multi-stuck")) {
        endpoint_t *peer = bindings[1];
        memcpy(secondary, peer->data, 256);
        assert(pci_xhci_mask_irq(primary->address, primary->id, primary->generation));
        timed_config = primary->data;
        timed_config[0x4a] = 0x20;
        assert(!pci_xhci_stop_dma(primary->address, primary->id, primary->generation, 30));
        assert(clock_reads == 8 && !(timed_config[4] & 4) && !(timed_config[0x5a] & 1));
        assert(!memcmp(secondary, peer->data, 256));
        assert(pci_msi_snapshot_on(peer->address, &irq) && irq.enabled);
        assert(!pci_xhci_restore_master(primary->address, primary->id, primary->generation));
        timed_config[0x4a] = 0;
        timed_config = NULL;
        assert(pci_xhci_stop_dma(primary->address, primary->id, primary->generation, 100));
        assert(pci_xhci_restore_master(primary->address, primary->id, primary->generation));
    }
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    fault = argv[1];
    input();
    providers();
    pci_list_devices();
    assert(!origins && !mappings && !accesses && !starts);
    pci_init();
    assert(device_registry_frozen());
    assert(pci_xhci_planned_count() == candidates);
    for (unsigned i = 0; i < XHCI_CONTROLLER_LIMIT; ++i) {
        const endpoint_t *bound = bindings[i];
        if (!bound) continue;
        uint64_t base = device_registry_find(bound->id)->resources[0].first;
        assert(!pci_xhci_activation_matches(i, base, bound->address, bound->id, bound->generation));
    }
    unsigned count = device_registry_count();
    for (unsigned i = 0; i < count; ++i) {
        const device_instance_t *entry = device_registry_at(i);
        assert(entry->generation && entry->state != DEVICE_STARTING);
        memcpy(&snapshot[i], entry, sizeof(*entry));
    }

    pci_msi_snapshot_t unknown;
    assert(!pci_msi_snapshot_on(0, &unknown) && !pci_msi_enable_prepared_on(0));
    assert(!pci_msi_snapshot_on(UINT64_MAX, &unknown) && !pci_msi_enable_prepared_on(UINT64_MAX));
    if (!strncmp(fault, "multi-", 6)) multi_lifecycle();
    unsigned expected = 0;
    for (unsigned i = 0; i < nconfigs; ++i) {
        endpoint_t *d = &endpoints[i];
        uint64_t base, bytes;
        if (d->action == NONE) {
            assert(!pci_discovered_xhci_extent(d->address, &base, &bytes));
            assert(!pci_msi_snapshot_on(d->address, &unknown) && !pci_msi_enable_prepared_on(d->address));
            assert(!pci_msi_prepare(d->address, INT_VECTOR_XHCI, 1));
            assert(!pci_msi_enable(d->address) && !pci_msi_disable(d->address));
            assert(!pci_dma_prepare_coherent(d->address));
            if (!strcmp(fault, "command-refused")) {
                /* Only the preflight mask may survive a refused COMMAND. */
                assert(d->original[0x5a] & 1);
                d->original[0x5a] &= ~1u;
            }
            if (!strncmp(fault, "irq-", 4)) {
                pci_msi_snapshot_t irq;
                assert(!starts && !(d->data[4] & 4));
                assert(pci_msi_snapshot(&irq) && !irq.prepared && !irq.polling && !irq.enabled);
                assert(pci_msi_enable_prepared());
                if (!strcmp(fault, "irq-rearmed")) assert(running_checks == 2);
            }
            assert(!memcmp(d->data, d->original, sizeof(d->data)));
        } else {
            ++expected;
            if (!strncmp(fault, "life-", 5)) {
                puts("===runtime===");
                lifecycle(d);
                puts("LIFECYCLE PASS");
            } else if (d->action >= PREPARE_32) {
                unsigned cap = msi_offset(d);
                if (strstr(fault, "pvm")) {
                    unsigned mask = mask_offset(d);
                    bool race = strstr(fault, "race") != NULL;
                    assert(mask <= 248 && !(d->data[mask] & 1));
                    if (!race) d->data[mask] |= 1;
                    assert(!pci_msi_enable_prepared_on(d->address));
                    assert(!(d->data[cap+2] & 1) && (d->data[mask] & 1));
                    pci_msi_snapshot_t snapshot;
                    assert(pci_msi_snapshot_on(d->address, &snapshot) && !snapshot.enabled && snapshot.prepared);
                    if (race) continue;
                    d->data[mask] &= ~1u;
                }
                if (d->data[0x3d]) {
                    d->data[5] &= ~4u;
                    assert(!pci_msi_enable_prepared_on(d->address) && !(d->data[0x5a] & 1));
                    d->data[5] |= 4;
                }
                assert(pci_msi_enable_prepared_on(d->address) && (d->data[cap+2] & 1));
                assert(pci_msi_disable(d->address) && !(d->data[cap+2] & 1));
                if (strstr(fault, "pvm")) {
                    unsigned mask = mask_offset(d);
                    assert(!memcmp(d->data+mask, d->original+mask, 256-mask));
                }
                d->data[0x41] = 0x40;
                assert(!pci_msi_disable(d->address));
            } else verify_polling(d);
        }
    }
    assert(starts == expected);
    if (!strcmp(fault, "cycle")) {
        assert(nconfigs == 1 && !pci_msi_prepare(endpoints[0].address, INT_VECTOR_XHCI, 1));
        assert(!memcmp(endpoints[0].data, endpoints[0].original, 256));
    }

    /* Change all original bytes, deny every new firmware and ECAM access.
     * Neither a duplicate boot call nor either command may reactivate PCI. */
    sealed = true;
    memset(tables, 0xa5, sizeof(tables));
    memset(endpoints, 0x5a, sizeof(endpoints));
    pci_init();
    puts("===query===");
    pci_list_devices();
    assert(device_registry_count() == count);
    for (unsigned i = 0; i < count; ++i)
        assert(!memcmp(&snapshot[i], device_registry_at(i), sizeof(snapshot[i])));
    puts("===query===");
    pci_list_devices();
    printf("HOST origins=%u mappings=%u releases=%u accesses=%u starts=%u missing=%u\n",
           origins, mappings, releases, accesses, starts, missing);
}
