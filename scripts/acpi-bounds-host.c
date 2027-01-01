/* A fresh process owns one init_acpi call. Host addresses are distinct from
 * physical addresses and each view ends at its requested byte count. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/acpi/acpi.h"
#include "../kernel/src/core/spinlock.h"
#include "../kernel/src/graphics/console.h"
#include "../kernel/src/memory/boot_address.h"
#include "../kernel/src/memory/firmware_mapping.h"
#include "../kernel/src/memory/physical_layout.h"

#define RSDP_PA UINT64_C(0x80003)
#define XSDT_PA UINT64_C(0x100001007)
#define RSDT_PA UINT64_C(0x11005)
#define CHILD_PA UINT64_C(0x20003)
#define SECOND_PA UINT64_C(0x21009)
#define FADT_PA UINT64_C(0x22001)
#define DSDT_PA UINT64_C(0x100023001)
#define LEGACY_PA UINT64_C(0x24007)
#define HEADER 36u
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "HOST_REFUSAL %s %d %s\n", scenario, __LINE__, #expr); exit(97); \
} } while (0)
#define CASE(name) (!strcmp(scenario, (name)))

static const char *scenario;
static boot_physical_objects_t boot;
static bool no_boot, frozen;
static spinlock_t *held;
static unsigned acquisitions, grants, releases, live, peak, faults, quarantined;
static bool excluded[OWNED_MAPPING_CAPACITY];
static unsigned capacity = OWNED_MAPPING_CAPACITY;
static uint64_t fault_pa;
static size_t fault_bytes;
static mapping_status_t fault_status;
static bool changed_length, changed_signature, changed_body;
static unsigned requests_after_init;
static uint8_t *input;

typedef struct {
    uint64_t pa;
    size_t size;
    uint8_t *data;
    unsigned requests;
} Region;

typedef struct {
    mapping_view_t view;
    uint8_t *storage;
    Region *region;
} Lease;

static Region regions[300];
static unsigned region_count;
static Lease active[OWNED_MAPPING_CAPACITY];
static char output[131072], first_output[131072];
static unsigned writes;
static size_t used;
volatile uint8_t g_console_debug_enabled = 1;

static Region *lookup(uint64_t pa)
{
    for (unsigned i = 0; i < region_count; ++i)
        if (regions[i].pa == pa) return &regions[i];
    return NULL;
}

static uint8_t *new_region(uint64_t pa, size_t size)
{
    CHECK(region_count < COUNT(regions) && !lookup(pa) && size);
    Region *r = &regions[region_count++];
    *r = (Region){ .pa = pa, .size = size, .data = calloc(size, 1) };
    CHECK(r->data);
    return r->data;
}

static void put(uint8_t *dst, unsigned bytes, uint64_t value)
{
    for (unsigned i = 0; i < bytes; ++i) dst[i] = value >> (8 * i);
}

static void checksum(uint8_t *p, size_t n, size_t field)
{
    CHECK(n > field);
    p[field] = 0;
    uint8_t sum = 0;
    for (size_t i = 0; i < n; ++i) sum += p[i];
    p[field] = (uint8_t)(0u - sum);
}

static void rsdp_sums(void)
{
    checksum(input, 20, 8);
    if (boot.rsdp_bytes >= 36) checksum(input, boot.rsdp_bytes, 32);
}

static void pointer(unsigned revision, unsigned size, uint64_t xsdt, uint32_t rsdt)
{
    CHECK(size >= 20);
    input = new_region(RSDP_PA, size);
    boot.rsdp = RSDP_PA;
    boot.rsdp_bytes = size;
    memcpy(input, "RSD PTR ", 8);
    input[15] = revision;
    put(input + 16, 4, rsdt);
    if (size >= 36) {
        put(input + 20, 4, size);
        put(input + 24, 8, xsdt);
    }
    rsdp_sums();
}

static uint8_t *table(uint64_t pa, const char sig[4], unsigned size)
{
    CHECK(size >= HEADER);
    uint8_t *p = new_region(pa, size);
    memcpy(p, sig, 4);
    put(p + 4, 4, size);
    p[8] = 3;
    checksum(p, size, 9);
    return p;
}

static uint8_t *root(bool wide, const uint64_t *links, unsigned count)
{
    unsigned stride = wide ? 8 : 4;
    unsigned size = HEADER + stride * count;
    uint8_t *p = table(wide ? XSDT_PA : RSDT_PA, wide ? "XSDT" : "RSDT", size);
    for (unsigned i = 0; i < count; ++i) {
        CHECK(wide || links[i] <= UINT32_MAX);
        put(p + HEADER + i * stride, stride, links[i]);
    }
    checksum(p, size, 9);
    return p;
}

static void fail_map(uint64_t physical, size_t bytes, mapping_status_t status)
{
    fault_pa = physical;
    fault_bytes = bytes;
    fault_status = status;
}

const boot_physical_objects_t *physical_boot_objects(void)
{
    CHECK(!frozen);
    return no_boot ? NULL : &boot;
}

mapping_status_t firmware_mapping_acquire(uint64_t physical, size_t bytes, mapping_view_t *out)
{
    ++acquisitions;
    if (frozen) ++requests_after_init;
    CHECK(!held && !frozen && out);
    CHECK(physical && physical < PHYSICAL_ADDRESS_LIMIT && bytes &&
          bytes <= PHYSICAL_ADDRESS_LIMIT - physical && bytes <= 1024u * 1024u);
    Region *r = lookup(physical);
    if (!r) return MAPPING_INVALID;
    ++r->requests;
    if (physical == fault_pa && bytes == fault_bytes) {
        ++faults;
        return fault_status;
    }
    if (bytes > r->size) return MAPPING_INVALID;
    if (live + quarantined == capacity) {
        ++faults;
        return MAPPING_EXHAUSTED;
    }
    unsigned index = 0;
    while (index < COUNT(active) && (active[index].storage || excluded[index])) ++index;
    CHECK(index < COUNT(active));
    Lease *l = &active[index];
    size_t padding = physical & 7u;
    l->storage = malloc(bytes + padding);
    CHECK(l->storage);
    uint8_t *cpu = l->storage + padding;
    memcpy(cpu, r->data, bytes);
    if (physical == CHILD_PA && bytes > HEADER) {
        if (changed_length) put(cpu + 4, 4, bytes - 1);
        if (changed_signature) memcpy(cpu, "SSDT", 4);
        if (changed_length || changed_signature) checksum(cpu, bytes, 9);
        if (changed_body) cpu[bytes - 1]++;
    }
    l->region = r;
    l->view = (mapping_view_t){
        .handle = { .generation = ++grants, .slot = index, .domain = 1 },
        .cpu = cpu, .physical = physical, .bytes = bytes
    };
    *out = l->view;
    if (physical == CHILD_PA && bytes == HEADER) {
        if (CASE("child-null-view")) out->cpu = NULL;
        if (CASE("child-short-view")) --out->bytes;
        if (CASE("child-aliased-view")) ++out->physical;
    }
    ++live;
    if (live > peak) peak = live;
    return MAPPING_OK;
}

mapping_status_t owned_mapping_release(mapping_handle_t h)
{
    CHECK(!held && !frozen && h.slot < COUNT(active) && h.domain == 1);
    Lease *l = &active[h.slot];
    CHECK(l->storage && l->view.handle.generation == h.generation && live);
    bool quarantine = CASE("child-quarantine") && l->view.physical == CHILD_PA;
    --live;
    free(l->storage);
    *l = (Lease){0};
    if (quarantine) {
        excluded[h.slot] = true;
        ++quarantined;
        return MAPPING_QUARANTINED;
    }
    ++releases;
    return MAPPING_OK;
}

static const void *retained(uint64_t pa)
{
    const void *found = NULL;
    for (unsigned i = 0; i < COUNT(active); ++i) {
        Lease *l = &active[i];
        if (!l->storage || l->view.physical != pa) continue;
        CHECK(!found && l->view.bytes == l->region->size);
        found = l->view.cpu;
    }
    return found;
}

irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    CHECK(lock && !held);
    held = lock;
    return 0x246;
}

void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    CHECK(lock == held && flags == 0x246);
    held = NULL;
}

void console_write(const char *s)
{
    CHECK(frozen && !held && s);
    size_t n = strlen(s);
    /* Two writes could reconstruct the expected text but let another CPU
     * insert a diagnostic between them. Check each callback before joining. */
    CHECK(n > 1 && strchr(s, '\n') == s + n - 1 && !strchr(s, '\r'));
    CHECK(used + n < sizeof(output));
    memcpy(output + used, s, n + 1);
    used += n;
    ++writes;
}

