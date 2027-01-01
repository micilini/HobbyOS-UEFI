/* Included only by the isolated Q35 test build of starter.c. Keep OVMF's
 * ACPI and runtime tables untouched. Change only the handoff RSDP pointer. */
#ifndef HOBBYOS_Q35_REDUCED_FIXTURE
#error "This header is restricted to the reduced-power guest fixture"
#endif

static UINT8 probe_byte(UINT16 port)
{
    UINT8 value;
    __asm__ volatile("inb %w1,%0" : "=a"(value) : "d"(port));
    return value;
}

static BOOLEAN test_guest(void)
{
    UINT32 a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 31))) return FALSE;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(0x40000000), "c"(0));
    UINT32 vendor[] = {b, c, d};
    return !CompareMem(vendor, "KVMKVMKVM", 9) &&
           probe_byte(0xa40) == 0xa5 && probe_byte(0xa41) == 0x5a;
}

static UINT8 checksum_byte(const UINT8 *p, UINTN size)
{
    UINT8 sum = 0;
    for (UINTN i = 0; i < size; ++i) sum += p[i];
    return (UINT8)(0 - sum);
}

static void seal_bytes(UINT8 *p, UINTN size, UINTN offset)
{
    p[offset] = 0;
    p[offset] = checksum_byte(p, size);
}

static UINT32 get_u32(const UINT8 *p)
{
    UINT32 value;
    CopyMem(&value, p, sizeof(value));
    return value;
}

static const UINT8 *get_pointer(const UINT8 *p)
{
    const UINT8 *value;
    CopyMem(&value, p, sizeof(value));
    return value;
}

static UINT32 table_span(MemoryMap *map, const UINT8 *p)
{
    if (!low_range(p, 36) || !covered(map, p, 36, CONFIG_SOURCE)) return 0;
    UINT32 size = get_u32(p + 4);
    if (size < 36 || size > 256 * 1024 || !low_range(p, size) ||
        !covered(map, p, size, CONFIG_SOURCE) || checksum_byte(p, size)) return 0;
    return size;
}

static BOOLEAN reduced_handoff(BootInfo *info)
{
    if (!test_guest() || !info || !hobbyos_boot_header_valid(&info->header)) return FALSE;
    MemoryMap *map = info->memory_map;
    if (refresh_memory_map(map) != EFI_SUCCESS) return FALSE;
    const UINT8 *rsdp = info->rsdp;
    if (rsdp_size(map, rsdp, CONFIG_SOURCE) != 36 || !low_range(rsdp, 36) ||
        CompareMem(rsdp, "RSD PTR ", 8) || CompareMem(rsdp + 9, "BOCHS ", 6) ||
        rsdp[15] != 2 || checksum_byte(rsdp, 20) || checksum_byte(rsdp, 36)) return FALSE;

    const UINT8 *xsdt = get_pointer(rsdp + 24);
    UINT32 length = table_span(map, xsdt);
    if (length <= 36 || length > 36 + 256 * 8 || (length - 36) % 8 ||
        CompareMem(xsdt, "XSDT", 4)) return FALSE;
    const UINT8 *fadt = NULL;
    UINTN slot = 0;
    for (UINTN off = 36; off < length; off += 8) {
        const UINT8 *table = get_pointer(xsdt + off);
        UINT32 bytes = table_span(map, table);
        if (!bytes) return FALSE;
        if (!CompareMem(table, "FACP", 4)) {
            if (slot || bytes != 244 || table[8] != 3 ||
                CompareMem(table + 10, "BOCHS ", 6) || (get_u32(table + 112) & (1u << 20)))
                return FALSE;
            slot = off;
            fadt = table;
        }
    }
    if (!slot) return FALSE;
    const UINT8 *dsdt = get_pointer(fadt + 140);
    if ((UINTN)dsdt != get_u32(fadt + 40) || !table_span(map, dsdt) ||
        CompareMem(dsdt, "DSDT", 4)) return FALSE;

    EFI_PHYSICAL_ADDRESS area = 0x3fffffff;
    if (uefi_call_wrapper(BS->AllocatePages, 4, AllocateMaxAddress, EfiACPIReclaimMemory,
                          3, &area) != EFI_SUCCESS || (area & 4095) ||
        area < 4096 || area > 0x40000000 - 3 * EFI_PAGE_SIZE) return FALSE;
    UINT8 *root = (UINT8 *)(UINTN)area, *x = root + EFI_PAGE_SIZE, *f = x + EFI_PAGE_SIZE;
    if (refresh_memory_map(map) != EFI_SUCCESS ||
        !covered(map, root, 3 * EFI_PAGE_SIZE, RETAINED_RSDP)) return FALSE;
    SetMem(root, 3 * EFI_PAGE_SIZE, 0);
    CopyMem(root, rsdp, 36);
    CopyMem(x, xsdt, length);
    CopyMem(f, fadt, 244);
    /* Let the host compare all three copies against the original bytes. */
    CopyMem(root + 64, "HOBRED01", 8);
    CopyMem(root + 72, &rsdp, 8);
    SetMem(root + 16, 4, 0);
    CopyMem(root + 24, &x, 8);
    CopyMem(x + slot, &f, 8);

    UINT32 size = 268, flags = get_u32(f + 112) | (1u << 20);
    CopyMem(f + 4, &size, 4);
    f[8] = 5;
    SetMem(f + 48, 48, 0);
    SetMem(f + 148, 96, 0);
    CopyMem(f + 112, &flags, 4);
    for (UINTN i = 0; i < 2; ++i) {
        UINT8 *gas = f + 244 + 12 * i;
        UINT64 port = 0xa40 + i;
        gas[0] = 1;
        gas[1] = 8;
        gas[3] = 1;
        CopyMem(gas + 4, &port, 8);
    }
    seal_bytes(f, size, 9);
    seal_bytes(x, length, 9);
    seal_bytes(root, 20, 8);
    seal_bytes(root, 36, 32);
    if (checksum_byte(root, 20) || checksum_byte(root, 36) || checksum_byte(x, length) ||
        checksum_byte(f, size) || get_pointer(f + 140) != dsdt ||
        get_pointer(x + slot) != f || get_pointer(root + 24) != x) return FALSE;
    info->rsdp = root;
    return TRUE;
}
