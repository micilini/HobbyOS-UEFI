/* Exercise the actual EFI discovery code. The only replacements in its
 * translation unit are IN and OUT. All firmware services are local mocks. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

static void host_out(uint16_t, uint8_t);
static uint8_t host_in(uint16_t);
#include BOOT_SERIAL_ACTUAL_SOURCE

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "HOST_REFUSAL %s %d %s\n", current, __LINE__, #expr); exit(97); \
} } while (0)
#define PAGE 4096u
#define SPCR_IO 0x6000u
#define CONFIG HOBBYOS_SERIAL_INCLUDE_KNUP_FALLBACK
#define OFFSETS HOBBYOS_SERIAL_SCAN_KNUP_OFFSETS

static const char *current;
static unsigned cases, prints, frees, protocols;
static BootInfo info;
static MemoryMap map;
static struct { EfiMemoryDescriptor entry; uint8_t padding[16]; } pages[6];
static uint8_t tables[6 * PAGE] __attribute__((aligned(PAGE)));
static uint8_t *rsdp, *xsdt, *rsdt, *spcr;
static unsigned seen[8192];
static const char banner[] = "\r\nHobbyOS Started (UEFI Bootloader)\r\n";

typedef struct {
    uint16_t base;
    uint8_t lcr, ier, dll, dlm, mcr;
    unsigned writes, resets, latch, blocked, disconnected, wrong_probe, wrong_mode;
    unsigned length;
    char output[4096];
} Uart;

static Uart uarts[40];
static unsigned uart_count;

typedef struct {
    EFI_PCI_IO_PROTOCOL io;
    uint8_t config[64];
    uint16_t command;
    unsigned reads, writes;
    enum { OK, NO_PROTOCOL, NO_CONFIG, NO_COMMAND, NO_WRITE, NO_READBACK, WRONG_BITS } fault;
} Pci;
static Pci functions[8];
static EFI_HANDLE handles[8];
static unsigned function_count;
static int locate_error;
static Uart *late;
EFI_GUID gEfiPciIoProtocolGuid;

static void put(uint8_t *p, unsigned bytes, uint64_t v)
{
    for (unsigned i = 0; i < bytes; ++i) p[i] = v >> (i * 8);
}

static void fix_checksum(uint8_t *table, unsigned size, unsigned field)
{
    table[field] = 0;
    uint8_t sum = 0;
    for (unsigned i = 0; i < size; ++i) sum += table[i];
    table[field] = 0u - sum;
}

static void fix_rsdp(void)
{
    fix_checksum(rsdp, 20, 8);
    fix_checksum(rsdp, 36, 32);
}

static void sdt(uint8_t *table, unsigned length)
{
    put(table + 4, 4, length);
    fix_checksum(table, length, 9);
}

static void firmware(void)
{
    memset(tables, 0, sizeof(tables));
    rsdp = tables;
    xsdt = tables + PAGE;
    rsdt = tables + PAGE * 2;
    spcr = tables + PAGE * 3;
    CHECK((uintptr_t)spcr <= UINT32_MAX);
    for (unsigned i = 0; i < 6; ++i) {
        pages[i].entry = (EfiMemoryDescriptor){ .Type = EFI_ACPI_RECLAIM_MEMORY,
            .PhysicalStart = (uintptr_t)tables + (5 - i) * PAGE, .NumberOfPages = 1 };
    }
    map = (MemoryMap){ .Base = &pages[0].entry, .Size = sizeof(pages),
                       .DescriptorSize = sizeof(pages[0]) };
    info = (BootInfo){ .rsdp = rsdp, .memory_map = &map };
    memcpy(rsdp, "RSD PTR ", 8);
    rsdp[15] = 2;
    put(rsdp + 20, 4, 36);
    put(rsdp + 24, 8, (uintptr_t)xsdt);
    fix_rsdp();
    memcpy(xsdt, "XSDT", 4);
    put(xsdt + 36, 8, (uintptr_t)spcr);
    sdt(xsdt, 44);
    memcpy(rsdt, "RSDT", 4);
    put(rsdt + 36, 4, (uintptr_t)spcr);
    sdt(rsdt, 40);
    memcpy(spcr, "SPCR", 4);
    spcr[8] = 2;
    spcr[40] = 1;
    spcr[41] = 8;
    spcr[43] = 1;
    put(spcr + 44, 8, SPCR_IO);
    sdt(spcr, 80);
}

static EFI_STATUS EFIAPI cfg_read(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH width,
                                  UINT32 offset, UINTN count, void *buffer)
{
    Pci *f = (Pci *)p;
    if (offset == 0) {
        CHECK(width == EfiPciIoWidthUint8 && count <= sizeof(f->config));
        if (f->fault == NO_CONFIG) return EFI_DEVICE_ERROR;
        memcpy(buffer, f->config, count);
    } else {
        CHECK(width == EfiPciIoWidthUint16 && offset == 4 && count == 1);
        if (f->fault == NO_COMMAND || (++f->reads > 1 && f->fault == NO_READBACK))
            return EFI_DEVICE_ERROR;
        *(UINT16 *)buffer = f->command;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI cfg_write(EFI_PCI_IO_PROTOCOL *p, EFI_PCI_IO_PROTOCOL_WIDTH width,
                                   UINT32 offset, UINTN count, void *buffer)
{
    Pci *f = (Pci *)p;
    CHECK(width == EfiPciIoWidthUint16 && offset == 4 && count == 1);
    CHECK(!f->writes++ && !(f->command & 1) && *(UINT16 *)buffer == (f->command | 1u));
    if (f->fault == NO_WRITE) return EFI_DEVICE_ERROR;
    f->command = *(UINT16 *)buffer;
    if (f->fault == WRONG_BITS) f->command ^= 2u;
    if (late) {
        CHECK(!seen[late->base / 8]);
        late->disconnected = 0;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI locate(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                                UINTN *count, EFI_HANDLE **list)
{
    CHECK(type == ByProtocol && guid == &gEfiPciIoProtocolGuid && !key);
    if (locate_error) return EFI_NOT_FOUND;
    *count = function_count;
    *list = handles;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI protocol(EFI_HANDLE h, EFI_GUID *guid, void **interface)
{
    CHECK(guid == &gEfiPciIoProtocolGuid && !frees);
    ++protocols;
    Pci *f = h;
    if (f->fault == NO_PROTOCOL) return EFI_UNSUPPORTED;
    *interface = &f->io;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI release(void *buffer)
{
    CHECK(buffer == handles && !frees && protocols == function_count);
    ++frees;
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES services = {
    .LocateHandleBuffer = locate, .HandleProtocol = protocol, .FreePool = release
};
EFI_BOOT_SERVICES *BS = &services;

UINTN Print(const CHAR16 *format, ...)
{
    CHECK(!info.serial.count && !prints++);
    const CHAR16 prefix[] = L"[SERIAL][UEFI] ports=0 rejected=";
    CHECK(!memcmp(format, prefix, sizeof(prefix) - sizeof(CHAR16)));
    va_list args;
    va_start(args, format);
    unsigned sum = va_arg(args, unsigned);
    unsigned parts = 0;
    for (unsigned i = 0; i < 8; ++i) parts += va_arg(args, unsigned);
    va_end(args);
    CHECK(sum == parts && sum);
    return 1;
}

static Pci *device(uint32_t bar)
{
    CHECK(function_count < 8);
    Pci *f = &functions[function_count];
    handles[function_count++] = f;
    f->io.Pci.Read = cfg_read;
    f->io.Pci.Write = cfg_write;
    f->command = 0x402;
    f->config[11] = 7;
    put(f->config + 16, 4, bar);
    return f;
}

static Uart *attach(uint16_t base)
{
    CHECK(uart_count < 40);
    Uart *u = &uarts[uart_count++];
    *u = (Uart){ .base = base, .lcr = 0x83, .ier = 0xaa, .dlm = 0xff };
    return u;
}

static Uart *port(uint16_t addr)
{
    CHECK(addr >= 0x100);
    for (unsigned i = 0; i < uart_count; ++i)
        if ((addr & ~7u) == uarts[i].base) return &uarts[i];
    return NULL;
}

static uint8_t host_in(uint16_t addr)
{
    Uart *u = port(addr);
    unsigned reg = addr & 7u;
    CHECK(reg == 5 || reg == 3); /* no input or RX FIFO consumption */
    if (reg == 5) ++seen[addr / 8];
    if (!u || u->disconnected) return 0xff;
    if (reg == 5) return u->blocked ? 0 : 0x60;
    if (u->wrong_probe && u->writes == 1) return u->lcr ^ 1u;
    if (u->wrong_mode && u->writes == 5) return u->lcr ^ 1u;
    return u->lcr;
}

