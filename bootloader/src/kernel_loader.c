#include "kernel_loader.h"
#include "utils.h"
#include <elf.h>
#include <stdint.h>

/* entry.S maps four GiB by identity. Its high alias uses only boot_pd0. */
#define IMAGE_FLOOR UINT64_C(0x100000)
#define IDENTITY_END UINT64_C(0x100000000)
#define HIGH_ALIAS UINT64_C(0xffffffff80000000)
#define HIGH_PHYSICAL_END UINT64_C(0x40000000)

typedef enum { SEGMENT_IGNORE, SEGMENT_LOAD, SEGMENT_INVALID } SegmentClass;

typedef struct {
    EFI_PHYSICAL_ADDRESS base;
    UINTN pages;
    UINTN count;
} LoadPlan;

static BootFailure failure;

BootFailure elf_failure(void)
{
    return failure;
}

/* UEFI uses the all-ones seek position for the end of a regular file. */
static int file_length(EFI_FILE *file, UINT64 *length)
{
    EFI_STATUS status = uefi_call_wrapper(file->SetPosition, 2, file, UINT64_MAX);
    if (status == EFI_SUCCESS)
        status = uefi_call_wrapper(file->GetPosition, 2, file, length);
    if (status != EFI_SUCCESS) failure = (BootFailure){"storage-length", status};
    return status == EFI_SUCCESS;
}

static int read_exact(EFI_FILE *file, UINT64 offset, UINTN size, void *target)
{
    UINT64 position;
    UINTN actual = size;
    EFI_STATUS status = uefi_call_wrapper(file->SetPosition, 2, file, offset);
    if (status == EFI_SUCCESS &&
        (status = uefi_call_wrapper(file->GetPosition, 2, file, &position)) == EFI_SUCCESS &&
        position == offset &&
        (status = uefi_call_wrapper(file->Read, 3, file, &actual, target)) == EFI_SUCCESS &&
        actual == size &&
        (status = uefi_call_wrapper(file->GetPosition, 2, file, &position)) == EFI_SUCCESS &&
        position == offset + size) return 1;
    if (status != EFI_SUCCESS) failure = (BootFailure){"storage-read", status};
    else if (actual != size) failure = (BootFailure){"storage-count", EFI_BAD_BUFFER_SIZE};
    else failure = (BootFailure){"storage-position", EFI_PROTOCOL_ERROR};
    return 0;
}

static int valid_header(const Elf64_Ehdr *header, UINT64 length)
{
    return memcmp(header->e_ident, ELFMAG, SELFMAG) == 0 &&
           header->e_ident[EI_CLASS] == ELFCLASS64 &&
           header->e_ident[EI_DATA] == ELFDATA2LSB &&
           header->e_ident[EI_VERSION] == EV_CURRENT &&
           header->e_type == ET_EXEC && header->e_machine == EM_X86_64 &&
           header->e_version == EV_CURRENT && header->e_ehsize == sizeof(*header) &&
           header->e_phentsize == sizeof(Elf64_Phdr) &&
           header->e_phnum != 0 && header->e_phnum != PN_XNUM &&
           header->e_phoff >= sizeof(*header) && header->e_phoff <= length &&
           header->e_phnum <= (length - header->e_phoff) / sizeof(Elf64_Phdr);
}

static SegmentClass classify_segment(const Elf64_Phdr *p, UINT64 length)
{
    if (p->p_type != PT_LOAD)
        return SEGMENT_IGNORE;
    if (p->p_filesz > p->p_memsz)
        return SEGMENT_INVALID;
    if (!p->p_memsz)
        return SEGMENT_IGNORE;

    if (p->p_paddr < IMAGE_FLOOR || p->p_paddr >= IDENTITY_END ||
        p->p_memsz > IDENTITY_END - p->p_paddr ||
        p->p_offset > length || p->p_filesz > length - p->p_offset)
        return SEGMENT_INVALID;

    if (p->p_vaddr != p->p_paddr &&
        (p->p_paddr + p->p_memsz > HIGH_PHYSICAL_END ||
         p->p_vaddr != HIGH_ALIAS + p->p_paddr))
        return SEGMENT_INVALID;

    if (p->p_align > 1) {
        UINT64 mask = p->p_align - 1;
        if ((p->p_align & mask) || ((p->p_offset ^ p->p_vaddr) & mask) ||
            ((p->p_offset ^ p->p_paddr) & mask))
            return SEGMENT_INVALID;
    }
    return SEGMENT_LOAD;
}

/* Compact admitted headers in place. Both the allocation and the file copies
 * use this same list, including memory-only segments. */
