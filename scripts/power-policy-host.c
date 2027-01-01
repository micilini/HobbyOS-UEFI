/* The firmware fields are input data. No firmware, PCI or port access. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/power/platform_policy.h"
#include "../kernel/src/power/power_sequence.h"

#define STANDARD "default"
#define EFI_FIRST "acer-x514-51t"
#define KBD_FIRST "acer-aoa110"
#define ACPI_FIRST "prefer-acpi"
#define CF9 "cf9-if-advertised"
#define BIOS "legacy-bios-if-present"

static unsigned checks;

static void check(const HobbyOSPlatformId *id, const char *expected)
{
    power_policy_t policy = power_policy_for(id);
    if (strcmp(policy.name, expected))
        fprintf(stderr, "case %u yielded %s, expected %s\n", checks, policy.name, expected);
    assert(!strcmp(policy.name, expected));
    assert(policy.prefer_efi_restart == !strcmp(expected, EFI_FIRST));
    assert(policy.prefer_8042_restart == !strcmp(expected, KBD_FIRST));
    assert(policy.prefer_acpi_restart == !strcmp(expected, ACPI_FIRST));
    assert(policy.prefer_cf9_restart == !strcmp(expected, CF9));
    assert(policy.prefer_legacy_restart == !strcmp(expected, BIOS));
    assert(!policy.prefer_efi_shutdown);
    ++checks;
}

typedef struct {
    const char *expected;
    HobbyOSPlatformId id;
} example_t;

#define SYSTEM(preference, maker, model) \
    {preference, {.system_vendor=maker, .product=model}}
#define MAINBOARD(preference, maker, model) \
    {preference, {.board_vendor=maker, .board=model}}
#define OPTIPLEX(model, part) \
    {BIOS, {.system_vendor="Dell Inc.", .product="OptiPlex " model, .board=part}}

/* One representative per documented condition, including both specific
 * 745 boards and an independent sample of the general 745 identity. */
static const example_t examples[] = {
    SYSTEM(KBD_FIRST, "Acer", "AOA110"),
    SYSTEM(EFI_FIRST, "Acer", "TravelMate X514-51T"),
    SYSTEM(CF9, "Apple Inc.", "MacBook5,2"),
    SYSTEM(CF9, "Apple Inc.", "MacBook6,1"),
    SYSTEM(CF9, "Apple Inc.", "MacBookPro5,1"),
    SYSTEM(CF9, "Apple Inc.", "Macmini3,1"),
    SYSTEM(CF9, "Apple Inc.", "iMac9,1"),
    SYSTEM(CF9, "Apple Inc.", "iMac10,1"),
    MAINBOARD(CF9, "ASRock", "Q1900DC-ITX"),
    MAINBOARD(BIOS, "ASUSTeK Computer INC.", "P4S800"),
    SYSTEM(ACPI_FIRST, "ASUSTeK COMPUTER INC.", "X205TA"),
    SYSTEM(ACPI_FIRST, "ASUSTeK COMPUTER INC.", "X205TAW"),
    SYSTEM(CF9, "Certec", "BPC600"),
    SYSTEM(BIOS, "Dell Inc.", "Dell DXP061"),
    SYSTEM(BIOS, "Dell Inc.", "Dell DM061"),
    SYSTEM(CF9, "Dell Inc.", "Latitude E5410"),
    SYSTEM(CF9, "Dell Inc.", "Latitude E5420"),
    SYSTEM(CF9, "Dell Inc.", "Latitude E6320"),
    SYSTEM(CF9, "Dell Inc.", "Latitude E6420"),
    OPTIPLEX("330", "0KP561"),
    OPTIPLEX("360", "0T656F"),
    SYSTEM(BIOS, "Dell Inc.", "OptiPlex 745"),
    OPTIPLEX("745", "0MM599"),
    OPTIPLEX("745", "0KW626"),
    OPTIPLEX("760", "0G919G"),
    {CF9, {.system_vendor="Dell Inc.", .product="OptiPlex 990", .bios_version="A06"}},
    SYSTEM(BIOS, "Dell Computer Corporation", "PowerEdge 300/500"),
    SYSTEM(BIOS, "Dell Computer Corporation", "PowerEdge 1300/450"),
    SYSTEM(BIOS, "Dell Computer Corporation", "PowerEdge 2400"),
    SYSTEM(CF9, "Dell", "C6100"),
    SYSTEM(CF9, "Dell Inc.", "Precision M6600"),
    SYSTEM(BIOS, "Dell Inc.", "Precision WorkStation T5400"),
    SYSTEM(BIOS, "Dell Inc.", "Precision WorkStation T7400"),
    SYSTEM(BIOS, "Dell Inc.", "Dell XPS710"),
    SYSTEM(ACPI_FIRST, "Dell Inc.", "OptiPlex 7450 AIO"),
    SYSTEM(BIOS, "Hewlett-Packard", "HP Compaq 6710b"),
    SYSTEM(CF9, "NA", "ZBOX-CI327NANO-GS-01"),
    SYSTEM(BIOS, "Sony Corporation", "VGN-Z540N")
};
_Static_assert(sizeof(examples)/sizeof(*examples) == 38, "x86 inventory coverage");

