#include "../core/lock_validator.h"
#include "cpu_local.h"
#include "../cpu/cpu.h"
#include "../core/idt.h"
#include "../core/panic.h"
#include "../drivers/serial.h"
#include "../libc/string.h"
#include "../memory/gdt.h"
#include "../memory/paging.h"

static cpu_local_t g_cpu_local[HOBBYOS_MAX_CPUS];
static uint32_t g_cpu_local_prepared;
static uint32_t g_cpu_local_runtime;

bool cpu_local_emergency_slot(cpu_slot_t *slot)
{
    uint32_t apic;
    if (!slot) return false;
    *slot = CPU_SLOT_INVALID;
    return cpu_local_arch_id(&apic) &&
           smp_cpu_slot_from_apic_id(apic, slot);
}

void cpu_local_exception_enter(void)
{
    cpu_slot_t slot;
    if (!cpu_local_emergency_slot(&slot) || !cpu_local_remote(slot)) return;
    if (g_cpu_local[slot].exception_depth == UINT32_MAX)
        kpanic("CPU local: exception depth overflow");
    ++g_cpu_local[slot].exception_depth;
}

void cpu_local_exception_exit(void)
{
    lock_validator_exception_exit();
    cpu_slot_t slot;
    if (!cpu_local_emergency_slot(&slot) || !cpu_local_remote(slot)) return;
    if (!g_cpu_local[slot].exception_depth)
        kpanic("CPU local: exception depth underflow");
    --g_cpu_local[slot].exception_depth;
}

bool cpu_local_gdt_reload_allowed(void)
{
    if (!__atomic_load_n(&g_cpu_local_prepared, __ATOMIC_ACQUIRE))
        return !cpu_local_runtime_ready();
    cpu_slot_t slot;
    return cpu_local_emergency_slot(&slot) && slot < g_cpu_count &&
           !__atomic_load_n(&g_cpu_local[slot].bound, __ATOMIC_ACQUIRE);
}

const cpu_local_t *cpu_local_remote(cpu_slot_t slot)
{
    if (!__atomic_load_n(&g_cpu_local_prepared, __ATOMIC_ACQUIRE) ||
        slot >= g_cpu_count || slot >= HOBBYOS_MAX_CPUS) return NULL;
    return &g_cpu_local[slot];
}

bool cpu_local_validate_current(cpu_slot_t *slot, uint64_t *base)
{
    cpu_slot_t actual;
    if (!cpu_local_emergency_slot(&actual)) return false;
    const cpu_local_t *area = cpu_local_remote(actual);
    if (!area || !__atomic_load_n(&area->bound, __ATOMIC_ACQUIRE)) return false;
    uint64_t observed = cpu_read_msr(CPU_LOCAL_GS_BASE_MSR);
    if (base) *base = observed;
    if (observed != (uintptr_t)area || area->self != area ||
        area->slot != actual || area->apic_id != g_cpus[actual].apic_id)
        return false;
    if (slot) *slot = actual;
    return true;
}

bool cpu_local_runtime_ready(void)
{
    return __atomic_load_n(&g_cpu_local_runtime, __ATOMIC_ACQUIRE) != 0;
}

bool cpu_local_access_ready(void)
{
    extern volatile int g_panic_in_progress;
    if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) return false;
    if (cpu_local_runtime_ready()) return true;
    /* Only pre-release boot takes this path. An unbound AP never inherits the
     * BSP's readiness; its own architectural identity and MSR must agree. */
    return cpu_local_validate_current(NULL, NULL);
}

bool cpu_local_current_slot(cpu_slot_t *slot)
{
    if (!slot) return false;
    *slot = CPU_SLOT_INVALID;
    if (!cpu_local_access_ready()) return false;
    *slot = cpu_local_slot_raw();
    return *slot < g_cpu_count && *slot < HOBBYOS_MAX_CPUS;
}

cpu_local_t *cpu_local_current(void)
{
    return cpu_local_access_ready() ? cpu_local_self_raw() : NULL;
}

bool cpu_local_prepare(void)
{
    if (irq_is_enabled() || g_cpu_local_prepared || !g_cpu_count ||
        g_cpu_count > HOBBYOS_MAX_CPUS) return false;
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        if (g_cpus[slot].slot != slot) return false;
        g_cpu_local[slot] = (cpu_local_t){.self = &g_cpu_local[slot],
            .slot = slot, .apic_id = g_cpus[slot].apic_id};
    }
    __atomic_store_n(&g_cpu_local_prepared, 1, __ATOMIC_RELEASE);
    return true;
}

/* BSP preparation precedes AP startup and the all-bound publication. */
bool cpu_local_prepare_timers(cpu_slot_t slot, struct cpu_timer_state *base)
{
    const cpu_local_t *area = cpu_local_remote(slot);
    if (!area || !base || irq_is_enabled() || cpu_local_runtime_ready() ||
        area->slot != slot || area->timers)
        return false;
    g_cpu_local[slot].timers = base;
    return true;
}

static bool include_cache_line(uint32_t bytes, uint32_t *largest)
{
    if (!bytes || (bytes & (bytes - 1u)) || bytes > CPU_LOCAL_ALIGNMENT)
        return false;
    if (bytes > *largest) *largest = bytes;
    return true;
}

