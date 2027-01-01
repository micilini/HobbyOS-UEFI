#ifndef HOBBYOS_BOOT_SMBIOS_H
#define HOBBYOS_BOOT_SMBIOS_H

#include "boot.h"
#include "utils.h"

/* SMBIOS entry points are distinct from their structure tables. SMBIOS 3
 * publishes a maximum span, SMBIOS 2 an exact length and record count. */
typedef struct {
    const UINT8 *table;
    UINTN bytes, count, largest;
} SmbiosSpan;

enum { SMBIOS_MAX_BYTES = 1024 * 1024, SMBIOS_MAX_RECORDS = 65535 };

static BOOLEAN smbios_checksum(const UINT8 *p, UINTN bytes)
{
    UINT8 sum = 0;
    for (UINTN i = 0; i < bytes; ++i) sum += p[i];
    return sum == 0;
}

/* The caller has validated the fixed entry extent in the EFI memory map.
 * Both GNU-EFI wire types are packed. Do not take aligned pointers to fields. */
static BOOLEAN smbios_entry(const void *entry, BOOLEAN wide, SmbiosSpan *span)
{
    _Static_assert(sizeof(SMBIOS3_STRUCTURE_TABLE) == 24 && sizeof(SMBIOS_STRUCTURE_TABLE) == 31,
                   "Unexpected SMBIOS entry layout");
    if (wide) {
        const SMBIOS3_STRUCTURE_TABLE *ep = entry;
        if (memcmp(ep->AnchorString, "_SM3_", 5) || ep->EntryPointLength != sizeof(*ep) ||
            ep->MajorVersion != 3 || ep->EntryPointRevision != 1 || ep->Reserved ||
            !smbios_checksum(entry, sizeof(*ep))) return FALSE;
        *span = (SmbiosSpan){ .table=(const UINT8 *)(UINTN)ep->TableAddress,
                              .bytes=ep->TableMaximumSize };
    } else {
        const SMBIOS_STRUCTURE_TABLE *ep = entry;
        if (memcmp(ep->AnchorString, "_SM_", 4) || ep->EntryPointLength != sizeof(*ep) ||
            (ep->MajorVersion != 2 && ep->MajorVersion != 3) || ep->EntryPointRevision ||
            !smbios_checksum(entry, sizeof(*ep)) || memcmp(ep->IntermediateAnchorString, "_DMI_", 5) ||
            !smbios_checksum((const UINT8 *)entry + 16, 15) ||
            !ep->NumberOfSmbiosStructures || ep->NumberOfSmbiosStructures > ep->TableLength / 6u ||
            ep->MaxStructureSize < 6 || ep->MaxStructureSize > ep->TableLength ||
            ep->TableLength > UINT64_C(0x100000000) - ep->TableAddress) return FALSE;
        *span = (SmbiosSpan){ .table=(const UINT8 *)(UINTN)ep->TableAddress,
                              .bytes=ep->TableLength, .count=ep->NumberOfSmbiosStructures,
                              .largest=ep->MaxStructureSize };
    }
    return span->bytes >= 6 && span->bytes <= SMBIOS_MAX_BYTES;
}

/* end points at the second NUL of a validated string set. Keep only whole
 * printable names. Never export the serial or asset field via an alias. */
static BOOLEAN smbios_string(const UINT8 *record, const UINT8 *end, UINT8 index, char *out)
{
    if (!index || (record[0] && index == record[7]) ||
        (record[0] == 2 && record[1] >= 9 && index == record[8])) return TRUE;
    const UINT8 *p = record + record[1];
    while (p < end && *p) {
        const UINT8 *start = p;
        while (*p) ++p;
        if (--index == 0) {
            UINTN n = (UINTN)(p - start);
            if (n >= HOBBYOS_PLATFORM_NAME_BYTES) return TRUE;
            BOOLEAN visible = FALSE;
            for (UINTN i = 0; i < n; ++i) {
                if (start[i] < 0x20 || start[i] > 0x7e) return TRUE;
                if (start[i] != ' ') visible = TRUE;
            }
            if (visible)
                for (UINTN i = 0; i < n; ++i) out[i] = (char)start[i];
            return TRUE;
        }
        ++p;
    }
    return FALSE;
}

/* The table extent is already mapped. Walk by formatted length and the
 * terminating double NUL. Nothing is published before the final record. */
static BOOLEAN smbios_identity(const SmbiosSpan *span, HobbyOSPlatformId *id)
{
    const UINT8 *row[3] = {0}, *strings_end[3] = {0};
    const UINT8 *p = span->table, *end = p + span->bytes;
    BOOLEAN multiple_boards = FALSE;
    for (unsigned n = 1; n <= SMBIOS_MAX_RECORDS; ++n) {
        if (end - p < 6 || p[1] < 4 || end - p < p[1] + 2) return FALSE;
        const UINT8 *strings = p + p[1], *last = strings;
        while (last + 1 < end && (last[0] || last[1])) ++last;
        if (last + 1 >= end || (last != strings && !*strings)) return FALSE;
        const UINT8 *next = last + 2;
        if (span->count && (n > span->count || (UINTN)(next - p) > span->largest)) return FALSE;
        unsigned type = p[0];
        if (type == 127) {
            if (p[1] != 4 || last != strings ||
                (span->count && (n != span->count || next != end))) return FALSE;
            *id = (HobbyOSPlatformId){0};
            if (row[0] && !smbios_string(row[0], strings_end[0], row[0][5], id->bios_version))
                return FALSE;
            if (row[1] && (!smbios_string(row[1], strings_end[1], row[1][4], id->system_vendor) ||
                           !smbios_string(row[1], strings_end[1], row[1][5], id->product))) return FALSE;
            if (row[2] && !multiple_boards &&
                (!smbios_string(row[2], strings_end[2], row[2][4], id->board_vendor) ||
                 !smbios_string(row[2], strings_end[2], row[2][5], id->board))) return FALSE;
            return TRUE;
        }
        if (type <= 2) {
            if (p[1] < (type == 0 ? 18 : 8)) return FALSE;
            if (row[type]) {
                if (type != 2) return FALSE;
                multiple_boards = TRUE;
            }
            row[type] = p;
            strings_end[type] = last + 1;
        }
        p = next;
    }
    return FALSE;
}

#endif