static void mutations(const example_t *sample)
{
    HobbyOSPlatformId copy = sample->id;
    char *fields[] = {copy.system_vendor, copy.product, copy.board_vendor, copy.board, copy.bios_version};
    for (unsigned i = 0; i < sizeof(fields)/sizeof(*fields); ++i) {
        char *field = fields[i];
        copy = sample->id;
        size_t bytes = strlen(field);
        assert(bytes + 2 < HOBBYOS_PLATFORM_NAME_BYTES);
        field[bytes + 1] = 'X'; /* data after the terminator */
        check(&copy, STANDARD);
        copy = sample->id;
        field[bytes] = '\n';
        check(&copy, STANDARD);
        memset(field, 'X', HOBBYOS_PLATFORM_NAME_BYTES); /* no terminator */
        check(&copy, STANDARD);
        memset(field, 0, HOBBYOS_PLATFORM_NAME_BYTES);
        field[0] = ' ';
        check(&copy, STANDARD);
        if (!bytes) continue;

        /* Removing the board condition leaves the generic 745 match. */
        const char *without = field == copy.board && !strcmp(copy.product, "OptiPlex 745")
            ? BIOS : STANDARD;
        memset(field, 0, HOBBYOS_PLATFORM_NAME_BYTES);
        check(&copy, without);
        copy = sample->id;
        field[bytes] = '#';
        check(&copy, without);
        copy = sample->id;
        memmove(field + 1, field, bytes);
        field[0] = '#';
        check(&copy, without);
    }
}