void console_put_char(char c) { console_write((char[]){c, 0}); }
void console_print_dec(uint64_t v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%" PRIu64, v);
    console_write(buf);
}
void console_print_hex(uint64_t v)
{
    char buf[32];
    snprintf(buf, sizeof(buf), "%" PRIX64, v);
    console_write(buf);
}
void console_write_debug(const char *s) { if (g_console_debug_enabled) console_write(s); }
void console_put_char_debug(char c) { if (g_console_debug_enabled) console_put_char(c); }
void console_print_dec_debug(uint64_t v) { if (g_console_debug_enabled) console_print_dec(v); }
void console_print_hex_debug(uint64_t v) { if (g_console_debug_enabled) console_print_hex(v); }

static void discover(unsigned count)
{
    init_acpi(input);
    frozen = true;
    CHECK(!writes && !held && grants == releases + live + quarantined);
    CHECK(acpi_inventory_count() == count);
    CHECK(!acpi_inventory_at(count) && !acpi_inventory_at(UINT32_MAX));
}

static void entry(unsigned index, uint64_t pa, AcpiTableStatus status)
{
    const AcpiTableEntry *e = acpi_inventory_at(index);
    CHECK(e && e->index == index && e->physical == pa && e->status == status);
    if (status == ACPI_TABLE_OK) {
        Region *r = lookup(pa);
        CHECK(e->table && e->table == retained(pa) && r);
        CHECK(e->length == r->size && e->revision == r->data[8]);
        CHECK(!memcmp(e->signature, r->data, 4) && !e->signature[4]);
    } else CHECK(!e->table);
}

