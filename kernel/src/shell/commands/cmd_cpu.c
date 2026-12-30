#include "cmd_cpu.h"
#include <stdbool.h>
#include "../../drivers/serial.h"
#include "../../graphics/console.h"
#include "../../libc/string.h"
#include "../../libc/memory.h"
#include "../../smp/smp_topology.h"
#include "../../smp/cpu_topology.h"
#include "../../acpi/numa_topology.h"
#include "../../core/preempt.h"

static inline void cpuid_ex(uint32_t leaf, uint32_t subleaf,
                            uint32_t *eax, uint32_t *ebx, uint32_t *ecx, uint32_t *edx)
{
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(leaf), "c"(subleaf));
    if (eax)
        *eax = a;
    if (ebx)
        *ebx = b;
    if (ecx)
        *ecx = c;
    if (edx)
        *edx = d;
}

static void print_bool_feature(const char *name, bool ok)
{
    if (!ok)
        return;
    console_write(name);
    console_write(" ");
}

typedef struct {
    cpu_topology_registers_t vendor, basic, extended, ext_features, features, hybrid;
    char brand[49];
} cpu_command_local_t;

static void read_local(uint32_t leaf, cpu_topology_registers_t *r)
{
    cpuid_ex(leaf, 0, &r->eax, &r->ebx, &r->ecx, &r->edx);
}

static void capture_local(cpu_command_local_t *out)
{
    /* All legacy fields describe one executing CPU. Printing follows the pin. */
    preempt_disable();
    read_local(0, &out->vendor);
    read_local(0x80000000u, &out->extended);
    if (out->vendor.eax >= 1) read_local(1, &out->basic);
    if (out->vendor.eax >= 7) read_local(7, &out->features);
    if (out->vendor.eax >= 0x1a) read_local(0x1a, &out->hybrid);
    if (out->extended.eax >= 0x80000001u) read_local(0x80000001u, &out->ext_features);
    if (out->extended.eax >= 0x80000004u) {
        for (uint32_t i = 0; i < 3; ++i) {
            cpu_topology_registers_t r;
            read_local(0x80000002u + i, &r);
            memcpy(out->brand + i * 16, &r, 16);
        }
    }
    preempt_enable();
}