static void host_out(uint16_t addr, uint8_t val)
{
    if (addr == 0x80) return;
    Uart *u = port(addr);
    CHECK(u && !u->disconnected);
    switch (addr & 7u) {
    case 0:
        if (u->lcr & 0x80) {
            ++u->latch;
            u->dll = val;
        } else {
            CHECK(!u->blocked && u->length + 1 < sizeof(u->output));
            u->output[u->length++] = (char)val;
            u->output[u->length] = 0;
        }
        break;
    case 1:
        if (u->lcr & 0x80) u->dlm = val;
        else u->ier = val;
        break;
    case 2:
        CHECK(val == 0xc7 && !u->length);
        ++u->resets;
        break;
    case 3:
        ++u->writes;
        u->lcr = val;
        break;
    case 4:
        u->mcr = val;
        break;
    default:
        CHECK(0);
    }
}

static void begin(const char *name)
{
    current = name;
    ++cases;
    prints = frees = protocols = function_count = uart_count = 0;
    late = NULL;
    locate_error = 0;
    memset(seen, 0, sizeof(seen));
    memset(functions, 0, sizeof(functions));
    firmware();
}

static void discover(unsigned expected)
{
    serial_discover_ports(&info);
    CHECK(frees == !locate_error && info.serial.count == expected);
    for (unsigned i = 0; i < 8192; ++i) CHECK(seen[i] <= 1);
}