static void boundaries(void)
{
    static const example_t edge[] = {
        SYSTEM(STANDARD, "ACER", "AOA110"),
        SYSTEM(STANDARD, "Acer", "TravelMate X514-51"),
        SYSTEM(STANDARD, "Acer", "TravelMate X514-51T Pro"),
        SYSTEM(STANDARD, "Acer Inc.", "AOA110"),
        SYSTEM(STANDARD, "ASRock", "Q1900DC-ITX"),
        MAINBOARD(STANDARD, "Acer", "TravelMate X514-51T"),
        MAINBOARD(STANDARD, "ASUSTeK COMPUTER INC.", "P4S800"),
        SYSTEM(STANDARD, "Dell Inc.", "OptiPlex 7450"),
        SYSTEM(STANDARD, "Dell Inc.", "OptiPlex 990"),
        SYSTEM(CF9, "Dell Inc.", "PowerEdge C6100"),
        SYSTEM(STANDARD, "Dell Inc.", "PowerEdge C6100 rev. 1"),
        SYSTEM(CF9, "Apple Inc.", "MacBook5"),
        SYSTEM(CF9, "Apple Inc.", "MacBookPro5"),
        SYSTEM(STANDARD, "Apple Inc.", "MacBook50,1"),
        SYSTEM(STANDARD, "Apple Inc.", "MacBook5,"),
        SYSTEM(STANDARD, "Apple Inc.", "MacBookPro5,0"),
        SYSTEM(STANDARD, "Apple Inc.", "MacBookPro5,10"),
        SYSTEM(STANDARD, "Apple Inc.", "MacBookPro5,1x"),
        SYSTEM(BIOS, "Hewlett-Packard", "HP Compaq"),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq unknown"),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq 6710b clone"),
        SYSTEM(BIOS, "Dell Computer Corporation", "PowerEdge 300/"),
        SYSTEM(STANDARD, "Dell Computer Corporation", "PowerEdge 300/10000"),
        SYSTEM(STANDARD, "Dell Computer Corporation", "PowerEdge 3000/500"),
        {STANDARD, {.system_vendor="Dell Inc.", .product="OptiPlex 330", .board="0T656F"}},
        {ACPI_FIRST, {.system_vendor="Dell Inc.", .product="OptiPlex 7450 AIO", .board="0MM599"}},
        {STANDARD, {.system_vendor="Acer", .product="TravelMate X514-51T",
                    .board_vendor="ASRock", .board="Q1900DC-ITX"}},
        {STANDARD, {.system_vendor="Acer", .product="AOA110",
                    .board_vendor="ASUSTeK Computer INC.", .board="P4S800"}},
        {CF9, {.system_vendor="Apple Inc.", .product="MacBook5,1",
               .board_vendor="ASRock", .board="Q1900DC-ITX"}}
    };
    for (unsigned i = 0; i < sizeof(edge)/sizeof(*edge); ++i)
        check(&edge[i].id, edge[i].expected);

    HobbyOSPlatformId dell = {.system_vendor="Dell Inc.", .product="OptiPlex 990", .bios_version="A0"};
    for (unsigned i = 0; i < 256; ++i) {
        dell.bios_version[2] = (char)i;
        check(&dell, i >= '0' && i <= '9' ? CF9 : STANDARD);
    }
    HobbyOSPlatformId acer = {.system_vendor="Acer", .product="AOA110"};
    memset(acer.board, 'X', sizeof(acer.board)-1);
    check(&acer, KBD_FIRST);
    acer.board[sizeof(acer.board)-1] = 'X';
    check(&acer, STANDARD);
}

/* Keep the input immutable. Put the last meaningful byte next to the
 * terminator, or pad the whole remainder, including in the BIOS field. */
static HobbyOSPlatformId padded(const HobbyOSPlatformId *id, unsigned side)
{
    HobbyOSPlatformId copy = *id;
    char *fields[] = {copy.system_vendor, copy.product, copy.board_vendor, copy.board,
                      copy.bios_version};
    for (unsigned i = 0; i < sizeof(fields)/sizeof(*fields); ++i) {
        char *s = fields[i];
        size_t n = strlen(s);
        if (!n) continue;
        size_t spare = HOBBYOS_PLATFORM_NAME_BYTES - 1 - n;
        size_t left = side == 0 ? 0 : side == 1 ? spare : spare / 2;
        memmove(s + left, s, n);
        memset(s, ' ', left);
        memset(s + left + n, ' ', spare - left);
    }
    return copy;
}

static void variant_cases(void)
{
    for (unsigned i = 0; i < sizeof(examples)/sizeof(*examples); ++i) {
        for (unsigned side = 0; side < 3; ++side) {
            HobbyOSPlatformId id = padded(&examples[i].id, side);
            check(&id, examples[i].expected);
            char *s = id.product[0] ? id.product : id.board;
            s[side == 1 ? 0 : HOBBYOS_PLATFORM_NAME_BYTES - 2] = '#';
            check(&id, STANDARD);
        }
    }
    static const example_t variants[] = {
        SYSTEM(EFI_FIRST, "Acer", "TravelMate X514-51T "),
        SYSTEM(STANDARD, "Acer", "TravelMate  X514-51T"),
        SYSTEM(STANDARD, " Acer ", " AOA110  Clone "),
        SYSTEM(STANDARD, "Dell Inc.", " OptiPlex 7450 "),
        SYSTEM(CF9, " Dell ", " PowerEdge C6100 "),
        SYSTEM(STANDARD, "Dell Inc.", " Precision WorkStation T5400x "),
        {STANDARD, {.system_vendor="Dell Inc.", .product="OptiPlex 990", .bios_version=" A0 7 "}},
        {STANDARD, {.system_vendor="Acer ", .product=" AOA110 ",
                    .board_vendor=" ASRock ", .board=" Q1900DC-ITX"}},
        SYSTEM(BIOS, "Hewlett-Packard", "HP Compaq 6710b (GR680ET#AK8)"),
        SYSTEM(BIOS, " Hewlett-Packard ", " HP Compaq 6730b (GB990EA#ABD) "),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq dc5800 Small Form Factor"),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq dc5800 (GR680ET#AK8)"),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq 6710b (GR680ET#AK8) X"),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq 6710b (GR680ET#AK8"),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq 6710b (GR680ET#AK89)"),
        SYSTEM(STANDARD, "Hewlett-Packard", "HP Compaq 6710b (gr680ET#AK8)")
    };
    for (unsigned i = 0; i < sizeof(variants)/sizeof(*variants); ++i)
        check(&variants[i].id, variants[i].expected);

    HobbyOSPlatformId hp = {.system_vendor="Hewlett-Packard",
                            .product="HP Compaq 6710b (GR680ET#AK8)"};
    hp = padded(&hp, 1);
    for (unsigned i = 0; i < sizeof(" (GR680ET#AK8)") - 1; ++i) {
        char *byte = &hp.product[sizeof(hp.product) - 2 - i];
        char saved = *byte;
        *byte = '!';
        check(&hp, STANDARD);
        *byte = saved;
    }
}

