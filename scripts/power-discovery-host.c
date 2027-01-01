/* Exercise the passive firmware plan on exact-sized retained memory. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/acpi/sleep.c"
#include "../kernel/src/power/power_sequence.h"

static unsigned runs, copies;
static size_t mapped;
static void *address;
static aml_static_status_t status;
static uint8_t types[2];

unsigned acpi_retained_observe(const char *tag, const void **ptr, uint64_t *pa, uint64_t *size)
{
    assert(!strcmp(tag, "FACP"));
    *ptr = address;
    *pa = 0x100000;
    *size = mapped;
    return copies;
}

aml_static_status_t aml_static_s5(uint8_t *a, uint8_t *b)
{
    *a = types[0];
    *b = types[1];
    return status;
}

static void check(AcpiFadt f, unsigned bytes, acpi_power_status_t reset,
                  acpi_power_status_t control, bool incomplete)
{
    assert(bytes <= sizeof(f));
    mapped = bytes;
    address = copies ? malloc(bytes ? bytes : 1) : NULL;
    if (bytes) {
        assert(address);
        memcpy(address, &f, bytes);
    }
    published = 0;
    /* Simulate a fresh boot in the same process with stale register data. */
    memset(&plan, 0xa5, sizeof(plan));
    uint8_t a = 0xff, b = 0xff;
    assert(!acpi_power_plan() && !acpi_get_s5_sleep_types(&a, &b) && !a && !b);
    acpi_power_discover(incomplete);
    const acpi_power_plan_t *p = acpi_power_plan();
    if (p && (p->reset != reset || p->control != control))
        fprintf(stderr, "case=%u bytes=%u actual=%d,%d expected=%d,%d\n",
                runs, bytes, p->reset, p->control, reset, control);
    assert(p && p->reset == reset && p->control == control);
    bool valid = reset == ACPI_POWER_OK;
    bool external = valid && f.reset_reg.address_space_id != 1;
    assert(p->reset_port == (valid && !external ? f.reset_reg.address : 0));
    assert(p->reset_address == (external ? f.reset_reg.address : 0));
    assert(p->reset_kind == (!external ? ACPI_RESET_PORT :
           f.reset_reg.address_space_id == 2 ? ACPI_RESET_PCI : ACPI_RESET_MMIO));
    assert(p->reset_value == (reset == ACPI_POWER_OK ? f.reset_value : 0));
    uint8_t emergency = valid && !external && f.reset_reg.address == 0xcf9 &&
        (f.reset_value == 6 || f.reset_value == 14 || f.reset_value == 15) ? f.reset_value : 0;
    assert(power_emergency_cf9(p) == emergency);
    bool reduced = copies == 1 && bytes >= 116 && f.header.length >= 116 &&
                   f.header.length <= bytes && (f.flags & (1u << 20));
    bool classic = !reduced && control == ACPI_POWER_OK;
    bool pair = reduced && control == ACPI_POWER_OK;
    bool control_memory = pair && !f.sleep_control_reg.address_space_id;
    bool status_memory = pair && !f.sleep_status_reg.address_space_id;
    assert(p->reduced == reduced);
    assert(p->warm_restart == (reduced && f.header.revision >= 5));
    if (copies == 1 && bytes >= 116 && f.header.length >= 116 && f.header.length <= bytes) {
        acpi_power_plan_t saved = *p;
        assert(acpi_power_registers_match(address, p));
        acpi_power_plan_t changed = *p;
        changed.warm_restart = !p->warm_restart;
        assert(!acpi_power_registers_match(address, &changed));
        changed = *p;
        changed.reset_value ^= 1;
        assert(!acpi_power_registers_match(address, &changed));
        changed = *p;
        changed.reset_address ^= 1;
        assert(!acpi_power_registers_match(address, &changed));
        changed = *p;
        changed.sleep_control_address ^= UINT64_C(1) << 32;
        assert(!acpi_power_registers_match(address, &changed));
        changed = *p;
        changed.sleep_status_address ^= UINT64_C(1) << 32;
        assert(!acpi_power_registers_match(address, &changed));
        changed = *p;
        changed.reset_kind = (changed.reset_kind + 1) % 3;
        assert(!acpi_power_registers_match(address, &changed));
        assert(!memcmp(&saved, p, sizeof(saved)));
    }
    assert(p->pm1a == (classic ? 0x604 : 0));
    assert(p->pm1b == (classic ? f.x_pm1b_cnt_blk.address : 0));
    assert(p->sleep_control == (pair && !control_memory ? f.sleep_control_reg.address : 0));
    assert(p->sleep_status == (pair && !status_memory ? f.sleep_status_reg.address : 0));
    assert(p->sleep_control_address == (control_memory ? f.sleep_control_reg.address : 0));
    assert(p->sleep_status_address == (status_memory ? f.sleep_status_reg.address : 0));
    if (reduced) assert(p->smi == ACPI_POWER_UNSUPPORTED && !p->smi_port && !p->acpi_enable);
    assert(!acpi_reduced_ports_match(NULL, p) && !acpi_reduced_ports_match(address, NULL));
    assert(acpi_reduced_ports_match(address, p) == pair);
    bool bad = types[0] > 7 || types[1] > 7;
    aml_static_status_t s = incomplete ? AML_STATIC_INCOMPLETE :
        (status == AML_STATIC_OK && bad ? AML_STATIC_INVALID : status);
    assert(p->sleep == s);
    assert(p->type_a == (s == AML_STATIC_OK ? types[0] : 0));
    assert(p->type_b == (s == AML_STATIC_OK ? types[1] : 0));
    bool ok = classic && s == AML_STATIC_OK;
    assert(acpi_get_s5_sleep_types(&a, &b) == ok);
    assert(a == (ok ? types[0] : 0) && b == (ok ? types[1] : 0));
    assert(!acpi_get_s5_sleep_types(NULL, &b) && !acpi_get_s5_sleep_types(&a, NULL));
    if (bytes)
        assert(!memcmp(address, &f, bytes));
    free(address);
    address = NULL;
    acpi_power_plan_t saved = *p;
    acpi_power_discover(!incomplete);
    assert(!memcmp(p, &saved, sizeof(saved)));
    ++runs;
}

