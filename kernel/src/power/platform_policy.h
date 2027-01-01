#ifndef HOBBYOS_POWER_PLATFORM_POLICY_H
#define HOBBYOS_POWER_PLATFORM_POLICY_H

#include "../../../shared/protocol.h"
#include <stdbool.h>
#include <stddef.h>
#include "../acpi/acpi.h"

/* Additional firmware quirk, independent of the SMBIOS model rules.
 * On the tested QEMU ACPI platform, OVMF warm reset uses only the 8042.
 * Without it firmware can wait forever. Select cold ResetSystem instead.
 * The fixed-width OEM fields include padding and have no terminator. */
static inline bool power_cold_reset_required(const AcpiFadt *f)
{
    if (!f || f->header.length < offsetof(AcpiFadt, reset_reg) ||
        f->header.revision < 5 || !(f->flags & (1u << 20)) || (f->iapc_boot_arch & 2u))
        return false;
    for (unsigned i = 0; i < sizeof(f->header.oem_id); ++i)
        if (f->header.oem_id[i] != "BOCHS "[i]) return false;
    for (unsigned i = 0; i < sizeof(f->header.oem_table_id); ++i)
        if (f->header.oem_table_id[i] != "BXPC    "[i]) return false;
    return true;
}

/* A model can order already admitted reset methods. It never supplies a
 * register, authorizes an I/O operation or changes the shutdown request. */
typedef struct {
    const char *name;
    bool prefer_efi_restart, prefer_efi_shutdown, prefer_8042_restart, prefer_acpi_restart;
    bool prefer_cf9_restart, prefer_legacy_restart;
} power_policy_t;

typedef enum {
    RESTART_STANDARD, RESTART_ACPI, RESTART_EFI, RESTART_8042,
    RESTART_LEGACY_BIOS, RESTART_CF9
} restart_preference_t;

typedef enum {
    MODEL_EXACT, MODEL_BOARD_ONLY, MODEL_ON_BOARD, MODEL_BIOS_A0X,
    MODEL_APPLE_REVISION, MODEL_COMPAQ, MODEL_POWEREDGE_CLOCK, MODEL_C6100
} restart_match_t;

typedef struct {
    restart_preference_t preference;
    restart_match_t match;
    const char *vendor, *model, *board;
} restart_rule_t;

/* The loader omits unavailable names. A nonempty field must be printable,
 * terminated and zero-padded, even if a particular rule does not need it. */
static inline bool power_field_valid(const char *field)
{
    bool visible = false;
    unsigned i = 0;
    while (i < HOBBYOS_PLATFORM_NAME_BYTES && field[i]) {
        if (field[i] < ' ' || field[i] > '~') return false;
        if (field[i] != ' ') visible = true;
        ++i;
    }
    if (i == HOBBYOS_PLATFORM_NAME_BYTES || (i && !visible)) return false;
    while (++i < HOBBYOS_PLATFORM_NAME_BYTES)
        if (field[i]) return false;
    return true;
}

/* Some SMBIOS producers pad printable strings to a fixed width. Only
 * outer ASCII spaces are padding. Internal spacing and case still matter. */
static inline const char *power_skip_padding(const char *s)
{
    while (*s == ' ') ++s;
    return s;
}

/* A notebook may append its regional SKU, e.g. 6710b (GR680ET#AK8).
 * Accept the complete shape only, never a free-form product suffix. */
static inline bool power_compaq_notebook(const char *s)
{
    const char *shape = "9999a (AA999AA#XXX)";
    for (; *shape; ++shape, ++s) {
        bool digit = *s >= '0' && *s <= '9';
        bool upper = *s >= 'A' && *s <= 'Z';
        switch (*shape) {
        case '9': if (!digit) return false; break;
        case 'a': if (*s < 'a' || *s > 'z') return false; break;
        case 'A': if (!upper) return false; break;
        case 'X': if (!upper && !digit) return false; break;
        default: if (*s != *shape) return false; break;
        }
    }
    return !*power_skip_padding(s);
}

/* Call only on fields checked by power_field_valid. A family suffix must
 * match its entire grammar. An embedded model string never qualifies. */