static void find(const char *sig, unsigned count, uint64_t first)
{
    const void *address = (void *)1;
    uint64_t pa = 1, bytes = 1, actual = 0;
    CHECK(acpi_retained_observe(sig, &address, &pa, &bytes) == count);
    const void *want = count ? retained(first) : NULL;
    CHECK(address == want && pa == first && bytes == (count ? lookup(first)->size : 0));
    CHECK(acpi_retained_table(sig, &actual) == want && (!count || actual == first));
    CHECK(acpi_find_table(sig) == want);
}

static void observe_root(unsigned index, uint64_t pa)
{
    const void *address = NULL;
    uint32_t bytes = 0;
    const void *want = retained(pa);
    CHECK(acpi_observe_root(index, &address, &bytes) == (want != NULL));
    if (want) CHECK(address == want && bytes == lookup(pa)->size);
}

static uint64_t digest = UINT64_C(14695981039346656037);

static void mix(uint64_t value)
{
    digest = (digest ^ value) * UINT64_C(1099511628211);
}

static void query(void)
{
    const char *statuses[] = {"absent", "ok", "invalid", "checksum", "unsupported", "no_space", "unmapped"};
    for (unsigned i = 0; i < COUNT(statuses); ++i)
        CHECK(!strcmp(acpi_table_status_name((AcpiTableStatus)i), statuses[i]));
    unsigned n = acpi_inventory_count();
    CHECK(n <= 256);
    mix(n);
    for (unsigned i = 0; i < n; ++i) {
        const AcpiTableEntry *row = acpi_inventory_at(i);
        CHECK(row && row->index == i);
        entry(i, row->physical, row->status);
        mix(row->physical); mix(row->length); mix(row->status); mix(row->revision);
        for (unsigned k = 0; k < 4; ++k) mix((uint8_t)row->signature[k]);
    }
    const char *names[] = {"RSDP","XSDT","RSDT","FACP","DSDT","MCFG","APIC","SRAT","SLIT","????"};
    for (unsigned i = 0; i < COUNT(names); ++i) mix(acpi_table_status(names[i]));
    observe_root(0, RSDP_PA);
    observe_root(1, XSDT_PA);
    observe_root(2, RSDT_PA);
    CHECK(!acpi_find_table(NULL) && !acpi_find_table("") && !acpi_find_table("M"));
    CHECK(!acpi_retained_table("MCFG", NULL));
    CHECK(!acpi_retained_observe(NULL, NULL, NULL, NULL));
    find("????", 0, 0);
    (void)acpi_get_fadt();
    (void)acpi_get_dsdt();
    (void)acpi_get_pmbase();
}