static void reduced_cases(void)
{
    const AcpiFadt base = {
        .header = {.signature = "FACP", .revision = 5, .length = 268},
        .flags = (1u << 10) | (1u << 20), .iapc_boot_arch = 2,
        .reset_reg = {1,8,0,1,0xcf9}, .reset_value = 15, .smi_cmd = 0xb2,
        .sleep_control_reg = {1,8,0,1,0x815}, .sleep_status_reg = {1,8,0,0,0x816}
    };
    for (unsigned bytes = 0; bytes <= sizeof(base); ++bytes) {
        AcpiFadt f = base;
        f.header.length = bytes;
        check(f, bytes, bytes < 129 ? ACPI_POWER_TRUNCATED : ACPI_POWER_OK,
              bytes < 268 ? ACPI_POWER_TRUNCATED : ACPI_POWER_OK, false);
        if (bytes < sizeof(base))
            check(base, bytes, ACPI_POWER_TRUNCATED, ACPI_POWER_TRUNCATED, false);
    }
    for (unsigned n = 0; n < 2; ++n) {
        AcpiFadt f = base;
        AcpiGas *g = n ? &f.sleep_status_reg : &f.sleep_control_reg;
        for (unsigned p = 0; p <= UINT16_MAX; ++p) {
            g->address = p;
            bool reset = p == 0xcf9, kbd = p == 0x60 || p == 0x64;
            bool alias = reset || kbd || p == 0xb2 || p == (n ? 0x815u : 0x816u);
            check(f, sizeof(f), reset ? ACPI_POWER_CONFLICT : ACPI_POWER_OK,
                  !p ? ACPI_POWER_BAD_PORT : alias ? ACPI_POWER_CONFLICT : ACPI_POWER_OK, false);
            assert(plan.i8042 == (kbd ? ACPI_POWER_CONFLICT : ACPI_POWER_OK));
        }
        g->address = UINT64_C(0x100000815);
        check(f, sizeof(f), ACPI_POWER_OK, ACPI_POWER_BAD_PORT, false);
        for (unsigned x = 0; x <= UINT8_MAX; ++x) {
            f = base;
            g->address_space_id = x;
            check(f, sizeof(f), ACPI_POWER_OK, x <= 1 ? ACPI_POWER_OK : ACPI_POWER_UNSUPPORTED, false);
            f = base;
            g->register_bit_width = x;
            check(f, sizeof(f), ACPI_POWER_OK, x == 8 ? ACPI_POWER_OK : ACPI_POWER_BAD_WIDTH, false);
            f = base;
            g->register_bit_offset = x;
            check(f, sizeof(f), ACPI_POWER_OK, x == 0 ? ACPI_POWER_OK : ACPI_POWER_BAD_WIDTH, false);
            f = base;
            g->access_size = x;
            check(f, sizeof(f), ACPI_POWER_OK, x <= 1 ? ACPI_POWER_OK : ACPI_POWER_BAD_ACCESS, false);
        }
    }
    check(base, sizeof(base), ACPI_POWER_OK, ACPI_POWER_OK, true);
    check(base, sizeof(base), ACPI_POWER_OK, ACPI_POWER_OK, false);
    acpi_power_plan_t saved = plan;
#define MUTATE(change) do { AcpiFadt f = base; acpi_power_plan_t p = saved; change; \
    assert(!acpi_reduced_ports_match(&f, &p)); } while (0)
    MUTATE(f.header.length = 267);
    MUTATE(f.header.length = ACPI_TABLE_BYTE_LIMIT + 1u);
    MUTATE(f.header.signature[0] = 'X');
    MUTATE(f.header.revision = 4);
    MUTATE(f.flags = 1u << 10);
    MUTATE(f.sleep_control_reg.address++);
    MUTATE(f.sleep_status_reg.address++);
    MUTATE(f.sleep_control_reg.address_space_id = 0);
    MUTATE(f.sleep_status_reg.register_bit_width = 32);
    MUTATE(f.sleep_control_reg.register_bit_offset = 1);
    MUTATE(f.sleep_status_reg.access_size = 3);
    MUTATE(f.smi_cmd = 0x815);
    MUTATE(f.reset_reg.address = 0x816);
    MUTATE(f.x_pm_tmr_blk = ((AcpiGas){1,32,0,3,0x812}));
    MUTATE(p.reduced = false);
    MUTATE(p.control = ACPI_POWER_CONFLICT);
    MUTATE(p.pm1a = 0x604);
    MUTATE(p.pm1b = 0x704);
    MUTATE(p.smi = ACPI_POWER_OK);
    MUTATE(p.smi_port = 0xb2);
    MUTATE(p.acpi_enable = 0xa1);
    MUTATE(p.sleep_control++);
    MUTATE(p.sleep_status++);
    MUTATE(p.reset_port = 0x815);
    MUTATE(p.reset_port = 0x816);