static int prepare_load(const Elf64_Ehdr *header, Elf64_Phdr *table, UINT64 length,
                        LoadPlan *plan)
{
    UINT64 first = IDENTITY_END, limit = 0;
    UINTN count = 0;
    int entry_found = 0;
    for (UINTN i = 0; i < header->e_phnum; ++i) {
        Elf64_Phdr *p = &table[i];
        SegmentClass kind = classify_segment(p, length);
        if (kind == SEGMENT_INVALID)
            return 0;
        if (kind == SEGMENT_IGNORE)
            continue;

        UINT64 end = p->p_paddr + p->p_memsz;
        if (p->p_paddr < limit && end > first) {
            for (UINTN j = 0; j < count; ++j) {
                const Elf64_Phdr *other = &table[j];
                if (p->p_paddr < other->p_paddr + other->p_memsz && end > other->p_paddr)
                    return 0;
            }
        }
        if ((p->p_flags & PF_X) && p->p_vaddr == p->p_paddr &&
            header->e_entry >= p->p_paddr && header->e_entry - p->p_paddr < p->p_filesz)
            entry_found = 1;
        if (p->p_paddr < first) first = p->p_paddr;
        if (end > limit) limit = end;
        table[count++] = *p;
    }
    if (!entry_found)
        return 0;

    plan->base = first & ~((UINT64)EFI_PAGE_SIZE - 1);
    plan->pages = EFI_SIZE_TO_PAGES(limit - plan->base);
    plan->count = count;
    return 1;
}

void *load_elf_kernel(EFI_FILE *kernel_file)
{
    UINT64 length;
    Elf64_Ehdr header;
    failure = (BootFailure){"invalid-header", EFI_LOAD_ERROR};
    if (!kernel_file || !kernel_file->SetPosition || !kernel_file->GetPosition || !kernel_file->Read) {
        failure = (BootFailure){"storage-interface", EFI_PROTOCOL_ERROR};
        Print(L"[-] Invalid or unreadable kernel ELF header.\n");
        return NULL;
    }
    if (!file_length(kernel_file, &length) || length < sizeof(header) ||
        !read_exact(kernel_file, 0, sizeof(header), &header) || !valid_header(&header, length)) {
        Print(L"[-] Invalid or unreadable kernel ELF header.\n");
        return NULL;
    }

    UINTN table_bytes = header.e_phnum * sizeof(Elf64_Phdr);
    void *pool = NULL;
    EFI_STATUS status = uefi_call_wrapper(BS->AllocatePool, 3, EfiLoaderData, table_bytes, &pool);
    if (status != EFI_SUCCESS || !pool) {
        failure = (BootFailure){"header-allocation", status == EFI_SUCCESS ? EFI_OUT_OF_RESOURCES : status};
        Print(L"[-] Failed to allocate ELF program headers.\n");
        return NULL;
    }

    Elf64_Phdr *table = pool;
    LoadPlan plan;
    EFI_PHYSICAL_ADDRESS address = 0;
    int reserved = 0, complete = 0;
    failure = (BootFailure){"invalid-layout", EFI_LOAD_ERROR};
    if (!read_exact(kernel_file, header.e_phoff, table_bytes, table) ||
        !prepare_load(&header, table, length, &plan)) {
        Print(L"[-] Invalid or unreadable kernel ELF segments or entry.\n");
        goto cleanup;
    }

    address = plan.base;
    status = uefi_call_wrapper(BS->AllocatePages, 4, AllocateAddress, EfiLoaderData,
                               plan.pages, &address);
    if (status != EFI_SUCCESS) {
        failure = (BootFailure){"page-allocation", status};
        Print(L"[-] Failed to reserve kernel image pages.\n");
        goto cleanup;
    }
    reserved = 1;
    if (address != plan.base) {
        failure = (BootFailure){"page-address", EFI_NO_MAPPING};
        Print(L"[-] Unexpected kernel image address.\n");
        goto cleanup;
    }

    /* The gap after .boot_text contains the bootstrap page tables and stack.
     * Keep the entire envelope reserved and zeroed, including gaps and BSS. */
    uefi_call_wrapper(BS->SetMem, 3, (void *)address, plan.pages * EFI_PAGE_SIZE, 0);
    for (UINTN i = 0; i < plan.count; ++i) {
        const Elf64_Phdr *p = &table[i];
        if (p->p_filesz && !read_exact(kernel_file, p->p_offset, p->p_filesz, (void *)p->p_paddr)) {
            Print(L"[-] Failed to read kernel segment at 0x%lx.\n", (UINT64)p->p_paddr);
            goto cleanup;
        }
    }
    complete = 1;

cleanup:
    status = uefi_call_wrapper(BS->FreePool, 1, pool);
    if (status != EFI_SUCCESS) {
        if (complete) failure = (BootFailure){"header-release", status};
        Print(L"[-] Failed to release ELF program headers.\n");
        complete = 0;
    }
    if (!complete && reserved &&
        uefi_call_wrapper(BS->FreePages, 2, address, plan.pages) != EFI_SUCCESS)
        Print(L"[-] Failed to release kernel image pages.\n");
    return complete ? (void *)header.e_entry : NULL;
}