static void accepted(unsigned order, const Uart *u, unsigned mask)
{
    CHECK(order < info.serial.count);
    const HobbyOSSerialPort *p = &info.serial.ports[order];
    CHECK(p->kind == HOBBYOS_SERIAL_KIND_16550_IO && p->sources == mask &&
          p->io_base == u->base && !p->reserved2);
    CHECK(u->resets == 1 && u->latch == 1 && u->writes == 5);
    CHECK(!u->ier && !u->dlm && u->dll == 1 && u->lcr == 3 && u->mcr == 3);
}

static void transmit(void)
{
    serial_broadcast_boot_banner(&info);
    serial_report_discovery(&info);
    serial_write_all(&info, "test=");
    serial_write_hex64_all(&info, UINT64_C(0x1abcdef));
    serial_write_all(&info, "\n");
    CHECK(prints == !info.serial.count);
}

static void verify_text(const Uart *u, const char *lines)
{
    char expected[2048];
    CHECK(!strncmp(u->output, banner, strlen(banner)));
    const char *summary = u->output + strlen(banner);
    CHECK(!strncmp(summary, "[SERIAL][UEFI] ports=", 21));
    const char *rows = strstr(summary, "\r\n");
    CHECK(rows && strstr(summary, " rejected=") && strstr(summary, " probe="));
    snprintf(expected, sizeof(expected), "%stest=0000000001ABCDEF\r\n", lines);
    CHECK(!strcmp(rows + 2, expected));
    CHECK(u->resets == 1 && u->latch == 1);
}