#undef MUTATE
    assert(acpi_reduced_ports_match(&base, &saved));
    AcpiFadt memory = base;
    memory.sleep_control_reg = (AcpiGas){0,8,0,1,UINT64_C(0x100001040)};
    memory.sleep_status_reg = (AcpiGas){0,8,0,0,UINT64_C(0x200001040)};
    check(memory, sizeof(memory), ACPI_POWER_OK, ACPI_POWER_OK, false);
    check(memory, sizeof(memory), ACPI_POWER_OK, ACPI_POWER_OK, true);
    for (unsigned i = 0; i < 2; ++i) {
        AcpiFadt f;
        AcpiGas *g = i ? &f.sleep_control_reg : &f.sleep_status_reg;
#define MEMORY_CASE(change, reset, control) do { f = memory; change; \
        check(f, sizeof(f), ACPI_POWER_##reset, ACPI_POWER_##control, false); } while (0)
        MEMORY_CASE(g->address = 0, OK, BAD_ADDRESS);
        MEMORY_CASE(g->address = UINT64_C(1) << 52, OK, BAD_ADDRESS);
        MEMORY_CASE(g->address = (UINT64_C(1) << 52) - 1, OK, OK);
        MEMORY_CASE(g->register_bit_width = 16, OK, BAD_WIDTH);
        MEMORY_CASE(g->register_bit_offset = 1, OK, BAD_WIDTH);
        MEMORY_CASE(g->access_size = 2, OK, BAD_ACCESS);
        MEMORY_CASE(g->address = i ? f.sleep_status_reg.address : f.sleep_control_reg.address,
                    OK, CONFLICT);
        MEMORY_CASE(f.reset_reg = *g, CONFLICT, CONFLICT);
        MEMORY_CASE(f.x_pm_tmr_blk = ((AcpiGas){0,32,0,3,g->address-3}), OK, CONFLICT);
        MEMORY_CASE(f.x_pm_tmr_blk = ((AcpiGas){0,32,0,3,g->address-4}), OK, OK);
#undef MEMORY_CASE
        /* Exercise every port against a distinct memory peer, then the
         * same numeric address in disjoint spaces and true MMIO aliases. */
        f = memory;
        AcpiGas *peer = i ? &f.sleep_status_reg : &f.sleep_control_reg;
        for (unsigned port = 0; port <= UINT16_MAX; ++port) {
            *g = (AcpiGas){1,8,0,1,port};
            bool reset = port == 0xcf9, kbd = port == 0x60 || port == 0x64;
            bool alias = reset || kbd || port == 0xb2;
            check(f, sizeof(f), reset ? ACPI_POWER_CONFLICT : ACPI_POWER_OK,
                  !port ? ACPI_POWER_BAD_PORT : alias ? ACPI_POWER_CONFLICT : ACPI_POWER_OK, false);
            assert(plan.i8042 == (kbd ? ACPI_POWER_CONFLICT : ACPI_POWER_OK));
        }
        g->address = peer->address = 0x815;
        check(f, sizeof(f), ACPI_POWER_OK, ACPI_POWER_OK, false);
        check(f, sizeof(f), ACPI_POWER_OK, ACPI_POWER_OK, true);
        f.x_pm_tmr_blk = (AcpiGas){0,32,0,3,peer->address-3};
        check(f, sizeof(f), ACPI_POWER_OK, ACPI_POWER_CONFLICT, false);
        peer->address = UINT64_C(0x120000815);
        check(f, sizeof(f), ACPI_POWER_OK, ACPI_POWER_OK, false);
        f.reset_reg = *peer;
        check(f, sizeof(f), ACPI_POWER_CONFLICT, ACPI_POWER_CONFLICT, false);
    }
}

