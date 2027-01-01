#include "serial.h"
#include "utils.h"
#include <efipciio.h>
#include <stdint.h>
#include <stddef.h>

#ifndef HOBBYOS_SERIAL_SCAN_KNUP_OFFSETS
#define HOBBYOS_SERIAL_SCAN_KNUP_OFFSETS 0
#endif

#ifndef HOBBYOS_SERIAL_INCLUDE_KNUP_FALLBACK
#define HOBBYOS_SERIAL_INCLUDE_KNUP_FALLBACK 0
#endif

static inline void outb_u8(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb_u8(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void io_wait(void) { outb_u8(0x80, 0); }

enum
{
    UART_RBR_THR_DLL = 0,
    UART_IER_DLM = 1,
    UART_IIR_FCR = 2,
    UART_LCR = 3,
    UART_MCR = 4,
    UART_LSR = 5,
};

#define UART_LSR_THRE (1u << 5)

#pragma pack(push, 1)
typedef struct
{
    char Signature[8];
    uint8_t Checksum;
    char OemId[6];
    uint8_t Revision;
    uint32_t RsdtAddress;

    uint32_t Length;
    uint64_t XsdtAddress;
    uint8_t ExtendedChecksum;
    uint8_t Reserved[3];
} AcpiRsdp;

typedef struct
{
    char Signature[4];
    uint32_t Length;
    uint8_t Revision;
    uint8_t Checksum;
    char OemId[6];
    char OemTableId[8];
    uint32_t OemRevision;
    uint32_t CreatorId;
    uint32_t CreatorRevision;
} AcpiSdtHeader;

typedef struct
{
    uint8_t AddressSpace;
    uint8_t BitWidth;
    uint8_t BitOffset;
    uint8_t AccessSize;
    uint64_t Address;
} AcpiGas;

typedef struct
{
    AcpiSdtHeader Header;
    uint8_t InterfaceType;
    uint8_t Reserved[3];
    AcpiGas BaseAddress;
    uint8_t LegacyFields[28]; /* Remaining fields of the 80-byte base table. */
} AcpiSpcr;
#pragma pack(pop)

_Static_assert(sizeof(AcpiSpcr) == 80 && offsetof(AcpiSpcr, BaseAddress) == 40,
               "SPCR base table layout");

static uint8_t acpi_checksum8(const void *p, uint32_t len)
{
    const uint8_t *b = (const uint8_t *)p;
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++)
        sum = (uint8_t)(sum + b[i]);
    return sum;
}

#define UART_TX_POLL_LIMIT 2000000u
#define PCI_HANDLE_LIMIT 4096u
#define ACPI_ROOT_ENTRY_LIMIT 1024u
#define UART_IO_SLOTS (65536u / 8u)

/* One entry per possible aligned base. Keep first-seen order even when a
 * later source enables I/O decoding for an earlier candidate. */
static uint16_t candidates[UART_IO_SLOTS];
static uint8_t sources[UART_IO_SLOTS];
static unsigned candidate_count;
static uint8_t stalled[HOBBYOS_MAX_SERIAL_PORTS];

typedef struct {
    unsigned rsdp, root, entry, spcr, pci, bar, probe, limit;
} DiscoveryRejections;
static DiscoveryRejections rejected;

static void add_candidate(uint64_t address, uint8_t source)
{
    if (!hobbyos_serial_base_valid(address)) {
        ++rejected.bar;
        return;
    }
    unsigned slot = address / 8;
    if (!sources[slot]) candidates[candidate_count++] = (uint16_t)address;
    sources[slot] |= source;
}

/* Neither the XSDT payload at offset 36 nor a PCI config byte buffer
 * guarantees alignment for the corresponding native integer. */
static uint64_t load_le(const uint8_t *p, unsigned width)
{
    uint64_t value = 0;
    for (unsigned i = 0; i < width; ++i) value |= (uint64_t)p[i] << (8 * i);
    return value;
}

/* The EFI map snapshot may contain adjacent descriptors in any order.
 * Check the prefix before reading its length, then cover the entire body. */
static int covered(MemoryMap *map, uint64_t start, uint64_t bytes)
{
    const uint64_t limit = UINT64_C(1) << 47;
    if (!map || !map->Base || map->DescriptorSize < sizeof(EfiMemoryDescriptor) ||
        map->DescriptorSize > 256 || map->DescriptorSize % 8 ||
        map->Size % map->DescriptorSize || !bytes || start < EFI_PAGE_SIZE ||
        start >= limit || bytes > limit - start) return 0;
    uint64_t count = mmap_get_entry_count(map);
    if (count > HOBBYOS_EFI_DESCRIPTORS) return 0;

    uint64_t end = start + bytes;
    while (start < end) {
        uint64_t next = start;
        for (uint64_t i = 0; i < count; ++i) {
            const EfiMemoryDescriptor *d = mmap_get_descriptor(map, i);
            if (d->Type != EFI_RESERVED_MEMORY_TYPE && !mmap_is_ram(d->Type)) continue;
            uint64_t first = d->PhysicalStart;
            if (first > start || (first & EFI_PAGE_MASK) ||
                d->NumberOfPages > (UINT64_MAX - first) / EFI_PAGE_SIZE) continue;
            uint64_t last = first + d->NumberOfPages * EFI_PAGE_SIZE;
            if (last > start) {
                next = last;
                break;
            }
        }
        if (next == start) return 0;
        start = next;
    }
    return 1;
}

static const AcpiSdtHeader *acpi_root(MemoryMap *map, uint64_t addr, unsigned width)
{
    const AcpiSdtHeader *root = (const AcpiSdtHeader *)(uintptr_t)addr;
    if (!covered(map, addr, sizeof(*root)) ||
        memcmp(root->Signature, width == 8 ? "XSDT" : "RSDT", 4) ||
        root->Length < sizeof(*root) ||
        root->Length > sizeof(*root) + width * ACPI_ROOT_ENTRY_LIMIT ||
        (root->Length - sizeof(*root)) % width ||
        !covered(map, addr, root->Length) || acpi_checksum8(root, root->Length)) {
        ++rejected.root;
        return NULL;
    }
    return root;
}

static void inspect_spcr(MemoryMap *map, uint64_t addr)
{
    const AcpiSdtHeader *header = (const AcpiSdtHeader *)(uintptr_t)addr;
    if (!covered(map, addr, sizeof(*header))) {
        ++rejected.entry;
        return;
    }
    if (memcmp(header->Signature, "SPCR", 4)) return;
    const AcpiSpcr *spcr = (const AcpiSpcr *)header;
    if (header->Length < sizeof(*spcr) || header->Length > EFI_PAGE_SIZE ||
        !covered(map, addr, header->Length) || acpi_checksum8(header, header->Length)) {
        ++rejected.spcr;
        return;
    }

    const AcpiGas *gas = &spcr->BaseAddress;
    if ((spcr->InterfaceType != 0 && spcr->InterfaceType != 1 && spcr->InterfaceType != 0x12) ||
        gas->AddressSpace != 1 || gas->BitWidth != 8 || gas->BitOffset != 0 ||
        gas->AccessSize > 1 || !hobbyos_serial_base_valid(gas->Address)) {
        ++rejected.spcr;
        return;
    }
    add_candidate(gas->Address, HOBBYOS_SERIAL_SOURCE_SPCR);
}

static void discover_spcr(const BootInfo *boot)
{
    MemoryMap *map = boot->memory_map;
    const AcpiRsdp *rsdp = boot->rsdp;
    uint64_t addr = (uintptr_t)rsdp;
    if (!covered(map, addr, 20) || memcmp(rsdp->Signature, "RSD PTR ", 8) ||
        acpi_checksum8(rsdp, 20)) {
        ++rejected.rsdp;
        return;
    }

    const AcpiSdtHeader *root = NULL;
    unsigned width = 8;
    if (rsdp->Revision >= 2) {
        if (!covered(map, addr, sizeof(*rsdp)) || rsdp->Length < sizeof(*rsdp) ||
            rsdp->Length > EFI_PAGE_SIZE || !covered(map, addr, rsdp->Length) ||
            acpi_checksum8(rsdp, rsdp->Length)) {
            ++rejected.rsdp;
            return;
        }
        if (rsdp->XsdtAddress) root = acpi_root(map, rsdp->XsdtAddress, width);
    }
    if (!root) {
        width = 4;
        root = acpi_root(map, rsdp->RsdtAddress, width);
    }
    if (!root) return;

    const uint8_t *entries = (const uint8_t *)root + sizeof(*root);
    unsigned count = (root->Length - sizeof(*root)) / width;
    for (unsigned i = 0; i < count; ++i)
        inspect_spcr(map, load_le(entries + i * width, width));
}

static int pci_enable_io_space(EFI_PCI_IO_PROTOCOL *pci)
{
    UINT16 command;
    if (uefi_call_wrapper(pci->Pci.Read, 5, pci, EfiPciIoWidthUint16, 4, 1, &command)
        != EFI_SUCCESS) return 0;
    if (command & 1u) return 1;

    UINT16 enabled = command | 1u;
    UINT16 readback;
    return pci->Pci.Write &&
           uefi_call_wrapper(pci->Pci.Write, 5, pci, EfiPciIoWidthUint16, 4, 1, &enabled)
               == EFI_SUCCESS &&
           uefi_call_wrapper(pci->Pci.Read, 5, pci, EfiPciIoWidthUint16, 4, 1, &readback)
               == EFI_SUCCESS &&
           readback == (UINT16)(command | 1u);
}

static void inspect_pci(EFI_HANDLE handle)
{
    EFI_PCI_IO_PROTOCOL *pci = NULL;
    UINT8 cfg[64];
    if (uefi_call_wrapper(BS->HandleProtocol, 3, handle, &gEfiPciIoProtocolGuid,
                          (void **)&pci) != EFI_SUCCESS || !pci || !pci->Pci.Read ||
        uefi_call_wrapper(pci->Pci.Read, 5, pci, EfiPciIoWidthUint8, 0, sizeof(cfg), cfg)
            != EFI_SUCCESS) {
        ++rejected.pci;
        return;
    }
    if (cfg[0x0b] != 7 || (cfg[0x0a] != 0 && cfg[0x0a] != 2) ||
        (cfg[0x0e] & 0x7f) != 0) return;

    int enabled = 0;
    for (unsigned i = 0; i < 6; ++i) {
        uint32_t bar = (uint32_t)load_le(cfg + 0x10 + i * 4, 4);
        if (!(bar & 1u)) {
            if ((bar & 6u) == 4u) ++i; /* Skip the high half of a 64-bit MMIO BAR. */
            continue;
        }
        uint64_t base = bar & ~3u;
        if ((bar & 2u) || !hobbyos_serial_base_valid(base)) {
            ++rejected.bar;
            continue;
        }
        if (!enabled && !pci_enable_io_space(pci)) {
            ++rejected.pci;
            return;
        }
        enabled = 1;
        add_candidate(base, HOBBYOS_SERIAL_SOURCE_PCI);
#if HOBBYOS_SERIAL_SCAN_KNUP_OFFSETS
        add_candidate(base + 0xc0, HOBBYOS_SERIAL_SOURCE_PCI);
        add_candidate(base + 0xc8, HOBBYOS_SERIAL_SOURCE_PCI);
#endif
    }
}

static void discover_pci(void)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    if (uefi_call_wrapper(BS->LocateHandleBuffer, 5, ByProtocol, &gEfiPciIoProtocolGuid,
                          NULL, &count, &handles) != EFI_SUCCESS) {
        ++rejected.pci;
        return;
    }
    if (!handles) {
        if (count) ++rejected.pci;
        return;
    }
    if (count > PCI_HANDLE_LIMIT) {
        count = PCI_HANDLE_LIMIT;
        ++rejected.limit;
    }
    for (UINTN i = 0; i < count; ++i) inspect_pci(handles[i]);
    if (uefi_call_wrapper(BS->FreePool, 1, handles) != EFI_SUCCESS) ++rejected.pci;
}

