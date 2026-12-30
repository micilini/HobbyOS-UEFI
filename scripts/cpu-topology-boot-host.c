/* Execute actual boot guards and CPU command with architectural boundaries
 * substituted. The command's userspace-safe legacy CPUID instruction is real. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/smp/cpu_topology_internal.h"
#include "../kernel/src/smp/cpu_local.h"
#include "../kernel/src/core/idt.h"
#include "../kernel/src/core/preempt.h"
#include "../kernel/src/graphics/console.h"
#include "../kernel/src/drivers/serial.h"
#include "../kernel/src/libc/string.h"

static uint32_t host_slot, host_apic, host_pin, query_count;
static bool host_if, host_runtime, host_identity = true;
static char output[131072];
static uint32_t writes;
static bool numa_result = true, numa_raw;
static unsigned numa_calls;

/* This fixture isolates the existing CPUID report. The actual NUMA report
 * and firmware bytes are exercised by C13's independent guest collector. */
bool numa_topology_report(bool raw)
{ assert(!host_pin);numa_raw=raw;++numa_calls;return numa_result; }

#define cpu_local_apic_raw() host_apic
#ifndef CPU_TOPOLOGY_BOOT_SOURCE
#define CPU_TOPOLOGY_BOOT_SOURCE "../kernel/src/smp/cpu_topology_boot.c"
#endif
#include CPU_TOPOLOGY_BOOT_SOURCE
#undef cpu_local_apic_raw
#ifndef CPU_TOPOLOGY_COMMAND_SOURCE
#define CPU_TOPOLOGY_COMMAND_SOURCE "../kernel/src/shell/commands/cmd_cpu.c"
#endif
#include CPU_TOPOLOGY_COMMAND_SOURCE

SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count = 8, g_bsp_apic_id = 15;

bool irq_is_enabled(void) { return host_if; }
bool cpu_local_runtime_ready(void) { return host_runtime; }
bool cpu_local_validate_current(cpu_slot_t *slot, uint64_t *base)
{
    (void)base;
    if (!host_identity) return false;
    if (slot) *slot = host_slot;
    return true;
}
cpu_slot_t smp_bsp_cpu_slot(void) { return 7; }
uint32_t smp_online_cpu_count(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_cpu_count; ++i) n += g_cpus[i].state == CPU_STATE_ONLINE;
    return n;
}
uint32_t smp_failed_cpu_count(void)
{
    uint32_t n = 0;
    for (uint32_t i = 0; i < g_cpu_count; ++i) n += g_cpus[i].state == CPU_STATE_FAILED;
    return n;
}
bool cpu_topology_x86_query(void *context, uint32_t leaf, uint32_t subleaf,
                           cpu_topology_registers_t *out)
{
    (void)context;
    assert(!host_if && !host_runtime && host_identity);
    ++query_count; *out = (cpu_topology_registers_t){0};
    switch (leaf) {
    case 0: *out = (cpu_topology_registers_t){0x1f, 0x756e6547, 0x6c65746e, 0x49656e69}; break;
    case 1: out->ebx = host_apic << 24; break;
    case 7: out->edx = 1u << 15; break;
    case 0x1a: out->eax = 0x40000011; break;
    case 0x1f:
        out->edx = host_apic; out->ecx = subleaf;
        if (subleaf < 2) {
            out->eax = subleaf ? 3 : 1;
            out->ebx = subleaf ? 8 : 2;
            out->ecx |= (subleaf ? 2u : 1u) << 8;
        }
        break;
    case 4:
        if (subleaf < 3) {
            out->eax = (subleaf ? 3u : 1u) | ((subleaf + 1) << 5) | ((subleaf == 2 ? 7u : 1u) << 14);
            out->ebx = 63u | (7u << 22); out->ecx = 511;
        }
        break;
    default: assert(!"unexpected boot query");
    }
    return true;
}
void serial_write_all(const char *s)
{
    const char *record = s;
    if (s[0] == '\n') {
        assert(strncmp(s + 1, "[CPU_TOPOLOGY]", 14) == 0);
        record = s + 1;
    }
    assert(strlen(s) && strlen(s) < 768 && strchr(record, '\n') == s + strlen(s) - 1);
    assert(strlen(output) + strlen(s) < sizeof(output));
    strcat(output, s); ++writes;
}
int ksnprintf(char *dst, size_t size, const char *format, ...)
{
    va_list args; va_start(args, format);
    int n = vsnprintf(dst, size, format, args); va_end(args); return n;
}
void console_write(const char *s) { (void)s; assert(!host_pin); }
void console_print_dec(uint64_t n) { (void)n; assert(!host_pin); }
void console_print_hex(uint64_t n) { (void)n; assert(!host_pin); }
void console_set_color(uint32_t fg, uint32_t bg) { (void)fg; (void)bg; assert(!host_pin); }
void preempt_disable(void) { assert(!host_pin); ++host_pin; }
void preempt_enable(void) { assert(host_pin == 1); --host_pin; }