int main(void)
{
    assert(!power_emergency_cf9(NULL));
    for (unsigned value = 0; value <= UINT8_MAX; ++value) {
        acpi_power_plan_t candidate = {.reset_port = 0xcf9, .reset_value = value};
        assert(power_emergency_cf9(&candidate) ==
               (value == 6 || value == 14 || value == 15 ? value : 0));
        candidate.reset_address = 0xcf9;
        assert(!power_emergency_cf9(&candidate));
    }
    AcpiFadt base = { .header = { .revision = 3, .length = sizeof(base) },
        .flags = 1u << 10, .reset_reg = {1,8,0,1,0xcf9}, .reset_value = 15,
        .pm1_cnt_len = 2, .pm1a_cnt_blk = 0x604, .x_pm1a_cnt_blk = {1,16,0,2,0x604} };
    check(base, 0, ACPI_POWER_ABSENT, ACPI_POWER_ABSENT, true);
    copies = 2;
    check(base, sizeof(base), ACPI_POWER_CONFLICT, ACPI_POWER_CONFLICT, false);
    copies = 1;
    types[0] = 5;
    types[1] = 7;
    for (unsigned bytes = 0; bytes <= sizeof(base); ++bytes) {
        AcpiFadt f = base;
        f.header.length = bytes;
        bool partial = (bytes > 172 && bytes < 184) || (bytes > 184 && bytes < 196);
        check(f, bytes, bytes < 129 ? ACPI_POWER_TRUNCATED : ACPI_POWER_OK,
              bytes < 116 || partial ? ACPI_POWER_TRUNCATED : ACPI_POWER_OK, false);
        if (bytes < sizeof(base))
            check(base, bytes, ACPI_POWER_TRUNCATED, ACPI_POWER_TRUNCATED, false);
    }
#define PROBE(change, r, c) do { AcpiFadt f=base; change; \
    check(f, sizeof(f), ACPI_POWER_##r, ACPI_POWER_##c, false); } while (0)
    PROBE(f.flags = 0, NOT_ADVERTISED, OK);
    PROBE(f.flags |= (1u<<20), OK, UNSUPPORTED);
    PROBE(f.header.revision = 1, UNSUPPORTED, OK);
    PROBE(f.header.revision = 2, OK, OK);
    PROBE(f.header.revision = 2; f.flags = 0, NOT_ADVERTISED, OK);
    PROBE(f.header.revision = 2; f.reset_reg.address = 0x604, CONFLICT, CONFLICT);
    PROBE(f.header.revision = 2; f.reset_reg.address = 0x64, UNSUPPORTED, OK);
    PROBE(f.header.revision = 2; f.reset_reg.register_bit_width = 0, BAD_WIDTH, OK);
    PROBE(f.reset_reg.address_space_id = 3, UNSUPPORTED, OK);
    PROBE(f.reset_reg.address_space_id = 0, OK, OK);
    PROBE(f.reset_reg.address_space_id = 0; f.reset_reg.address = 0, BAD_ADDRESS, OK);
    PROBE(f.reset_reg.address_space_id = 0; f.reset_reg.address = UINT64_C(1)<<52, BAD_ADDRESS, OK);
    PROBE(f.reset_reg.address_space_id = 0; f.reset_reg.address = 0x100000604ULL, OK, OK);
    PROBE(f.reset_reg.address_space_id = 0; f.reset_reg.register_bit_offset = 1, BAD_WIDTH, OK);
    PROBE(f.reset_reg.address_space_id = 0; f.reset_reg.access_size = 2, BAD_ACCESS, OK);
    PROBE(f.reset_reg.address_space_id = 0; f.x_gpe1_blk.address = 0xcf8, CONFLICT, OK);
    PROBE(f.reset_reg.address_space_id = 0; f.sleep_control_reg.address = 0xcf9, CONFLICT, OK);
    PROBE(f.reset_reg.address_space_id = 2; f.reset_reg.address = 0x1f00070fffULL, OK, OK);
    PROBE(f.reset_reg.address_space_id = 2; f.reset_reg.address = 0x2000070fffULL, BAD_ADDRESS, OK);
    PROBE(f.reset_reg.address_space_id = 2; f.reset_reg.address = 0x80040, BAD_ADDRESS, OK);
    PROBE(f.reset_reg.address_space_id = 2; f.reset_reg.address = 0x1000, BAD_ADDRESS, OK);
    PROBE(f.reset_reg.address_space_id = 2; f.reset_reg.address = 0x1000000000040ULL, BAD_ADDRESS, OK);
    PROBE(f.reset_reg.address_space_id = 2; f.sleep_status_reg = f.reset_reg, CONFLICT, OK);
    PROBE(f.reset_reg.address = 0, BAD_PORT, OK);
    PROBE(f.reset_reg.address = 0x604, CONFLICT, CONFLICT);
    PROBE(f.reset_reg.address = 0x605, CONFLICT, CONFLICT);
    PROBE(f.reset_reg.address = 0x606, OK, OK);
    PROBE(f.pm1b_cnt_blk = 0xcf8, CONFLICT, CONFLICT);
    PROBE(f.reset_reg.address = 0x10cf9, BAD_PORT, OK);
    PROBE(f.reset_reg.address = 0xffff, OK, OK);
    PROBE(f.reset_reg.register_bit_width = 16, BAD_WIDTH, OK);
    PROBE(f.reset_reg.register_bit_offset = 1, BAD_WIDTH, OK);
    PROBE(f.reset_reg.access_size = 2, BAD_ACCESS, OK);
    PROBE(f.reset_reg.access_size = 0, OK, OK);
    PROBE(f.pm1_cnt_len = 1, OK, BAD_WIDTH);
    PROBE(f.pm1a_cnt_blk = 0, OK, OK);
    PROBE(f.pm1a_cnt_blk = 0x704, OK, CONFLICT);
    PROBE(f.x_pm1a_cnt_blk.address = 0, OK, OK);
    PROBE(f.pm1a_cnt_blk = f.x_pm1a_cnt_blk.address = 0, OK, ABSENT);
    PROBE(f.x_pm1a_cnt_blk.address = 0xffff, OK, BAD_PORT);
    PROBE(f.x_pm1a_cnt_blk.address_space_id = 2, OK, UNSUPPORTED);
    PROBE(f.x_pm1a_cnt_blk.register_bit_width = 8, OK, BAD_WIDTH);
    PROBE(f.x_pm1a_cnt_blk.access_size = 1, OK, BAD_ACCESS);
    PROBE(f.pm1b_cnt_blk = 0x605, OK, CONFLICT);
    PROBE(f.pm1b_cnt_blk = 0x10604, OK, BAD_PORT);
    PROBE(f.x_pm1b_cnt_blk = f.x_pm1a_cnt_blk; f.x_pm1b_cnt_blk.address = 0x704, OK, OK);
    for (unsigned i = 0; i <= AML_STATIC_INCOMPLETE; ++i) {
        status = (aml_static_status_t)i;
        check(base, sizeof(base), ACPI_POWER_OK, ACPI_POWER_OK, false);
    }
    status = AML_STATIC_OK;
    check(base, sizeof(base), ACPI_POWER_OK, ACPI_POWER_OK, true);
    reduced_cases();
    for (unsigned i = 0; i <= 255; ++i) {
        types[0] = i; types[1] = 1;
        check(base, sizeof(base), ACPI_POWER_OK, ACPI_POWER_OK, false);
        types[0] = 1; types[1] = i;
        check(base, sizeof(base), ACPI_POWER_OK, ACPI_POWER_OK, false);
    }
    printf("POWER_DISCOVERY cases=%u status=PASS\n", runs);
}