static int uart_probe(uint16_t base)
{
    if (inb_u8(base + UART_LSR) == 0xff) return 0;
    uint8_t old = inb_u8(base + UART_LCR);
    uint8_t test = old ^ 3u;
    outb_u8(base + UART_LCR, test);
    uint8_t actual = inb_u8(base + UART_LCR);
    outb_u8(base + UART_LCR, old);
    return actual == test && inb_u8(base + UART_LCR) == old;
}

static int uart_init_115200_8n1(uint16_t base)
{
    outb_u8(base + UART_LCR, 0x03);
    outb_u8(base + UART_IER_DLM, 0x00);
    outb_u8(base + UART_LCR, 0x80);
    if (inb_u8(base + UART_LCR) != 0x80) return 0;
    outb_u8(base + UART_RBR_THR_DLL, 0x01);
    outb_u8(base + UART_IER_DLM, 0x00);
    outb_u8(base + UART_LCR, 0x03);
    if (inb_u8(base + UART_LCR) != 0x03) return 0;
    outb_u8(base + UART_IIR_FCR, 0xC7);
    outb_u8(base + UART_MCR, 0x03);
    io_wait();
    return 1;
}

void serial_discover_ports(BootInfo *boot)
{
    if (!boot) return;
    boot->serial.count = 0;
    rejected = (DiscoveryRejections){0};
    while (candidate_count) sources[candidates[--candidate_count] / 8] = 0;
    for (unsigned i = 0; i < HOBBYOS_MAX_SERIAL_PORTS; ++i) stalled[i] = 0;

    discover_spcr(boot);
    discover_pci();
    const uint16_t legacy[] = {0x3f8, 0x2f8, 0x3e8, 0x2e8};
    for (unsigned i = 0; i < sizeof(legacy) / sizeof(*legacy); ++i)
        add_candidate(legacy[i], HOBBYOS_SERIAL_SOURCE_LEGACY);
#if HOBBYOS_SERIAL_INCLUDE_KNUP_FALLBACK
    add_candidate(0x40c0, HOBBYOS_SERIAL_SOURCE_CONFIG);
    add_candidate(0x40c8, HOBBYOS_SERIAL_SOURCE_CONFIG);
#endif

    /* PCI may just have enabled an SPCR or configured port. Only now
     * probe and program each distinct base, once, in discovery order. */
    for (unsigned i = 0; i < candidate_count; ++i) {
        if (boot->serial.count == HOBBYOS_MAX_SERIAL_PORTS) {
            rejected.limit += candidate_count - i;
            break;
        }
        uint16_t base = candidates[i];
        if (!uart_probe(base) || !uart_init_115200_8n1(base)) {
            ++rejected.probe;
            continue;
        }
        boot->serial.ports[boot->serial.count++] = (HobbyOSSerialPort){
            .io_base = base, .kind = HOBBYOS_SERIAL_KIND_16550_IO,
            .sources = sources[base / 8]
        };
    }
}