static void finish(const char *printing)
{
    CHECK(frozen);
    unsigned before = acquisitions, alive = live;
    query();
    uint64_t reference = digest;
    for (unsigned pass = 0; pass < 3; ++pass) {
        writes = used = 0;
        output[0] = 0;
        if (!strcmp(printing, "normal")) {
            acpi_list_tables();
            CHECK(writes && used);
            if (!pass) strcpy(first_output, output);
            CHECK(!strcmp(first_output, output));
            writes = used = 0;
            output[0] = 0;
            acpi_list_tables_debug();
            CHECK(writes && !strcmp(first_output, output));
        } else if (!strcmp(printing, "muted")) {
            acpi_list_tables_debug();
            CHECK(!writes && !used);
        } else CHECK(!strcmp(printing, "omitted"));
        digest = UINT64_C(14695981039346656037);
        query();
        CHECK(digest == reference && live == alive && acquisitions == before);
    }
    CHECK(!held && !requests_after_init && live + releases + quarantined == grants);
    for (unsigned i = 0; i < COUNT(active); ++i) {
        Lease *l = &active[i];
        if (!l->storage) continue;
        CHECK(l->view.bytes == l->region->size);
        CHECK(!memcmp(l->view.cpu, l->region->data, l->view.bytes));
        free(l->storage);
    }
    for (unsigned i = 0; i < region_count; ++i) free(regions[i].data);
    printf("{\"case\":\"%s\",\"queries\":4,\"acquisitions\":%u,\"grants\":%u,"
           "\"releases\":%u,\"retained\":%u,\"peak\":%u,\"faults\":%u,"
           "\"late_maps\":%u,\"quarantined\":%u,\"digest\":\"%016" PRIx64 "\"}\n",
           scenario, acquisitions, grants, releases, live, peak, faults,
           requests_after_init, quarantined, reference);
}

static void layout(bool wide)
{
    pointer(wide ? 2 : 0, wide ? 36 : 20, wide ? XSDT_PA : 0, RSDT_PA);
    /* The legacy table exists in both boots. A valid XSDT wins. */
    const uint64_t links[] = {CHILD_PA, SECOND_PA, FADT_PA, CHILD_PA, 0x26005, 0x27001};
    if (wide) {
        root(true, links, COUNT(links));
        root(false, links + 1, 1);
    } else root(false, links, COUNT(links));
    table(CHILD_PA, "MCFG", 60);
    table(SECOND_PA, "MCFG", 76);
    uint8_t *f = table(FADT_PA, "FACP", 148);
    put(f + 40, 4, LEGACY_PA);
    put(f + 140, 8, DSDT_PA);
    checksum(f, 148, 9);
    table(LEGACY_PA, "DSDT", 42);
    table(DSDT_PA, "DSDT", 54);
    table(0x26005, "APIC", 44);
    table(0x27001, "SRAT", 48);
    discover(COUNT(links));
    CHECK(live == 8);
    CHECK(acpi_table_status("RSDP") == ACPI_TABLE_OK);
    CHECK(acpi_table_status(wide ? "XSDT" : "RSDT") == ACPI_TABLE_OK);
    CHECK(acpi_table_status("SLIT") == ACPI_TABLE_ABSENT);
    CHECK(lookup(CHILD_PA)->requests == 2 && !lookup(LEGACY_PA)->requests);
    if (wide) CHECK(!lookup(RSDT_PA)->requests);
    for (unsigned i = 0; i < COUNT(links); ++i) entry(i, links[i], ACPI_TABLE_OK);
    CHECK(acpi_inventory_at(0)->table == acpi_inventory_at(3)->table);
    CHECK(acpi_inventory_at(0)->table != acpi_inventory_at(1)->table);
    for (unsigned i = 0; i < 4; ++i) {
        find("MCFG", 3, CHILD_PA);
        find("FACP", 1, FADT_PA);
        find("APIC", 1, 0x26005);
        find("SRAT", 1, 0x27001);
        CHECK(acpi_get_fadt() == retained(FADT_PA));
        CHECK(acpi_get_dsdt() == retained(DSDT_PA));
        uint64_t pa = 0;
        CHECK(acpi_retained_table("DSDT", &pa) == retained(DSDT_PA) && pa == DSDT_PA);
    }
}