static void discovery_cases(void)
{
    begin("spcr-only");
    Uart *a = attach(SPCR_IO);
    discover(1);
    accepted(0, a, 1);
    transmit();
    verify_text(a, "[SERIAL][UEFI] order=0 io=0x6000 sources=0x01 tx=ready\r\n");
    CHECK(strstr(a->output, CONFIG ?
        "ports=1 rejected=6 rsdp=0 root=0 entry=0 spcr=0 pci=0 bar=0 probe=6 limit=0\r\n" :
        "ports=1 rejected=4 rsdp=0 root=0 entry=0 spcr=0 pci=0 bar=0 probe=4 limit=0\r\n"));

    begin("spcr-pci-late");
    a = late = attach(SPCR_IO);
    a->disconnected = 1;
    Pci *f = device(SPCR_IO + 1);
    discover(1);
    CHECK(f->writes == 1 && f->reads == 2 && f->command == 0x403);
    accepted(0, a, 3);
    transmit();
    verify_text(a, "[SERIAL][UEFI] order=0 io=0x6000 sources=0x03 tx=ready\r\n");

    begin("duplicates");
    put(xsdt + 44, 8, (uintptr_t)spcr);
    sdt(xsdt, 52);
    a = attach(SPCR_IO);
    Uart *b = attach(0x4100), *c = attach(0x3f8);
    f = device(0x4101);
    f->command |= 1;
    f->config[10] = 2;
    f->config[14] = 0x80;
    put(f->config + 20, 4, SPCR_IO + 1);
    put(f->config + 24, 4, 0x4101);
    device(SPCR_IO + 1);
    discover(3);
    CHECK(f->reads == 1 && !f->writes);
    accepted(0, a, 3);
    accepted(1, b, 2);
    accepted(2, c, 4);
    transmit();
    verify_text(a, "[SERIAL][UEFI] order=0 io=0x6000 sources=0x03 tx=ready\r\n"
                   "[SERIAL][UEFI] order=1 io=0x4100 sources=0x02 tx=ready\r\n"
                   "[SERIAL][UEFI] order=2 io=0x03F8 sources=0x04 tx=ready\r\n");
    CHECK(!strcmp(a->output, b->output) && !strcmp(a->output, c->output));

    begin("legacy-merged");
    put(spcr + 44, 8, 0x2f8);
    sdt(spcr, 80);
    device(0x2f9);
    a = attach(0x2f8);
    b = attach(0x3f8);
    c = attach(0x3e8);
    Uart *d = attach(0x2e8);
    discover(4);
    accepted(0, a, 7);
    accepted(1, b, 4);
    accepted(2, c, 4);
    accepted(3, d, 4);

    begin("configuration");
    info.rsdp = NULL;
    locate_error = 1;
    a = attach(0x40c0);
    b = attach(0x40c8);
    discover(CONFIG ? 2 : 0);
    transmit();
    if (CONFIG) {
        accepted(0, a, 8);
        accepted(1, b, 8);
        verify_text(a, "[SERIAL][UEFI] order=0 io=0x40C0 sources=0x08 tx=ready\r\n"
                       "[SERIAL][UEFI] order=1 io=0x40C8 sources=0x08 tx=ready\r\n");
        CHECK(!strcmp(a->output, b->output));
    } else CHECK(!a->writes && !b->writes);

    begin("optional-offsets");
    device(0x4001);
    device(0x40c1);
    a = attach(0x40c0);
    b = attach(0x40c8);
    discover((CONFIG || OFFSETS) ? 2 : 1);
    accepted(0, a, 2 | (CONFIG ? 8 : 0));
    if (CONFIG || OFFSETS) accepted(1, b, (OFFSETS ? 2 : 0) | (CONFIG ? 8 : 0));

    begin("no-port");
    discover(0);
    transmit();
    CHECK(!seen[0] && seen[0x3f8 / 8] == 1 && seen[0x40c0 / 8] == CONFIG);
    serial_discover_ports(NULL);
    serial_broadcast_boot_banner(NULL);
    serial_report_discovery(NULL);
    serial_write_all(NULL, NULL);

    begin("stalled-banner");
    a = attach(SPCR_IO);
    b = attach(0x3f8);
    a->blocked = 1;
    discover(2);
    transmit();
    CHECK(seen[SPCR_IO / 8] == 2000001 && !a->length);
    verify_text(b, "[SERIAL][UEFI] order=0 io=0x6000 sources=0x01 tx=stalled\r\n"
                   "[SERIAL][UEFI] order=1 io=0x03F8 sources=0x04 tx=ready\r\n");

    begin("stalled-later");
    a = attach(SPCR_IO);
    b = attach(0x3f8);
    discover(2);
    transmit();
    unsigned before = seen[SPCR_IO / 8], size = a->length;
    a->blocked = 1;
    serial_write_all(&info, "\nX");
    serial_write_hex64_all(&info, 123);
    CHECK(seen[SPCR_IO / 8] - before == 2000000 && a->length == size);
    CHECK(!strcmp(b->output + size, "\r\nX000000000000007B"));

    begin("lcr-probe");
    a = attach(SPCR_IO);
    a->wrong_probe = 1;
    discover(0);
    CHECK(a->lcr == 0x83 && !a->resets);

    begin("lcr-mode");
    a = attach(SPCR_IO);
    a->wrong_mode = 1;
    discover(0);
    CHECK(!a->resets);

    begin("disconnected-after-probe");
    a = attach(SPCR_IO);
    discover(1);
    a->disconnected = 1;
    transmit();
    CHECK(!a->length && seen[SPCR_IO / 8] == 2);

    begin("capacity");
    info.rsdp = NULL;
    for (unsigned i = 0; i < 36; ++i) {
        uint16_t base = 0x1000 + 0x100 * i;
        attach(base);
        if (i % 6 == 0) f = device(base + 1);
        else put(f->config + 16 + 4 * (i % 6), 4, base + 1);
    }
    discover(32);
    for (unsigned i = 0; i < 32; ++i) accepted(i, &uarts[i], 2);
    for (unsigned i = 32; i < 36; ++i) CHECK(!uarts[i].writes && !seen[uarts[i].base / 8]);
}