/* Starting at the banner, a single THRE timeout silences this port for
 * the rest of EFI. Neither a newline nor another log fragment retries it. */
static int uart_send(unsigned index, uint16_t base, char c)
{
    if (stalled[index]) return 0;
    for (unsigned spin = 0; spin < UART_TX_POLL_LIMIT; ++spin) {
        uint8_t lsr = inb_u8(base + UART_LSR);
        if (lsr == 0xff) break;
        if (lsr & UART_LSR_THRE) {
            outb_u8(base + UART_RBR_THR_DLL, (uint8_t)c);
            return 1;
        }
    }
    stalled[index] = 1;
    return 0;
}

static unsigned port_count(const BootInfo *boot)
{
    return boot && boot->serial.count <= HOBBYOS_MAX_SERIAL_PORTS ? boot->serial.count : 0;
}

void serial_write_all(const BootInfo *boot, const char *msg)
{
    if (!msg) return;
    for (unsigned i = 0; i < port_count(boot); ++i) {
        uint16_t base = boot->serial.ports[i].io_base;
        for (const char *s = msg; *s; ++s) {
            if (*s == '\n' && !uart_send(i, base, '\r')) break;
            if (!uart_send(i, base, *s)) break;
        }
    }
}

static void write_hex(const BootInfo *boot, uint64_t value, unsigned width)
{
    char text[17];
    text[width] = 0;
    while (width) {
        text[--width] = "0123456789ABCDEF"[value & 15u];
        value >>= 4;
    }
    serial_write_all(boot, text);
}