static void rsdp_case(void)
{
    unsigned size = 36;
    AcpiTableStatus expected = ACPI_TABLE_INVALID;
    if (CASE("rsdp-largest")) size = 4096;
    if (CASE("rsdp-oversize")) size = 4097;
    pointer(2, size, XSDT_PA, 0);
    root(true, (uint64_t[]){CHILD_PA}, 1);
    table(CHILD_PA, "TEST", HEADER);
    if (CASE("rsdp-largest")) expected = ACPI_TABLE_OK;
    else if (CASE("rsdp-oversize")) { /* prepared above */ }
    else if (CASE("rsdp-signature")) { input[0] = 'X'; rsdp_sums(); }
    else if (CASE("rsdp-base-sum")) {
        ++input[8]; checksum(input, 36, 32); expected = ACPI_TABLE_CHECKSUM;
    } else if (CASE("rsdp-extended-sum")) { ++input[32]; expected = ACPI_TABLE_CHECKSUM; }
    else if (CASE("rsdp-revision")) { input[15] = 1; rsdp_sums(); expected = ACPI_TABLE_UNSUPPORTED; }
    else if (CASE("rsdp-short-base")) boot.rsdp_bytes = 19;
    else if (CASE("rsdp-short-extension")) boot.rsdp_bytes = 35;
    else if (CASE("rsdp-short-length")) { put(input + 20, 4, 35); rsdp_sums(); }
    else if (CASE("rsdp-long-length")) { put(input + 20, 4, 37); rsdp_sums(); }
    else if (CASE("rsdp-max-length")) { put(input + 20, 4, UINT32_MAX); rsdp_sums(); }
    else if (CASE("rsdp-overflow")) boot.rsdp = UINT64_MAX - 17;
    else if (CASE("rsdp-physical-limit")) boot.rsdp = PHYSICAL_ADDRESS_LIMIT - 20;
    else if (CASE("rsdp-null")) { input = NULL; expected = ACPI_TABLE_ABSENT; }
    else if (CASE("rsdp-no-handoff")) { no_boot = true; expected = ACPI_TABLE_ABSENT; }
    else if (CASE("rsdp-pressure")) { capacity = 0; expected = ACPI_TABLE_NO_SPACE; }
    else if (CASE("rsdp-unmapped")) {
        fail_map(RSDP_PA, 36, MAPPING_INVALID); expected = ACPI_TABLE_UNMAPPED;
    } else CHECK(0);
    bool valid = expected == ACPI_TABLE_OK;
    discover(valid);
    CHECK(acpi_table_status("RSDP") == expected);
    CHECK(live == (valid ? 3u : 0u));
    if (!valid) CHECK(!lookup(XSDT_PA)->requests && !lookup(CHILD_PA)->requests);
    else find("TEST", 1, CHILD_PA);
}

static void root_case(void)
{
    bool legacy = CASE("root-rsdt-stride") || CASE("root-rsdt-signature");
    bool fallback = !strncmp(scenario, "fallback-", 9);
    pointer(legacy ? 0 : 2, legacy ? 20 : 36, legacy ? 0 : XSDT_PA,
            legacy || fallback ? RSDT_PA : 0);
    AcpiTableStatus expected = ACPI_TABLE_INVALID;
    uint64_t links[257];
    for (unsigned i = 0; i < COUNT(links); ++i) links[i] = CHILD_PA;
    uint8_t *p = NULL;
    if (fallback) root(false, (uint64_t[]){SECOND_PA}, 1);
    table(CHILD_PA, "OEM ", HEADER);
    table(SECOND_PA, "TEST", 37);
    if (CASE("root-empty")) root(true, NULL, 0);
    else if (CASE("root-over-limit") || CASE("fallback-limit")) {
        root(true, links, 257); expected = ACPI_TABLE_NO_SPACE;
    } else if (CASE("root-limit")) {
        root(true, links, 256);
        discover(256);
        CHECK(live == 3 && lookup(CHILD_PA)->requests == 1);
        find("OEM ", 256, CHILD_PA);
        for (unsigned i = 0; i < 256; ++i) entry(i, CHILD_PA, ACPI_TABLE_OK);
        return;
    } else if (CASE("root-stride") || CASE("root-rsdt-stride")) {
        unsigned n = HEADER + (legacy ? 5 : 9);
        p = table(legacy ? RSDT_PA : XSDT_PA, legacy ? "RSDT" : "XSDT", n);
        put(p + 36, legacy ? 4 : 8, CHILD_PA);
        checksum(p, n, 9);
    } else {
        p = root(!legacy, links, 1);
        if (CASE("root-rsdt-signature") || CASE("root-signature") || CASE("fallback-signature")) {
            memcpy(p, "TEST", 4); checksum(p, legacy ? 40 : 44, 9);
        } else if (CASE("root-checksum") || CASE("fallback-checksum")) {
            ++p[9]; expected = ACPI_TABLE_CHECKSUM;
        } else if (CASE("root-small")) put(p + 4, 4, HEADER - 1);
        else if (CASE("root-overflow") || CASE("fallback-overflow")) {
            put(input + 24, 8, UINT64_MAX - 5); rsdp_sums();
        } else if (CASE("root-unmapped") || CASE("fallback-unmapped")) {
            fail_map(XSDT_PA, HEADER, MAPPING_INVALID); expected = ACPI_TABLE_UNMAPPED;
        } else if (CASE("root-pressure") || CASE("fallback-pressure")) {
            fail_map(XSDT_PA, 44, MAPPING_EXHAUSTED); expected = ACPI_TABLE_NO_SPACE;
        } else if (CASE("root-missing-body")) {
            put(p + 4, 4, 52); expected = ACPI_TABLE_UNMAPPED;
        } else if (CASE("root-unsupported")) {
            fail_map(XSDT_PA, HEADER, MAPPING_UNSUPPORTED); expected = ACPI_TABLE_UNSUPPORTED;
        } else CHECK(0);
    }
    discover(fallback);
    CHECK(acpi_table_status(legacy ? "RSDT" : "XSDT") == expected);
    CHECK(!lookup(CHILD_PA)->requests && live == (fallback ? 3u : 1u));
    if (fallback) {
        CHECK(acpi_table_status("RSDT") == ACPI_TABLE_OK);
        entry(0, SECOND_PA, ACPI_TABLE_OK);
        find("TEST", 1, SECOND_PA);
    }
}