static void fallback(void)
{
    Uart *com = attach(0x3f8);
    attach(SPCR_IO);
    discover(1);
    accepted(0, com, 4);
    CHECK(!seen[SPCR_IO / 8]);
}

static void acpi_cases(void)
{
    begin("rsdt-v1");
    rsdp[15] = 0;
    put(rsdp + 16, 4, (uintptr_t)rsdt);
    fix_checksum(rsdp, 20, 8);
    spcr[36] = 1;
    spcr[43] = 0;
    sdt(spcr, 80);
    Uart *a = attach(SPCR_IO);
    discover(1);
    accepted(0, a, 1);

    begin("xsdt-fallback");
    put(rsdp + 16, 4, (uintptr_t)rsdt);
    fix_rsdp();
    xsdt[9]++;
    spcr[36] = 0x12;
    sdt(spcr, 88);
    a = attach(SPCR_IO);
    discover(1);
    accepted(0, a, 1);

    begin("cross-page");
    memcpy(spcr + PAGE - 40, spcr, 80);
    put(xsdt + 36, 8, UINT64_MAX);
    put(xsdt + 44, 8, (uintptr_t)spcr + PAGE - 40);
    sdt(xsdt, 52);
    a = attach(SPCR_IO);
    discover(1);
    accepted(0, a, 1);

    begin("rsdp-null"); info.rsdp = NULL; fallback();
    begin("map-null"); info.memory_map = NULL; fallback();
    begin("map-stride"); map.DescriptorSize = 0; fallback();
    begin("map-size"); --map.Size; fallback();
    begin("map-count"); map.Size = 1025 * map.DescriptorSize; fallback();
    begin("rsdp-map"); pages[5].entry.Type = EFI_MEMORY_MAPPED_IO; fallback();
    begin("rsdp-short"); memcpy(rsdp + PAGE - 20, rsdp, 36);
    info.rsdp = rsdp + PAGE - 20;
    pages[4].entry.Type = EFI_MEMORY_MAPPED_IO;
    fallback();
    begin("rsdp-bad-address"); info.rsdp = (void *)UINTPTR_MAX; fallback();
    begin("rsdp-signature"); rsdp[0] = 'x'; fix_rsdp(); fallback();
    begin("rsdp-checksum"); rsdp[8]++; fallback();
    begin("rsdp-extension"); rsdp[32]++; fallback();
    begin("rsdp-small"); put(rsdp + 20, 4, 32); fix_rsdp(); fallback();
    begin("rsdp-large"); put(rsdp + 20, 4, UINT32_MAX); fix_rsdp(); fallback();
    begin("root-map"); pages[4].entry.Type = EFI_MEMORY_MAPPED_IO; fallback();
    begin("root-address"); put(rsdp + 24, 8, UINT64_MAX); fix_rsdp(); fallback();
    begin("root-signature"); xsdt[0] = 'R'; sdt(xsdt, 44); fallback();
    begin("root-checksum"); xsdt[9]++; fallback();
    begin("root-small"); sdt(xsdt, 35); fallback();
    begin("root-large"); put(xsdt + 4, 4, UINT32_MAX); fallback();
    begin("root-stride"); sdt(xsdt, 45); fallback();
    begin("root-body"); memcpy(xsdt + PAGE - 36, xsdt, 44);
    put(rsdp + 24, 8, (uintptr_t)xsdt + PAGE - 36);
    pages[3].entry.Type = EFI_MEMORY_MAPPED_IO;
    fix_rsdp(); fallback();
    begin("spcr-address"); put(xsdt + 36, 8, UINT64_MAX); sdt(xsdt, 44); fallback();
    begin("spcr-map"); pages[2].entry.Type = EFI_MEMORY_MAPPED_IO; fallback();
    begin("spcr-body"); memcpy(spcr + PAGE - 40, spcr, 80);
    put(xsdt + 36, 8, (uintptr_t)spcr + PAGE - 40);
    sdt(xsdt, 44);
    pages[1].entry.Type = EFI_UNUSABLE_MEMORY;
    fallback();
    begin("spcr-small"); sdt(spcr, 79); fallback();
    begin("spcr-large"); put(spcr + 4, 4, UINT32_MAX); fallback();
    begin("spcr-checksum"); spcr[9]++; fallback();
    begin("spcr-interface"); spcr[36] = 3; sdt(spcr, 80); fallback();
    begin("spcr-space"); spcr[40] = 0; sdt(spcr, 80); fallback();
    begin("spcr-width"); spcr[41] = 32; sdt(spcr, 80); fallback();
    begin("spcr-offset"); spcr[42] = 1; sdt(spcr, 80); fallback();
    begin("spcr-access"); spcr[43] = 2; sdt(spcr, 80); fallback();
    begin("spcr-high"); put(spcr + 44, 8, 0x100006000ULL); sdt(spcr, 80); fallback();
    begin("spcr-low"); put(spcr + 44, 8, 0xf8); sdt(spcr, 80); fallback();
    begin("spcr-align"); put(spcr + 44, 8, SPCR_IO + 4); sdt(spcr, 80); fallback();
}

