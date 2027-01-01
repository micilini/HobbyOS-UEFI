/* Exercise load_elf_kernel unchanged. Firmware calls translate physical
 * destinations into a guarded buffer. No image is executed. */
#include <elf.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../bootloader/src/kernel_loader.h"

#define LOW UINT64_C(0x100000)
#define TOP UINT64_C(0x100000000)
#define ALIAS UINT64_C(0xffffffff80000000)
#define GUARD 32
#define PAGE 4096
#define PHNUM 5

static const char *test;
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "HOST_REFUSAL %s line %u: %s\n", test, __LINE__, #expr); \
    exit(97); \
} } while (0)

typedef enum {
    NO_FAULT, SEEK_ERROR, TELL_ERROR, WRONG_POSITION, READ_ERROR, SHORT_READ,
    LONG_READ, POOL_ERROR, PAGES_ERROR, RELOCATED, FREE_POOL_ERROR, FREE_PAGES_ERROR
} Fault;

typedef enum { ACCEPT, PREFLIGHT, NO_MEMORY, ROLLBACK } Expected;

static struct {
    const unsigned char *file;
    UINT64 length, position, base;
    UINTN bytes;
    unsigned char *image;
    void *pool;
    unsigned seeks, tells, reads, pages, clear, released, pool_count, pool_freed;
    unsigned copies, diagnostics, inject;
    Fault fault;
} mock;

static EFI_FILE file;
static unsigned passed[4];
static UINT64 real_base, real_bytes;

UINTN Print(const CHAR16 *format, ...)
{
    CHECK(format);
    ++mock.diagnostics;
    return 0;
}