static void root_selection(void)
{
    pointer(2, 36, XSDT_PA, RSDT_PA);
    uint8_t *x = root(true, (uint64_t[]){CHILD_PA}, 1);
    uint8_t *r = root(false, (uint64_t[]){SECOND_PA}, 1);
    table(CHILD_PA, "TEST", 37);
    table(SECOND_PA, "SSDT", 38);
    if (CASE("selection-rsdt-only")) {
        put(input + 24, 8, 0);
        rsdp_sums();
        discover(1);
        CHECK(!lookup(XSDT_PA)->requests && live == 3);
        CHECK(acpi_table_status("XSDT") == ACPI_TABLE_ABSENT);
        CHECK(acpi_table_status("RSDT") == ACPI_TABLE_OK);
        find("SSDT", 1, SECOND_PA);
    } else if (CASE("selection-both-invalid")) {
        ++x[9]; ++r[9];
        discover(0);
        CHECK(live == 1 && acpi_table_status("XSDT") == ACPI_TABLE_CHECKSUM);
        CHECK(acpi_table_status("RSDT") == ACPI_TABLE_CHECKSUM);
        CHECK(!lookup(SECOND_PA)->requests);
    } else if (CASE("selection-no-root")) {
        put(input + 16, 4, 0);
        put(input + 24, 8, 0);
        rsdp_sums();
        discover(0);
        CHECK(live == 1 && acpi_table_status("XSDT") == ACPI_TABLE_ABSENT);
        CHECK(acpi_table_status("RSDT") == ACPI_TABLE_ABSENT);
        CHECK(!lookup(XSDT_PA)->requests && !lookup(RSDT_PA)->requests);
    } else {
        CHECK(CASE("selection-bad-rsdp"));
        ++input[32];
        discover(0);
        CHECK(!live && acpi_table_status("RSDP") == ACPI_TABLE_CHECKSUM);
        CHECK(!lookup(XSDT_PA)->requests && !lookup(RSDT_PA)->requests);
    }
    CHECK(!lookup(CHILD_PA)->requests);
}

static void many_tables(void)
{
    uint64_t links[256];
    for (unsigned i = 0; i < COUNT(links); ++i) {
        links[i] = UINT64_C(0x100003) + i * 4096;
        table(links[i], "SSDT", HEADER + 4);
    }
    pointer(2, 36, XSDT_PA, 0);
    root(true, links, COUNT(links));
    discover(256);
    CHECK(live == 258 && peak <= 259);
    for (unsigned i = 0; i < COUNT(links); ++i) entry(i, links[i], ACPI_TABLE_OK);
    find("SSDT", 256, links[0]);
}