static inline bool power_model_matches(const char *field, const char *model, restart_match_t match)
{
    field = power_skip_padding(field);
    if (match == MODEL_C6100 && *field == 'P') model = "PowerEdge C6100";
    while (*model) {
        if (*field != *model) return false;
        ++field;
        ++model;
    }
    if (!*power_skip_padding(field)) return true;
    if (match == MODEL_APPLE_REVISION)
        return field[0] == ',' && field[1] >= '1' && field[1] <= '9' &&
               !*power_skip_padding(field + 2);
    if (match == MODEL_POWEREDGE_CLOCK) {
        unsigned count = 0;
        while (field[count] >= '0' && field[count] <= '9') ++count;
        return count && count <= 4 && !*power_skip_padding(field + count);
    }
    if (match == MODEL_COMPAQ && *field++ == ' ') {
        if (power_compaq_notebook(field)) return true;
        bool digit = false;
        while (*field && *field != ' ') {
            char c = *field++;
            if (c >= '0' && c <= '9') digit = true;
            else if (!(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z')) return false;
        }
        return digit && !*power_skip_padding(field);
    }
    return false;
}

static inline bool power_rule_matches(const HobbyOSPlatformId *id, const restart_rule_t *rule)
{
    if (rule->match == MODEL_BOARD_ONLY)
        return power_model_matches(id->board_vendor, rule->vendor, MODEL_EXACT) &&
               power_model_matches(id->board, rule->model, MODEL_EXACT);
    if (!power_model_matches(id->system_vendor, rule->vendor, MODEL_EXACT) &&
        !(rule->match == MODEL_C6100 && power_model_matches(id->system_vendor, "Dell Inc.", MODEL_EXACT)))
        return false;
    if (!power_model_matches(id->product, rule->model, rule->match)) return false;
    if (rule->match == MODEL_ON_BOARD)
        return power_model_matches(id->board, rule->board, MODEL_EXACT);
    if (rule->match == MODEL_BIOS_A0X) {
        const char *v = power_skip_padding(id->bios_version);
        return v[0] == 'A' && v[1] == '0' && v[2] >= '0' && v[2] <= '9' &&
               !*power_skip_padding(v + 3);
    }
    return true;
}

static inline power_policy_t power_policy_for(const HobbyOSPlatformId *id)
{
    /* Platform facts and supported families are listed in REINICIO-X86.md.
     * Model preferences are always subject to the live hardware checks. */
    static const restart_rule_t rules[] = {
        {RESTART_EFI, MODEL_EXACT, "Acer", "TravelMate X514-51T", NULL},
        {RESTART_8042, MODEL_EXACT, "Acer", "AOA110", NULL},
        {RESTART_ACPI, MODEL_EXACT, "ASUSTeK COMPUTER INC.", "X205TA", NULL},
        {RESTART_ACPI, MODEL_EXACT, "ASUSTeK COMPUTER INC.", "X205TAW", NULL},
        {RESTART_ACPI, MODEL_EXACT, "Dell Inc.", "OptiPlex 7450 AIO", NULL},

        {RESTART_CF9, MODEL_BOARD_ONLY, "ASRock", "Q1900DC-ITX", NULL},
        {RESTART_CF9, MODEL_APPLE_REVISION, "Apple Inc.", "MacBook5", NULL},
        {RESTART_CF9, MODEL_APPLE_REVISION, "Apple Inc.", "MacBookPro5", NULL},
        {RESTART_CF9, MODEL_EXACT, "Apple Inc.", "MacBook6,1", NULL},
        {RESTART_CF9, MODEL_EXACT, "Apple Inc.", "Macmini3,1", NULL},
        {RESTART_CF9, MODEL_EXACT, "Apple Inc.", "iMac9,1", NULL},
        {RESTART_CF9, MODEL_EXACT, "Apple Inc.", "iMac10,1", NULL},
        {RESTART_CF9, MODEL_EXACT, "Certec", "BPC600", NULL},
        {RESTART_CF9, MODEL_EXACT, "Dell Inc.", "Latitude E5410", NULL},
        {RESTART_CF9, MODEL_EXACT, "Dell Inc.", "Latitude E5420", NULL},
        {RESTART_CF9, MODEL_EXACT, "Dell Inc.", "Latitude E6320", NULL},
        {RESTART_CF9, MODEL_EXACT, "Dell Inc.", "Latitude E6420", NULL},
        {RESTART_CF9, MODEL_EXACT, "Dell Inc.", "Precision M6600", NULL},
        {RESTART_CF9, MODEL_BIOS_A0X, "Dell Inc.", "OptiPlex 990", NULL},
        {RESTART_CF9, MODEL_C6100, "Dell", "C6100", NULL},
        {RESTART_CF9, MODEL_EXACT, "NA", "ZBOX-CI327NANO-GS-01", NULL},

        {RESTART_LEGACY_BIOS, MODEL_BOARD_ONLY, "ASUSTeK Computer INC.", "P4S800", NULL},
        {RESTART_LEGACY_BIOS, MODEL_COMPAQ, "Hewlett-Packard", "HP Compaq", NULL},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Sony Corporation", "VGN-Z540N", NULL},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Dell Inc.", "Dell DXP061", NULL},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Dell Inc.", "Dell DM061", NULL},
        {RESTART_LEGACY_BIOS, MODEL_ON_BOARD, "Dell Inc.", "OptiPlex 330", "0KP561"},
        {RESTART_LEGACY_BIOS, MODEL_ON_BOARD, "Dell Inc.", "OptiPlex 360", "0T656F"},
        {RESTART_LEGACY_BIOS, MODEL_ON_BOARD, "Dell Inc.", "OptiPlex 760", "0G919G"},
        {RESTART_LEGACY_BIOS, MODEL_ON_BOARD, "Dell Inc.", "OptiPlex 745", "0MM599"},
        {RESTART_LEGACY_BIOS, MODEL_ON_BOARD, "Dell Inc.", "OptiPlex 745", "0KW626"},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Dell Inc.", "OptiPlex 745", NULL},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Dell Inc.", "Precision WorkStation T5400", NULL},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Dell Inc.", "Precision WorkStation T7400", NULL},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Dell Inc.", "Dell XPS710", NULL},
        {RESTART_LEGACY_BIOS, MODEL_POWEREDGE_CLOCK, "Dell Computer Corporation", "PowerEdge 300/", NULL},
        {RESTART_LEGACY_BIOS, MODEL_POWEREDGE_CLOCK, "Dell Computer Corporation", "PowerEdge 1300/", NULL},
        {RESTART_LEGACY_BIOS, MODEL_EXACT, "Dell Computer Corporation", "PowerEdge 2400", NULL}
    };
    const power_policy_t standard = {.name = "default"};
    if (!id || !power_field_valid(id->system_vendor) || !power_field_valid(id->product) ||
        !power_field_valid(id->board_vendor) || !power_field_valid(id->board) ||
        !power_field_valid(id->bios_version)) return standard;

    restart_preference_t preference = RESTART_STANDARD;
    for (unsigned i = 0; i < sizeof(rules) / sizeof(rules[0]); ++i) {
        if (!power_rule_matches(id, &rules[i])) continue;
        /* Two OptiPlex 745 board cases also match the general rule. Only
         * accept overlapping rules when they agree on the same method. */
        if (preference != RESTART_STANDARD && preference != rules[i].preference) return standard;
        preference = rules[i].preference;
    }
    switch (preference) {
    case RESTART_EFI: return (power_policy_t){.name = "acer-x514-51t", .prefer_efi_restart = true};
    case RESTART_8042: return (power_policy_t){.name = "acer-aoa110", .prefer_8042_restart = true};
    case RESTART_ACPI: return (power_policy_t){.name = "prefer-acpi", .prefer_acpi_restart = true};
    case RESTART_LEGACY_BIOS: return (power_policy_t){.name = "legacy-bios-if-present", .prefer_legacy_restart = true};
    case RESTART_CF9: return (power_policy_t){.name = "cf9-if-advertised", .prefer_cf9_restart = true};
    default: return standard;
    }
}

#endif