static void firmware_quirk(void)
{
    AcpiFadt f = { .header = { .length = sizeof(f), .revision = 6,
                    .oem_id = "BOCHS ", .oem_table_id = "BXPC    " }, .flags = 1u << 20 };
    assert(!power_cold_reset_required(NULL));
    for (unsigned bits = 0; bits <= UINT16_MAX; ++bits) {
        f.iapc_boot_arch = bits;
        assert(power_cold_reset_required(&f) == !(bits & 2));
    }
    f.iapc_boot_arch = 0;
    for (unsigned i = 0; i < 14; ++i) {
        char *byte = i < 6 ? &f.header.oem_id[i] : &f.header.oem_table_id[i-6];
        *byte ^= 1;
        assert(!power_cold_reset_required(&f));
        *byte ^= 1;
    }
    f.flags = 0;
    assert(!power_cold_reset_required(&f));
    f.flags = 1u << 20;
    f.header.revision = 4;
    assert(!power_cold_reset_required(&f));
    f.header.revision = 5;
    f.header.length = 115;
    assert(!power_cold_reset_required(&f));
    f.header.length = 116;
    assert(power_cold_reset_required(&f));
    puts("POWER_FIRMWARE_PROFILE arch_values=65536 oem_positions=14 status=PASS");
}

/* Use the production selector and stop at its first reversible boundary.
 * A selected method must be followed by the explicit device-stop refusal.
 * No terminal operation, register write or firmware call is permitted. */
enum { NO_SERVICES = 0, UEFI = 1, LEGACY = 2, BOTH = UEFI | LEGACY };
static power_record_t trace[2];
static unsigned reports, routes;

static void observe(const power_record_t *r)
{
    assert(reports < 2);
    trace[reports++] = *r;
}

static bool online(uint32_t *count) { *count = 2; return true; }
static bool available(void) { return true; }
static bool unavailable(void) { return false; }
static uint8_t keyboard(uint16_t port) { assert(port == 0x64); return 0; }
static uint16_t pm1(uint16_t port) { assert(port == 0x404); return ACPI_PM1_SCI_EN; }
static void unexpected_reset(efi_reset_kind_t kind) { (void)kind; assert(0); }
static void unexpected_legacy(void) { assert(0); }
static bool unexpected_validation(power_request_t request) { (void)request; assert(0); }