static void child_case(void)
{
    pointer(2, 36, XSDT_PA, 0);
    AcpiTableStatus status = ACPI_TABLE_INVALID;
    uint64_t pa = CHILD_PA;
    unsigned size = 60;
    const char *sig = "MCFG";
    if (CASE("child-zero")) pa = 0;
    else if (CASE("child-overflow")) pa = UINT64_MAX - 4;
    else if (CASE("child-limit")) pa = PHYSICAL_ADDRESS_LIMIT;
    else if (CASE("child-limit-prefix")) pa = PHYSICAL_ADDRESS_LIMIT - 35;
    else if (CASE("child-limit-body")) pa = PHYSICAL_ADDRESS_LIMIT - HEADER;
    else if (CASE("child-cycle")) pa = XSDT_PA;
    else if (CASE("child-overlap-prefix")) pa = XSDT_PA + 4;
    else if (CASE("child-overlap-body")) pa = XSDT_PA - HEADER;
    else if (CASE("child-overlap-rsdp")) pa = RSDP_PA + 12;
    else if (CASE("child-short-mcfg")) size = 43;
    else if (CASE("child-short-apic")) { sig = "APIC"; size = 43; }
    else if (CASE("child-short-hpet")) { sig = "HPET"; size = 55; }
    else if (CASE("child-short-srat")) { sig = "SRAT"; size = 47; }
    else if (CASE("child-short-slit")) { sig = "SLIT"; size = 43; }
    else if (CASE("child-short-wdat")) { sig = "WDAT"; size = 67; }
    else if (CASE("child-short-wdrt")) { sig = "WDRT"; size = 70; }
    else if (CASE("child-short-spcr")) { sig = "SPCR"; size = 79; }
    else if (CASE("child-exact-end")) {
        pa = PHYSICAL_ADDRESS_LIMIT - size; status = ACPI_TABLE_OK;
    } else if (CASE("child-across-pages")) {
        pa = 0x8000fffdu; status = ACPI_TABLE_OK;
    }
    else if (CASE("child-repeated-root")) sig = "RSDT";
    else if (CASE("child-direct-dsdt")) sig = "DSDT";
    else if (CASE("child-size-limit")) {
        /* An entire MiB at CHILD_PA would cover both SECOND_PA and RSDP. */
        pa = UINT64_C(0x400003);
        sig = "OEM "; size = 1024u * 1024u; status = ACPI_TABLE_OK;
    } else if (CASE("child-covers-rsdp")) {
        sig = "OEM "; pa = RSDP_PA - 4096; size = 1024u * 1024u;
    }
    root(true, (uint64_t[]){pa, SECOND_PA}, 2);
    uint8_t *p = NULL;
    if (pa && pa != XSDT_PA && pa <= PHYSICAL_ADDRESS_LIMIT - HEADER)
        p = table(pa, sig, size);
    table(SECOND_PA, "TEST", 40);
    if (CASE("child-high-byte")) { p[0] = 0x80; checksum(p, size, 9); }
    else if (CASE("child-control")) { p[2] = '\n'; checksum(p, size, 9); }
    else if (CASE("child-checksum")) { ++p[9]; status = ACPI_TABLE_CHECKSUM; }
    else if (CASE("child-short")) put(p + 4, 4, 35);
    else if (CASE("child-empty")) put(p + 4, 4, 0);
    else if (CASE("child-max-int")) { put(p + 4, 4, UINT32_MAX); status = ACPI_TABLE_UNSUPPORTED; }
    else if (CASE("child-oversize")) { put(p + 4, 4, 1024u * 1024u + 1); status = ACPI_TABLE_UNSUPPORTED; }
    else if (CASE("child-incomplete")) { put(p + 4, 4, 61); status = ACPI_TABLE_UNMAPPED; }
    else if (CASE("child-changed-length")) changed_length = true;
    else if (CASE("child-changed-signature")) changed_signature = true;
    else if (CASE("child-changed-sum")) { changed_body = true; status = ACPI_TABLE_CHECKSUM; }
    else if (CASE("child-quarantine")) status = ACPI_TABLE_UNMAPPED;
    else if (CASE("child-no-header")) {
        fail_map(CHILD_PA, HEADER, MAPPING_INVALID); status = ACPI_TABLE_UNMAPPED;
    } else if (CASE("child-busy")) {
        fail_map(CHILD_PA, 60, MAPPING_BUSY); status = ACPI_TABLE_UNMAPPED;
    } else if (CASE("child-unsupported")) {
        fail_map(CHILD_PA, 60, MAPPING_UNSUPPORTED); status = ACPI_TABLE_UNSUPPORTED;
    } else if (CASE("child-pressure-header")) {
        fail_map(CHILD_PA, HEADER, MAPPING_EXHAUSTED); status = ACPI_TABLE_NO_SPACE;
    } else if (CASE("child-pressure-body")) {
        fail_map(CHILD_PA, 60, MAPPING_NO_MEMORY); status = ACPI_TABLE_NO_SPACE;
    }
    discover(2);
    CHECK(live == (status == ACPI_TABLE_OK ? 4u : 3u));
    entry(0, pa, status);
    entry(1, SECOND_PA, ACPI_TABLE_OK);
    find("TEST", 1, SECOND_PA);
    if (status == ACPI_TABLE_OK) find(sig, 1, pa);
    else find("MCFG", 0, 0);
    if (fault_pa) CHECK(faults == 1);
    if (CASE("child-quarantine")) CHECK(quarantined == 1 && lookup(CHILD_PA)->requests == 1);
}