static EFI_STATUS EFIAPI seek_file(EFI_FILE *self, UINT64 offset)
{
    CHECK(self == &file);
    if (++mock.seeks == mock.inject && mock.fault == SEEK_ERROR)
        return EFI_DEVICE_ERROR;
    CHECK(offset == UINT64_MAX || offset <= mock.length);
    mock.position = offset == UINT64_MAX ? mock.length : offset;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI tell_file(EFI_FILE *self, UINT64 *offset)
{
    CHECK(self == &file && offset);
    if (++mock.tells == mock.inject && mock.fault == TELL_ERROR)
        return EFI_DEVICE_ERROR;
    *offset = mock.position;
    if (mock.tells == mock.inject && mock.fault == WRONG_POSITION)
        ++*offset;
    return EFI_SUCCESS;
}

static unsigned char *translate(void *destination, UINTN bytes)
{
    UINT64 at = (uintptr_t)destination;
    CHECK(mock.image && !mock.released && at >= mock.base);
    CHECK(at - mock.base <= mock.bytes && bytes <= mock.bytes - (at - mock.base));
    return mock.image + GUARD + (at - mock.base);
}

static EFI_STATUS EFIAPI read_file(EFI_FILE *self, UINTN *bytes, VOID *destination)
{
    CHECK(self == &file && bytes && *bytes && destination);
    CHECK(mock.position <= mock.length && *bytes <= mock.length - mock.position);
    if (mock.image) {
        CHECK(mock.clear == 1);
        destination = translate(destination, *bytes);
        ++mock.copies;
    } else {
        CHECK(mock.reads < 2);
        if (mock.reads == 0) CHECK(!mock.pool && *bytes == sizeof(Elf64_Ehdr));
        else CHECK(destination == mock.pool);
    }
    if (++mock.reads == mock.inject) {
        if (mock.fault == READ_ERROR || mock.fault == FREE_PAGES_ERROR)
            return EFI_DEVICE_ERROR;
        if (mock.fault == SHORT_READ) --*bytes;
    }
    memcpy(destination, mock.file + mock.position, *bytes);
    mock.position += *bytes;
    if (mock.reads == mock.inject && mock.fault == LONG_READ) ++*bytes;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI allocate_pool(EFI_MEMORY_TYPE type, UINTN bytes, VOID **out)
{
    CHECK(type == EfiLoaderData && bytes && !mock.pool_count && !mock.pages);
    ++mock.pool_count;
    if (mock.fault == POOL_ERROR) return EFI_OUT_OF_RESOURCES;
    *out = mock.pool = malloc(bytes);
    CHECK(mock.pool);
    memset(mock.pool, 0xa5, bytes);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI release_pool(VOID *p)
{
    CHECK(p == mock.pool && p && !mock.pool_freed);
    ++mock.pool_freed;
    free(p);
    mock.pool = NULL;
    return mock.fault == FREE_POOL_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS EFIAPI allocate_pages(EFI_ALLOCATE_TYPE mode, EFI_MEMORY_TYPE type,
                                       UINTN pages, EFI_PHYSICAL_ADDRESS *address)
{
    CHECK(mode == AllocateAddress && type == EfiLoaderData && address);
    CHECK(!mock.pages && mock.pool && mock.reads == 2);
    CHECK(*address >= LOW && *address < TOP && *address % PAGE == 0);
    CHECK(pages > 0 && pages <= (TOP - *address) / PAGE);
    ++mock.pages;
    if (mock.fault == PAGES_ERROR) return EFI_OUT_OF_RESOURCES;
    if (mock.fault == RELOCATED) *address += PAGE;
    mock.base = *address;
    mock.bytes = pages * PAGE;
    mock.image = malloc(mock.bytes + GUARD * 2);
    CHECK(mock.image);
    memset(mock.image, 0xa5, mock.bytes + GUARD * 2);
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI release_pages(EFI_PHYSICAL_ADDRESS at, UINTN pages)
{
    CHECK(mock.image && at == mock.base && pages == mock.bytes / PAGE && !mock.released);
    ++mock.released;
    return mock.fault == FREE_PAGES_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static VOID EFIAPI clear_pages(VOID *where, UINTN bytes, UINT8 value)
{
    CHECK(!mock.clear && !mock.copies && !value && (uintptr_t)where == mock.base);
    CHECK(mock.bytes == bytes && mock.fault != RELOCATED);
    ++mock.clear;
    memset(translate(where, bytes), value, bytes);
}

static EFI_FILE file = {.SetPosition = seek_file, .GetPosition = tell_file, .Read = read_file};
static EFI_BOOT_SERVICES services = {
    .AllocatePool = allocate_pool, .FreePool = release_pool,
    .AllocatePages = allocate_pages, .FreePages = release_pages, .SetMem = clear_pages
};
EFI_BOOT_SERVICES *BS = &services;

/* Independent byte oracle. The expected memory starts zeroed, including every
 * page outside a payload. Reserve sizes are checked against the source ELF. */
static void check_image(int real)
{
    Elf64_Ehdr header;
    CHECK(mock.length >= sizeof(header));
    memcpy(&header, mock.file, sizeof(header));
    CHECK(header.e_phentsize == sizeof(Elf64_Phdr) && header.e_phoff <= mock.length);
    CHECK(header.e_phnum <= (mock.length - header.e_phoff) / sizeof(Elf64_Phdr));
    unsigned char *expected = calloc(1, mock.bytes);
    CHECK(expected);
    UINT64 start = TOP, end = 0;
    unsigned copies = 0, loads = 0;
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr p;
        memcpy(&p, mock.file + header.e_phoff + i * sizeof(p), sizeof(p));
        if (p.p_type != PT_LOAD || !p.p_memsz) continue;
        ++loads;
        if (p.p_paddr < start) start = p.p_paddr;
        if (p.p_paddr + p.p_memsz > end) end = p.p_paddr + p.p_memsz;
        if (!p.p_filesz) continue;
        CHECK(p.p_offset <= mock.length && p.p_filesz <= mock.length - p.p_offset);
        CHECK(p.p_paddr >= mock.base && p.p_paddr - mock.base <= mock.bytes);
        CHECK(p.p_filesz <= mock.bytes - (p.p_paddr - mock.base));
        memcpy(expected + (p.p_paddr - mock.base), mock.file + p.p_offset, p.p_filesz);
        ++copies;
    }
    CHECK(mock.base == start - start % PAGE);
    CHECK(mock.base + mock.bytes == ((end + PAGE - 1) / PAGE) * PAGE);
    CHECK(copies == mock.copies && mock.reads == copies + 2 && mock.clear == 1);
    CHECK(mock.seeks == mock.reads + 1 && mock.tells == mock.reads * 2 + 1);
    CHECK(!memcmp(expected, mock.image + GUARD, mock.bytes));
    if (real) {
        CHECK(loads == 4 && mock.base == 0x2000000 && header.e_entry == mock.base);
        CHECK(mock.bytes >= 12 * PAGE);
        for (unsigned i = PAGE; i < 12 * PAGE; ++i) CHECK(!mock.image[GUARD+i]);
        real_base = mock.base;
        real_bytes = mock.bytes;
    }
    free(expected);
}

static void run(const char *name, const void *data, size_t length, Expected outcome,
                Fault fault, unsigned inject, int real)
{
    test = name;
    memset(&mock, 0, sizeof(mock));
    mock.file = data;
    mock.length = length;
    mock.fault = fault;
    mock.inject = inject;
    void *entry = load_elf_kernel(data ? &file : NULL);
    CHECK(!mock.pool && mock.pool_freed + (fault == POOL_ERROR) == mock.pool_count);
    if (outcome == ACCEPT) {
        Elf64_Ehdr header;
        memcpy(&header, data, sizeof(header));
        CHECK(entry && (uintptr_t)entry == header.e_entry);
        CHECK(mock.image && mock.pages == 1 && !mock.released && !mock.diagnostics);
        check_image(real);
    } else {
        CHECK(!entry && mock.diagnostics);
        if (outcome == PREFLIGHT) CHECK(!mock.pages && !mock.image && !mock.clear && !mock.copies);
        if (outcome == NO_MEMORY) CHECK(mock.pages == 1 && !mock.image && !mock.released);
        if (outcome == ROLLBACK) CHECK(mock.pages == 1 && mock.released == 1 && mock.image);
        if (fault == FREE_PAGES_ERROR) CHECK(mock.diagnostics >= 2);
    }
    if (mock.image) {
        for (unsigned i = 0; i < GUARD; ++i)
            CHECK(mock.image[i] == 0xa5 && mock.image[GUARD + mock.bytes + i] == 0xa5);
        free(mock.image);
    }
    ++passed[outcome];
}

typedef struct {
    Elf64_Ehdr header;
    Elf64_Phdr table[PHNUM];
    unsigned char padding[PAGE - sizeof(Elf64_Ehdr) - PHNUM * sizeof(Elf64_Phdr)];
    unsigned char payload[PAGE * 2];
} Fixture;

static Fixture fixture(void)
{
    Fixture f = {0};
    f.header = (Elf64_Ehdr){
        .e_ident = {ELFMAG0, ELFMAG1, ELFMAG2, ELFMAG3, ELFCLASS64, ELFDATA2LSB, EV_CURRENT},
        .e_type = ET_EXEC, .e_machine = EM_X86_64, .e_version = EV_CURRENT,
        .e_entry = LOW + 0x44, .e_phoff = sizeof(Elf64_Ehdr), .e_ehsize = sizeof(Elf64_Ehdr),
        .e_phentsize = sizeof(Elf64_Phdr), .e_phnum = PHNUM
    };
    f.table[0].p_type = PT_NOTE;
    f.table[1] = (Elf64_Phdr){.p_type=PT_LOAD, .p_flags=PF_R|PF_X, .p_offset=0x1040,
        .p_paddr=LOW+0x40, .p_vaddr=LOW+0x40, .p_filesz=8, .p_memsz=120, .p_align=PAGE};
    f.table[2] = (Elf64_Phdr){.p_type=PT_LOAD, .p_flags=PF_R, .p_offset=0x2000,
        .p_paddr=LOW+0x3000, .p_vaddr=ALIAS+LOW+0x3000, .p_filesz=41, .p_memsz=0x1004, .p_align=PAGE};
    f.table[3].p_type = PT_LOAD; /* Empty and interleaved with useful entries. */
    f.table[4] = (Elf64_Phdr){.p_type=PT_LOAD, .p_flags=PF_R|PF_W, .p_offset=sizeof(f),
        .p_paddr=LOW+0x5000, .p_vaddr=ALIAS+LOW+0x5000, .p_memsz=0x20, .p_align=PAGE};
    for (size_t i = 0; i < sizeof(f.payload); ++i)
        f.payload[i] = (unsigned char)(1 + i % 251);
    return f;
}

#define SYNTHETIC(label, outcome) run(label, &f, sizeof(f), outcome, NO_FAULT, 0, 0)
#define REFUSE(label, changes) do { f = fixture(); changes; SYNTHETIC(label, PREFLIGHT); } while (0)

static void cases(void)
{
    Fixture f = fixture();
    SYNTHETIC("gaps-bss-ignored", ACCEPT);
    Elf64_Phdr tmp = f.table[1];
    f.table[1] = f.table[4]; f.table[4] = tmp;
    SYNTHETIC("reordered", ACCEPT);
    f = fixture();
    f.table[1].p_paddr = f.table[1].p_vaddr = f.header.e_entry = LOW;
    f.table[1].p_offset = PAGE;
    SYNTHETIC("floor", ACCEPT);
    f.header.e_phnum = 2;
    f.table[1].p_paddr = f.table[1].p_vaddr = f.header.e_entry = TOP-PAGE;
    f.table[1].p_memsz = PAGE;
    SYNTHETIC("end-at-four-GiB", ACCEPT);
    ++f.table[1].p_memsz;
    SYNTHETIC("beyond-four-GiB", PREFLIGHT);
    f = fixture();
    f.header.e_entry = LOW+0x47;
    f.table[2].p_paddr = f.table[2].p_vaddr = LOW+0xb8;
    f.table[2].p_align = 1;
    SYNTHETIC("adjacent-same-page-last-file-byte", ACCEPT);
    --f.table[2].p_paddr; --f.table[2].p_vaddr;
    SYNTHETIC("one-byte-overlap", PREFLIGHT);

    run("null", NULL, 0, PREFLIGHT, NO_FAULT, 0, 0);
    run("small-file", &f, sizeof(f.header)-1, PREFLIGHT, NO_FAULT, 0, 0);
    run("truncated-table", &f, sizeof(f.header)+sizeof(f.table)-1, PREFLIGHT, NO_FAULT, 0, 0);
    REFUSE("magic", f.header.e_ident[0] = 0);
    REFUSE("class", f.header.e_ident[EI_CLASS] = ELFCLASS32);
    REFUSE("encoding", f.header.e_ident[EI_DATA] = ELFDATA2MSB);
    REFUSE("ident-version", f.header.e_ident[EI_VERSION] = EV_NONE);
    REFUSE("version", f.header.e_version = EV_NONE);
    REFUSE("machine", f.header.e_machine = EM_386);
    REFUSE("type", f.header.e_type = ET_DYN);
    REFUSE("header-size", --f.header.e_ehsize);
    REFUSE("phdr-size", --f.header.e_phentsize);
    REFUSE("phdr-count-zero", f.header.e_phnum = 0);
    REFUSE("phdr-count-extended", f.header.e_phnum = PN_XNUM);
    REFUSE("phdr-before-header-end", f.header.e_phoff = 63);
    REFUSE("phdr-offset-overflow", f.header.e_phoff = UINT64_MAX-8);
    REFUSE("no-load", f.header.e_phnum = 1);
    REFUSE("low-region", f.table[2].p_paddr = f.table[2].p_vaddr = 0x10000);
    REFUSE("below-floor", f.table[2].p_paddr = f.table[2].p_vaddr = LOW-1; f.table[2].p_align = 1);
    REFUSE("at-limit", f.table[2].p_paddr = f.table[2].p_vaddr = TOP);
    REFUSE("paddr-overflow", f.table[2].p_paddr = f.table[2].p_vaddr = UINT64_MAX-3);
    REFUSE("memsz-overflow", f.table[4].p_memsz = UINT64_MAX);
    REFUSE("filesz-larger-than-memory", f.table[1].p_filesz = 121);
    REFUSE("file-without-memory", f.table[3].p_filesz = 1);
    REFUSE("offset-overflow", f.table[2].p_offset = UINT64_MAX-1);
    REFUSE("past-file", f.table[2].p_offset = sizeof(f));
    REFUSE("file-tail", f.table[2].p_offset = sizeof(f)-40; f.table[2].p_align = 0);
    REFUSE("wrong-alias", f.table[2].p_vaddr += PAGE);
    REFUSE("high-alias-outside-PD0", f.table[4].p_paddr = 0x40000000; f.table[4].p_vaddr = ALIAS+0x40000000);
    REFUSE("alignment-not-power-of-two", f.table[2].p_align = 6);
    REFUSE("bad-congruence", ++f.table[2].p_offset);
    REFUSE("entry-before-start", f.header.e_entry = LOW+0x3f);
    REFUSE("entry-in-bss-tail", f.header.e_entry = LOW+0x48);
    REFUSE("entry-in-gap", f.header.e_entry = LOW+PAGE);
    REFUSE("entry-not-executable", f.table[1].p_flags = PF_R);
    REFUSE("entry-not-identity", f.table[1].p_vaddr += ALIAS);
    REFUSE("entry-high-alias", f.table[1].p_vaddr += ALIAS; f.header.e_entry += ALIAS);
    REFUSE("entry-in-empty-segment", f.table[1].p_filesz = 0);
    REFUSE("last-load-overlap", f.table[4].p_paddr -= PAGE; f.table[4].p_vaddr -= PAGE);

    f = fixture();
    run("pool", &f, sizeof(f), PREFLIGHT, POOL_ERROR, 0, 0);
    run("pages", &f, sizeof(f), NO_MEMORY, PAGES_ERROR, 0, 0);
    run("wrong-allocation", &f, sizeof(f), ROLLBACK, RELOCATED, 0, 0);
    run("pool-release", &f, sizeof(f), ROLLBACK, FREE_POOL_ERROR, 0, 0);
    run("page-release", &f, sizeof(f), ROLLBACK, FREE_PAGES_ERROR, 4, 0);
    for (unsigned i = 1; i <= 5; ++i)
        run("seek", &f, sizeof(f), i <= 3 ? PREFLIGHT : ROLLBACK, SEEK_ERROR, i, 0);
    for (unsigned i = 1; i <= 9; ++i) {
        run("tell", &f, sizeof(f), i <= 5 ? PREFLIGHT : ROLLBACK, TELL_ERROR, i, 0);
        if (i != 1) run("cursor", &f, sizeof(f), i <= 5 ? PREFLIGHT : ROLLBACK, WRONG_POSITION, i, 0);
    }
    for (unsigned i = 1; i <= 4; ++i) {
        Expected outcome = i <= 2 ? PREFLIGHT : ROLLBACK;
        run("read", &f, sizeof(f), outcome, READ_ERROR, i, 0);
        run("short-read", &f, sizeof(f), outcome, SHORT_READ, i, 0);
        run("long-read", &f, sizeof(f), outcome, LONG_READ, i, 0);
    }
}

int main(int argc, char **argv)
{
    cases();
    if (argc == 2) {
        test = "kernel.elf";
        FILE *input = fopen(argv[1], "rb");
        CHECK(input && !fseek(input, 0, SEEK_END));
        long length = ftell(input);
        CHECK(length >= (long)sizeof(Elf64_Ehdr) && !fseek(input, 0, SEEK_SET));
        unsigned char *data = malloc((size_t)length);
        CHECK(data && fread(data, 1, (size_t)length, input) == (size_t)length);
        CHECK(!fclose(input));
        run("kernel.elf", data, (size_t)length, ACCEPT, NO_FAULT, 0, 1);
        free(data);
    }
    printf("{\"accepted\":%u,\"preflight_refusals\":%u,\"allocation_refusals\":%u,"
           "\"rollbacks\":%u,\"kernel_base\":%" PRIu64 ",\"kernel_bytes\":%" PRIu64 "}\n",
           passed[ACCEPT], passed[PREFLIGHT], passed[NO_MEMORY], passed[ROLLBACK],
           real_base, real_bytes);
    return 0;
}