static void pci_cases(void)
{
    begin("bar-high");
    info.rsdp = NULL;
    Pci *f = device(0x16001);
    put(f->config + 20, 4, 0x6003);
    put(f->config + 24, 4, 0x6005);
    put(f->config + 28, 4, 0xf9);
    put(f->config + 32, 4, 0xfffffffd);
    put(f->config + 36, 4, 0xffffffff);
    fallback();
    CHECK(!f->writes && !f->reads);

    begin("mmio-high-dword");
    info.rsdp = NULL;
    f = device(0x10000004);
    put(f->config + 20, 4, 0x6001);
    fallback();
    CHECK(!f->writes);

    begin("wrong-function");
    info.rsdp = NULL;
    device(0x6001)->config[11] = 2;
    device(0x6001)->config[10] = 1;
    device(0x6001)->config[14] = 1;
    fallback();
    for (unsigned i = 0; i < 3; ++i) CHECK(!functions[i].writes);

    begin("bar-upper-bound");
    info.rsdp = NULL;
    device(0xfff9);
    Uart *a = attach(0xfff8);
    discover(1);
    accepted(0, a, 2);

    const char *names[] = {"ok", "protocol", "cfg", "cmd", "write", "readback", "readback-bits"};
    for (unsigned fault = NO_PROTOCOL; fault <= WRONG_BITS; ++fault) {
        begin(names[fault]);
        info.rsdp = NULL;
        device(0x6001)->fault = fault;
        fallback();
    }
}

int main(void)
{
    discovery_cases();
    unsigned discovery = cases;
    acpi_cases();
    unsigned acpi = cases - discovery;
    pci_cases();
    printf("{\"discovery\":%u,\"acpi\":%u,\"pci\":%u,\"config\":%u,\"offsets\":%u}\n",
           discovery, acpi, cases - discovery - acpi, CONFIG, OFFSETS);
    return 0;
}