static void duplicates(void)
{
    pointer(2, 36, XSDT_PA, 0);
    root(true, (uint64_t[]){CHILD_PA, SECOND_PA}, 2);
    uint8_t *bad = table(CHILD_PA, "MCFG", 60);
    uint8_t *second = table(SECOND_PA, "MCFG", 76);
    if (CASE("duplicates-pressure")) {
        capacity = 3;
        discover(2);
        CHECK(live == 3 && faults == 1);
        entry(0, CHILD_PA, ACPI_TABLE_OK);
        entry(1, SECOND_PA, ACPI_TABLE_NO_SPACE);
        find("MCFG", 1, CHILD_PA);
        return;
    }
    ++bad[9];
    if (CASE("duplicates-both-invalid")) ++second[9];
    discover(2);
    entry(0, CHILD_PA, ACPI_TABLE_CHECKSUM);
    if (CASE("duplicates-both-invalid")) {
        entry(1, SECOND_PA, ACPI_TABLE_CHECKSUM);
        CHECK(live == 2 && acpi_table_status("MCFG") == ACPI_TABLE_CHECKSUM);
        find("MCFG", 0, 0);
    } else {
        CHECK(CASE("duplicates-first-invalid"));
        entry(1, SECOND_PA, ACPI_TABLE_OK);
        CHECK(live == 3 && acpi_table_status("MCFG") == ACPI_TABLE_OK);
        find("MCFG", 1, SECOND_PA);
    }
}

static void indirect(void)
{
    pointer(2, 36, XSDT_PA, 0);
    root(true, (uint64_t[]){FADT_PA}, 1);
    unsigned size = CASE("indirect-short-fadt") ? 115 : CASE("indirect-legacy") ? 116 : 148;
    uint8_t *fadt = table(FADT_PA, "FACP", size);
    put(fadt + 40, 4, LEGACY_PA);
    if (size >= 148) put(fadt + 140, 8, DSDT_PA);
    AcpiTableStatus expected = ACPI_TABLE_OK;
    uint64_t chosen = size == 116 ? LEGACY_PA : DSDT_PA;
    uint8_t *dsdt = table(DSDT_PA, "DSDT", 41);
    table(LEGACY_PA, "DSDT", 40);
    if (CASE("indirect-zero-extended")) {
        put(fadt + 140, 8, 0); chosen = LEGACY_PA;
    } else if (CASE("indirect-none")) {
        put(fadt + 140, 8, 0); put(fadt + 40, 4, 0); expected = ACPI_TABLE_ABSENT;
    } else if (CASE("indirect-checksum")) {
        ++dsdt[9]; expected = ACPI_TABLE_CHECKSUM;
    } else if (CASE("indirect-pressure")) {
        fail_map(DSDT_PA, 41, MAPPING_EXHAUSTED); expected = ACPI_TABLE_NO_SPACE;
    } else if (CASE("indirect-signature")) {
        memcpy(dsdt, "SSDT", 4); checksum(dsdt, 41, 9); expected = ACPI_TABLE_INVALID;
    } else if (CASE("indirect-overflow")) {
        put(fadt + 140, 8, UINT64_MAX); expected = ACPI_TABLE_INVALID;
    }
    checksum(fadt, size, 9);
    discover(1);
    if (size < 116) {
        entry(0, FADT_PA, ACPI_TABLE_INVALID);
        CHECK(live == 2 && !acpi_get_fadt() && !acpi_get_dsdt());
        CHECK(!lookup(DSDT_PA)->requests && !lookup(LEGACY_PA)->requests);
        return;
    }
    entry(0, FADT_PA, ACPI_TABLE_OK);
    CHECK(acpi_get_fadt() == retained(FADT_PA));
    CHECK(acpi_table_status("DSDT") == expected);
    if (expected == ACPI_TABLE_OK) {
        CHECK(live == 4 && acpi_get_dsdt() == retained(chosen));
        uint64_t physical = 0;
        CHECK(acpi_retained_table("DSDT", &physical) == retained(chosen) && physical == chosen);
    } else {
        CHECK(live == 3 && !acpi_get_dsdt());
        CHECK(!lookup(LEGACY_PA)->requests);
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) return 2;
    scenario = argv[1];
    g_console_debug_enabled = !strcmp(argv[2], "normal");
    if (CASE("xsdt")) layout(true);
    else if (CASE("rsdt")) layout(false);
    else if (CASE("distinct-limit")) many_tables();
    else if (!strncmp(scenario, "selection-", 10)) root_selection();
    else if (!strncmp(scenario, "rsdp-", 5)) rsdp_case();
    else if (!strncmp(scenario, "root-", 5) || !strncmp(scenario, "fallback-", 9)) root_case();
    else if (!strncmp(scenario, "child-", 6)) child_case();
    else if (!strncmp(scenario, "duplicates-", 11)) duplicates();
    else if (!strncmp(scenario, "indirect-", 9)) indirect();
    else CHECK(0);
    finish(argv[2]);
    return 0;
}