int cmd_cpu(int argc, char **argv)
{
    (void)argc;
    (void)argv;
    cpu_command_local_t local = {0};
    capture_local(&local);
    uint32_t eax, ecx, edx;
    uint32_t max_basic = local.vendor.eax;

    char vendor[13];
    memcpy(vendor, &local.vendor.ebx, 4);
    memcpy(vendor + 4, &local.vendor.edx, 4);
    memcpy(vendor + 8, &local.vendor.ecx, 4);
    vendor[12] = '\0';
    const char *brand = local.brand;
    uint32_t max_ext = local.extended.eax;

    console_set_color(CONSOLE_COLOR_YELLOW, CONSOLE_COLOR_HOBBYOS_BLUE);
    console_write("CPU / Platform\n");
    console_set_color(CONSOLE_COLOR_WHITE, CONSOLE_COLOR_HOBBYOS_BLUE);

    console_write("Vendor: ");
    console_write(vendor);
    console_write("\n");

    if (brand[0])
    {
        console_write("Brand : ");
        console_write(brand);
        console_write("\n");
    }

    console_write("CPUID max basic: 0x");
    console_print_hex(max_basic);
    console_write(" | max ext: 0x");
    console_print_hex(max_ext);
    console_write("\n");

    eax = local.basic.eax; ecx = local.basic.ecx; edx = local.basic.edx;

    uint32_t stepping = (eax >> 0) & 0xF;
    uint32_t model = (eax >> 4) & 0xF;
    uint32_t family = (eax >> 8) & 0xF;
    uint32_t ext_model = (eax >> 16) & 0xF;
    uint32_t ext_family = (eax >> 20) & 0xFF;

    uint32_t disp_family = family;
    uint32_t disp_model = model;

    if (family == 0xF)
        disp_family = family + ext_family;
    if (family == 0x6 || family == 0xF)
        disp_model = (ext_model << 4) | model;

    console_write("Family: ");
    console_print_dec(disp_family);
    console_write(" | Model: ");
    console_print_dec(disp_model);
    console_write(" | Stepping: ");
    console_print_dec(stepping);
    console_write("\n");

    bool f_sse = (edx >> 25) & 1;
    bool f_sse2 = (edx >> 26) & 1;
    bool f_htt = (edx >> 28) & 1;

    bool f_sse3 = (ecx >> 0) & 1;
    bool f_ssse3 = (ecx >> 9) & 1;
    bool f_sse41 = (ecx >> 19) & 1;
    bool f_sse42 = (ecx >> 20) & 1;
    bool f_aes = (ecx >> 25) & 1;
    bool f_avx = (ecx >> 28) & 1;
    bool f_fma = (ecx >> 12) & 1;

    bool f_avx2 = false;
    bool f_bmi1 = false;
    bool f_bmi2 = false;
    bool f_hybrid = false;
    if (max_basic >= 7)
    {
        uint32_t b7 = local.features.ebx, d7 = local.features.edx;
        f_bmi1 = (b7 >> 3) & 1;
        f_avx2 = (b7 >> 5) & 1;
        f_bmi2 = (b7 >> 8) & 1;
        f_hybrid = (d7 >> 15) & 1;
    }

    bool f_lm = false;
    bool f_1g_pages = false;
    if (max_ext >= 0x80000001u)
    {
        uint32_t de = local.ext_features.edx;
        f_lm = (de >> 29) & 1;
        f_1g_pages = (de >> 26) & 1;
    }

    console_write("Features: ");
    print_bool_feature("LM(x86_64)", f_lm);
    print_bool_feature("SSE", f_sse);
    print_bool_feature("SSE2", f_sse2);
    print_bool_feature("SSE3", f_sse3);
    print_bool_feature("SSSE3", f_ssse3);
    print_bool_feature("SSE4.1", f_sse41);
    print_bool_feature("SSE4.2", f_sse42);
    print_bool_feature("AES", f_aes);
    print_bool_feature("FMA", f_fma);
    print_bool_feature("AVX", f_avx);
    print_bool_feature("AVX2", f_avx2);
    print_bool_feature("BMI1", f_bmi1);
    print_bool_feature("BMI2", f_bmi2);
    print_bool_feature("1GPages", f_1g_pages);
    print_bool_feature("HTT", f_htt);
    console_write("\n");

    uint32_t core_type = 0;
    if (max_basic >= 0x1au)
    {
        uint32_t a1a = local.hybrid.eax;
        core_type = a1a >> 24;
    }

    bool ok = max_basic >= 1u && f_lm && g_cpu_count != 0 &&
              g_cpu_count <= HOBBYOS_MAX_CPUS;
    char record[384];
    int required = ksnprintf(
        record, sizeof(record),
        "[CPU][SUMMARY] %s vendor=%s family=%u model=%u stepping=%u "
        "max_basic=%u max_ext=%u logical_cpus=%u long_mode=%u htt=%u "
        "hybrid=%u core_type=%u\n",
        ok ? "PASS" : "FAIL", vendor, disp_family, disp_model, stepping,
        max_basic, max_ext, g_cpu_count, f_lm ? 1u : 0u, f_htt ? 1u : 0u,
        f_hybrid ? 1u : 0u, core_type);
    if (required < 0 || (size_t)required >= sizeof(record))
    {
        serial_write_all("[CPU][SUMMARY] FAIL reason=format\n");
        return 1;
    }
    serial_write_all(record);
    bool raw = false;
#if defined(HOBBYOS_SELFTEST) && HOBBYOS_SELFTEST
    raw = argc == 2 && strcmp(argv[1], "topology") == 0;
#endif
    return ok && cpu_topology_report(raw) && numa_topology_report(raw) ? 0 : 1;
}