static bool amd_cache_geometry(uint32_t *largest)
{
    uint32_t a, b, c, d;
    /* AMD 25481 rev. 2.34, Fn80000005/06. These cache descriptors do
     * not depend on CLFSH; absent caches contribute no geometry. */
    if (!cpu_get_cpuid_count(0x80000005u, 0, &a, &b, &c, &d)) return false;
    if ((c >> 24) && !include_cache_line(c & 255u, largest)) return false;
    if ((d >> 24) && !include_cache_line(d & 255u, largest)) return false;
    if (!cpu_get_cpuid_count(0x80000006u, 0, &a, &b, &c, &d)) return false;
    if ((c >> 16) && !include_cache_line(c & 255u, largest)) return false;
    if ((d >> 18) && !include_cache_line(d & 255u, largest)) return false;
    return true;
}

static bool local_cache_geometry(uint32_t *line)
{
    uint32_t a, b, c, d, largest = 0;
    /* This validates isolation geometry only; it does not enumerate scheduler
     * topology or change the existing cache-maintenance capability policy. */
    for (uint32_t i = 0; i < 32; ++i) {
        if (!cpu_get_cpuid_count(4, i, &a, &b, &c, &d) || !(a & 31u)) break;
        uint32_t bytes = (b & 4095u) + 1u;
        if (!include_cache_line(bytes, &largest)) return false;
    }
    if (!largest && cpu_get_cpuid_count(0, 0, &a, &b, &c, &d) &&
        b == 0x68747541u && d == 0x69746e65u && c == 0x444d4163u &&
        !amd_cache_geometry(&largest)) return false;
    /* The legacy line-size field is defined only when CLFSH is present. */
    if (!largest && cpu_get_cpuid_count(1, 0, &a, &b, &c, &d) &&
        (d & (1u << 19)))
        largest = ((b >> 8) & 255u) * 8u;
    if (!largest || largest > CPU_LOCAL_ALIGNMENT ||
        (largest & (largest - 1u))) return false;
    *line = largest;
    return true;
}

bool cpu_local_bind(cpu_slot_t slot)
{
    uint32_t apic, line;
    const cpu_local_t *prepared = cpu_local_remote(slot);
    if (irq_is_enabled() || !prepared || cpu_local_runtime_ready() ||
        prepared->bound || !cpu_local_arch_id(&apic) ||
        apic != prepared->apic_id || prepared->slot != slot ||
        prepared->self != prepared || !local_cache_geometry(&line)) return false;
    GdtPtr gdtr;
    uint64_t root;
    uint16_t selector;
    __asm__ volatile("sgdt %0; mov %%cr3,%1; mov %%gs,%2"
                     : "=m"(gdtr), "=r"(root), "=r"(selector) :: "memory");
    uintptr_t expected_gdt = g_cpus[slot].is_bsp ? (uintptr_t)&g_gdt :
                                                       (uintptr_t)g_cpus[slot].gdt_ptr;
    if (root != paging_kernel_root_physical() || selector != GDT_KERNEL_DATA ||
        gdtr.offset != expected_gdt || gdtr.size != sizeof(GdtTable) - 1 ||
        cpu_read_msr(CPU_LOCAL_GS_BASE_MSR) != 0) return false;
    cpu_local_t *area = &g_cpu_local[slot];
    area->root = root;
    area->gdtr = gdtr.offset;
    area->cache_line_bytes = line;
    uint64_t address = (uintptr_t)area;
    __asm__ volatile("wrmsr" :: "c"(CPU_LOCAL_GS_BASE_MSR),
                     "a"((uint32_t)address), "d"((uint32_t)(address >> 32)) : "memory");
    area->base_readback = cpu_read_msr(CPU_LOCAL_GS_BASE_MSR);
    if (area->base_readback != address || cpu_local_self_raw() != area ||
        cpu_local_slot_raw() != slot || cpu_local_apic_raw() != apic)
        kpanic("CPU local: GS binding readback mismatch");
    __atomic_store_n(&area->bound, 1, __ATOMIC_RELEASE);
    char record[256];
    int length = ksnprintf(record, sizeof(record),
        "[CPU_LOCAL][BIND] slot=%u apic=%u base=0x%llx root=0x%llx gdt=0x%llx selector=%u stride=%u line=%u count=0 if=0\n",
        slot, apic, (unsigned long long)address, (unsigned long long)root,
        (unsigned long long)gdtr.offset, selector, (unsigned)sizeof(*area), line);
    if (length < 0 || (size_t)length >= sizeof(record))
        kpanic("CPU local: binding record capacity");
    serial_write_all(record);
    return true;
}

bool cpu_local_publish_runtime(void)
{
    if (irq_is_enabled() || cpu_local_runtime_ready() ||
        !g_cpu_local_prepared || !g_cpu_count || g_cpu_count > HOBBYOS_MAX_CPUS ||
        smp_online_cpu_count() != g_cpu_count || smp_failed_cpu_count()) return false;
    for (cpu_slot_t slot = 0; slot < g_cpu_count; ++slot) {
        const cpu_local_t *area = &g_cpu_local[slot];
        if (!__atomic_load_n(&area->bound, __ATOMIC_ACQUIRE) ||
            area->self != area || area->slot != slot ||
            area->apic_id != g_cpus[slot].apic_id ||
            area->base_readback != (uintptr_t)area) return false;
    }
    __atomic_store_n(&g_cpu_local_runtime, 1, __ATOMIC_RELEASE);
    return true;
}