void serial_write_hex64_all(const BootInfo *boot, uint64_t value)
{
    write_hex(boot, value, 16);
}

void serial_broadcast_boot_banner(const BootInfo *boot)
{
    for (unsigned i = 0; i < port_count(boot); ++i) {
        const HobbyOSSerialPort *port = &boot->serial.ports[i];
        /* A legacy list with no provenance was never programmed. */
        if (!port->sources && !uart_init_115200_8n1(port->io_base)) stalled[i] = 1;
    }
    serial_write_all(boot, "\nHobbyOS Started (UEFI Bootloader)\n");
}

static void write_count(const BootInfo *boot, const char *label, unsigned value)
{
    char text[11];
    char *p = text + sizeof(text);
    *--p = 0;
    do {
        *--p = '0' + value % 10;
        value /= 10;
    } while (value);
    serial_write_all(boot, label);
    serial_write_all(boot, p);
}

void serial_report_discovery(const BootInfo *boot)
{
    if (!boot) return;
    unsigned count = port_count(boot);
    unsigned total = rejected.rsdp + rejected.root + rejected.entry + rejected.spcr +
                     rejected.pci + rejected.bar + rejected.probe + rejected.limit;
    if (!count) {
        Print(L"[SERIAL][UEFI] ports=0 rejected=%u rsdp=%u root=%u entry=%u spcr=%u pci=%u bar=%u probe=%u limit=%u\r\n",
              total, rejected.rsdp, rejected.root, rejected.entry, rejected.spcr,
              rejected.pci, rejected.bar, rejected.probe, rejected.limit);
        return;
    }
    write_count(boot, "[SERIAL][UEFI] ports=", count);
    write_count(boot, " rejected=", total);
    write_count(boot, " rsdp=", rejected.rsdp);
    write_count(boot, " root=", rejected.root);
    write_count(boot, " entry=", rejected.entry);
    write_count(boot, " spcr=", rejected.spcr);
    write_count(boot, " pci=", rejected.pci);
    write_count(boot, " bar=", rejected.bar);
    write_count(boot, " probe=", rejected.probe);
    write_count(boot, " limit=", rejected.limit);
    serial_write_all(boot, "\n");
    for (unsigned i = 0; i < count; ++i) {
        const HobbyOSSerialPort *port = &boot->serial.ports[i];
        write_count(boot, "[SERIAL][UEFI] order=", i);
        serial_write_all(boot, " io=0x");
        write_hex(boot, port->io_base, 4);
        serial_write_all(boot, " sources=0x");
        write_hex(boot, port->sources, 2);
        serial_write_all(boot, stalled[i] ? " tx=stalled\n" : " tx=ready\n");
    }
}