static void local(uint32_t slot)
{
    host_slot = slot; host_apic = g_cpus[slot].apic_id;
}

int main(void)
{
    for (uint32_t i = 0; i < g_cpu_count; ++i) {
        g_cpus[i] = (SmpCpuInfo){.slot = i, .apic_id = 8 + i, .acpi_id = 100 + i,
            .is_bsp = i == 7, .state = CPU_STATE_PREPARE};
    }
    local(7);
    host_if = true; assert(!cpu_topology_prepare_boot());
    host_if = false; host_runtime = true; assert(!cpu_topology_prepare_boot());
    host_runtime = false; host_identity = false; assert(!cpu_topology_prepare_boot());
    host_identity = true; local(0); assert(!cpu_topology_prepare_boot());
    local(7); assert(cpu_topology_prepare_boot()); assert(!cpu_topology_prepare_boot());
    local(0);
    host_if = true; assert(!cpu_topology_collect_local(0) && query_count == 0);
    host_if = false; host_runtime = true; assert(!cpu_topology_collect_local(0) && query_count == 0);
    host_runtime = false; host_identity = false; assert(!cpu_topology_collect_local(0) && query_count == 0);
    host_identity = true; assert(!cpu_topology_collect_local(1) && query_count == 0);
    host_apic++; assert(!cpu_topology_collect_local(0) && query_count == 0); host_apic--;
    for (uint32_t i = 0; i < g_cpu_count; ++i) { local(i); assert(cpu_topology_collect_local(i)); }
    assert(query_count == 88);
    assert(!cpu_topology_publish_boot());
    host_runtime = true;
    for (uint32_t i = 0; i < g_cpu_count; ++i) g_cpus[i].state = CPU_STATE_ONLINE;
    g_cpus[3].state = CPU_STATE_FAILED; assert(!cpu_topology_publish_boot());
    g_cpus[3].state = CPU_STATE_ONLINE; g_cpus[2].apic_id++;
    assert(!cpu_topology_publish_boot()); g_cpus[2].apic_id--;
    assert(cpu_topology_publish_boot());
    cpu_topology_summary_t summary;
    assert(cpu_topology_summary(&summary) == CPU_TOPOLOGY_OK);
    assert(summary.cpus == 8 && summary.cores == 4 && summary.packages == 1);
    assert(!cpu_topology_publish_boot() && !cpu_topology_collect_local(7));
    cpu_topology_query_t raw; memset(&raw, 0xa5, sizeof(raw));
    cpu_topology_query_t old = raw;
    assert(cpu_topology_query(8, 0, &raw) == CPU_TOPOLOGY_INVALID && !memcmp(&old, &raw, sizeof(raw)));
    assert(cpu_topology_query(0, CPU_TOPOLOGY_QUERIES, &raw) == CPU_TOPOLOGY_INVALID && !memcmp(&old, &raw, sizeof(raw)));
    output[0] = 0; writes = 0;
    char *argv[] = {"cpu", "topology", NULL};
    assert(cmd_cpu(2, argv) == 0 && !host_pin);
    assert(numa_calls==1);
#if defined(HOBBYOS_SELFTEST) && HOBBYOS_SELFTEST
    assert(numa_raw);
#else
    assert(!numa_raw);
#endif
    assert(strstr(output, "[CPU][SUMMARY] PASS vendor=") == output);
    const char *fields[] = {" family=", " model=", " stepping=", " max_basic=", " max_ext=",
        " logical_cpus=8 long_mode=1 htt=", " hybrid=", " core_type="};
    const char *last = output;
    for (unsigned i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i) {
        last = strstr(last, fields[i]); assert(last && last < strchr(output, '\n'));
    }
    assert(strstr(output, "[CPU_TOPOLOGY][SUMMARY] schema=1 generation=1 source=2 cpus=8 cores=4 packages=1"));
#if defined(HOBBYOS_SELFTEST) && HOBBYOS_SELFTEST
    assert(strstr(output, "[CPU_TOPOLOGY][RAW]") && strstr(output, "[CPU_TOPOLOGY][DOMAIN]"));
#else
    assert(!strstr(output, "[CPU_TOPOLOGY][RAW]") && !strstr(output, "[CPU_TOPOLOGY][DOMAIN]"));
#endif
    assert(writes > 8 && query_count == 88);
    puts(output);
    output[0] = 0;
    assert(cmd_cpu(1, argv) == 0 && !strstr(output, "[CPU_TOPOLOGY][RAW]"));
    assert(numa_calls==2 && !numa_raw);
    output[0]=0;numa_result=false;
    assert(cmd_cpu(1, argv)==1 && numa_calls==3 && !host_pin);
    puts("CPU_TOPOLOGY_BOOT_HOST PASS context=guarded legacy=preserved generation=1 queries=88");
    return 0;
}
