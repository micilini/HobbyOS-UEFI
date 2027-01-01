#include "pm1_mmio.h"
#include "reset_mmio.h"
#include "../cpu/mmio.h"
#include "../memory/mmio_mapping.h"

_Static_assert(PM1_WORDS == 4 && MMIO_PM1_STATUS_B - MMIO_PM1_CONTROL_A == 3,
               "PM1 word origins");

static mapping_view_t registers[PM1_WORDS];
static unsigned admitted;
static uint64_t descriptor, epoch;

bool power_pm1_extent(uint64_t source, unsigned word, uint64_t *address, uint64_t *bytes)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    if (!address || !bytes || !p || p->control != ACPI_POWER_OK || p->reduced ||
        p->sleep != AML_STATIC_OK || word >= PM1_WORDS) return false;
    uint64_t target = p->pm1.address[word];
    if (!target || (target & 1) || !power_mmio_byte_available(source, target) ||
        !power_mmio_byte_available(source, target + 1)) return false;
    *address = target;
    *bytes = 2;
    return true;
}

bool power_pm1_init(void)
{
    const acpi_power_plan_t *p = acpi_power_plan();
    const void *view;
    uint64_t table, length;
    if (__atomic_load_n(&admitted, __ATOMIC_ACQUIRE) || !p || !acpi_pm1_uses_memory(&p->pm1) ||
        acpi_retained_observe(ACPI_SIG_FADT, &view, &table, &length) != 1) return false;
    mapping_handle_t handles[PM1_WORDS] = {0};
    unsigned mask = 0;
    for (unsigned i = 0; i < PM1_WORDS; ++i) {
        if (!p->pm1.address[i]) continue;
        mmio_origin_t o;
        if (!mmio_origin_resolve(MMIO_PM1_CONTROL_A + i, table, &o) ||
            o.physical != p->pm1.address[i] || o.bytes != 2 ||
            mmio_mapping_acquire(&o, CACHE_UNCACHEABLE, &registers[i]) != MAPPING_OK) goto unwind;
        handles[i] = registers[i].handle;
        if (!mask) epoch = o.generation;
        if (epoch != o.generation) {
            (void)owned_mapping_release(handles[i]);
            goto unwind;
        }
        mask |= 1u << i;
    }
    if (!mmio_mapping_pin_pm1(handles, mask)) goto unwind;
    descriptor = table;
    __atomic_store_n(&admitted, mask, __ATOMIC_RELEASE);
    return true;
unwind:
    for (unsigned i = 0; i < PM1_WORDS; ++i)
        if (mask & (1u << i)) (void)owned_mapping_release(handles[i]);
    return false;
}

bool power_pm1_ready(const acpi_power_plan_t *p)
{
    unsigned mask = __atomic_load_n(&admitted, __ATOMIC_ACQUIRE);
    if (!mask || !p || p != acpi_power_plan()) return false;
    const void *view;
    uint64_t source, length;
    if (acpi_retained_observe(ACPI_SIG_FADT, &view, &source, &length) != 1 ||
        source != descriptor) return false;
    for (unsigned i = 0; i < PM1_WORDS; ++i) {
        if (!!(mask & (1u << i)) != !!p->pm1.address[i]) return false;
        if (!p->pm1.address[i]) continue;
        mmio_origin_t o;
        void *cpu;
        const mapping_view_t *v = &registers[i];
        if (!mmio_origin_resolve(MMIO_PM1_CONTROL_A + i, source, &o) ||
            o.generation != epoch || v->physical != o.physical || v->bytes != o.bytes ||
            !owned_mapping_subview(v->handle, 0, 2, &cpu) || cpu != v->cpu) return false;
    }
    return true;
}

uint16_t power_pm1_read(unsigned bank)
{
    if (bank >= PM1_STATUS_A || !(__atomic_load_n(&admitted, __ATOMIC_ACQUIRE) & (1u << bank)))
        return UINT16_MAX;
    return mmio_read16(registers[bank].cpu);
}

void power_pm1_write(unsigned word, uint16_t value)
{
    if (word >= PM1_WORDS || (word >= PM1_STATUS_A && value != (1u << 15)) ||
        !(__atomic_load_n(&admitted, __ATOMIC_ACQUIRE) & (1u << word))) return;
    mmio_write16(registers[word].cpu, value);
}