static void select_route(const power_policy_t *policy, const acpi_power_plan_t *p,
                         power_request_t request, unsigned services, power_method_t expected)
{
    power_operations_t ops = {
        .read8 = keyboard, .read16 = pm1, .report = observe, .ready = online,
        .stop_devices = unavailable, .firmware_ready = services & UEFI ? available : unavailable,
        .firmware_reset = unexpected_reset, .pulse_delay = available,
        .revalidate = unexpected_validation, .prefer_acpi = policy->prefer_acpi_restart,
        .prefer_cf9 = policy->prefer_cf9_restart, .prefer_keyboard = policy->prefer_8042_restart,
        .prefer_legacy = policy->prefer_legacy_restart,
        .legacy_ready = services & LEGACY ? available : unavailable, .legacy_reset = unexpected_legacy,
        .prefer_firmware = request == POWER_RESTART ? policy->prefer_efi_restart :
                           policy->prefer_efi_shutdown || p->reduced
    };
    reports = 0;
    power_transition(request, p, &ops);
    assert(reports == 2 && trace[0].request == request && trace[0].event == POWER_PLAN);
    if (trace[0].method != expected)
        fprintf(stderr, "route %u (%s) yielded %u, expected %u\n",
                routes, policy->name, trace[0].method, expected);
    assert(trace[0].method == expected);
    uint16_t port = expected == POWER_I8042 ? 0x64 :
                    expected == POWER_ACPI_S5 ? p->pm1a :
                    expected == POWER_ACPI_RESET || expected == POWER_CHIPSET_RESET ?
                    p->reset_port : 0;
    assert(trace[0].port == port);
    assert(trace[1].event == POWER_REFUSE && trace[1].reason == POWER_DEVICE_BUSY);
    ++routes;
}

static void selection_cases(const example_t *sample)
{
    power_policy_t policy = power_policy_for(&sample->id);
    power_method_t full = !strcmp(sample->expected, KBD_FIRST) ? POWER_I8042 :
                          !strcmp(sample->expected, EFI_FIRST) ? POWER_UEFI_RESET :
                          !strcmp(sample->expected, CF9) ? POWER_CHIPSET_RESET :
                          !strcmp(sample->expected, BIOS) ? POWER_LEGACY_RESET :
                          POWER_ACPI_RESET;
    acpi_power_plan_t p = {
        .reset = ACPI_POWER_OK, .reset_port = 0xcf9, .reset_value = 6,
        .i8042 = ACPI_POWER_OK, .control = ACPI_POWER_OK, .pm1a = 0x404,
        .sleep = AML_STATIC_OK, .smi = ACPI_POWER_ABSENT
    };
    select_route(&policy, &p, POWER_RESTART, BOTH, full);
    select_route(&policy, &p, POWER_RESTART, UEFI,
                 full == POWER_LEGACY_RESET ? POWER_ACPI_RESET : full);
    select_route(&policy, &p, POWER_SHUTDOWN, BOTH, POWER_ACPI_S5);

    /* A model name cannot enable absent services, grant use of the 8042
     * or request the two-step chipset sequence on a different target. */
    p.i8042 = ACPI_POWER_NOT_ADVERTISED;
    select_route(&policy, &p, POWER_RESTART, NO_SERVICES,
                 full == POWER_CHIPSET_RESET ? POWER_CHIPSET_RESET : POWER_ACPI_RESET);
    p.reset_value = 15;
    select_route(&policy, &p, POWER_RESTART, NO_SERVICES, POWER_ACPI_RESET);
    p.reset_port = 0x804;
    p.reset_value = 6;
    select_route(&policy, &p, POWER_RESTART, NO_SERVICES, POWER_ACPI_RESET);

    p.reset = p.control = ACPI_POWER_ABSENT;
    p.sleep = AML_STATIC_ABSENT;
    p.reset_port = p.pm1a = p.reset_value = 0;
    select_route(&policy, &p, POWER_RESTART, UEFI, POWER_UEFI_RESET);
    select_route(&policy, &p, POWER_SHUTDOWN, BOTH, POWER_UEFI_SHUTDOWN);
}

int main(void)
{
    check(NULL, STANDARD);
    check(&(HobbyOSPlatformId){0}, STANDARD);
    for (unsigned i = 0; i < sizeof(examples)/sizeof(*examples); ++i) {
        check(&examples[i].id, examples[i].expected);
        mutations(&examples[i]);
    }
    boundaries();
    firmware_quirk();
    printf("POWER_POLICY rules=38 cases=%u status=PASS\n", checks);
    unsigned baseline = checks;
    variant_cases();
    printf("POWER_POLICY_VARIANTS cases=%u status=PASS\n", checks - baseline);
    for (unsigned i = 0; i < sizeof(examples)/sizeof(*examples); ++i)
        selection_cases(&examples[i]);
    printf("POWER_POLICY_SELECTION rules=38 cases=%u status=PASS\n", routes);
}
