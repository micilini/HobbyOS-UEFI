#include "mem.h"

/* BootInfo and every early dereference must be reachable through the
 * initial identity tables. AllocateMaxAddress naturally fits small VMs. */
static UINTN capacity;
static MemoryMap *owner;
static void *storage;

_Static_assert(sizeof(EFI_MEMORY_DESCRIPTOR) == sizeof(EfiMemoryDescriptor) &&
               offsetof(EFI_MEMORY_DESCRIPTOR, PhysicalStart) == offsetof(EfiMemoryDescriptor, PhysicalStart) &&
               offsetof(EFI_MEMORY_DESCRIPTOR, NumberOfPages) == offsetof(EfiMemoryDescriptor, NumberOfPages) &&
               offsetof(EFI_MEMORY_DESCRIPTOR, Attribute) == offsetof(EfiMemoryDescriptor, Attribute),
               "Unexpected x86-64 EFI memory descriptor prefix");

void *handoff_pages(UINTN bytes)
{
    if (!bytes || bytes > UINTPTR_MAX - (EFI_PAGE_SIZE - 1)) return NULL;
    EFI_PHYSICAL_ADDRESS limit = 0xffffffffULL;
    UINTN pages = EFI_SIZE_TO_PAGES(bytes);
    EFI_STATUS status = uefi_call_wrapper(BS->AllocatePages, 4, AllocateMaxAddress,
                                         EfiLoaderData, pages, &limit);
    if (status != EFI_SUCCESS || (limit & EFI_PAGE_MASK)) return NULL;
    if (limit < EFI_PAGE_SIZE || limit > 0xffffffffULL ||
        pages > (0x100000000ULL - limit) / EFI_PAGE_SIZE) {
        /* FreePages requires a page-aligned, representable allocation. */
        if (pages - 1 <= (UINT64_MAX - limit) / EFI_PAGE_SIZE)
            uefi_call_wrapper(BS->FreePages, 2, limit, pages);
        return NULL;
    }
    return (void *)(UINTN)limit;
}

/* Use the same physical ceiling as the kernel. The order and padding of
 * descriptors belong to firmware. Never sort or rewrite the returned map. */
static BOOLEAN valid_descriptors(MemoryMap *map)
{
    const UINT64 limit = UINT64_C(1) << 48;
    UINTN count = mmap_get_entry_count(map);
    for (UINTN i = 0; i < count; ++i) {
        const EfiMemoryDescriptor *d = mmap_get_descriptor(map, i);
        if (!d->NumberOfPages || (d->PhysicalStart & EFI_PAGE_MASK) ||
            d->PhysicalStart >= limit ||
            d->NumberOfPages > (limit - d->PhysicalStart) / EFI_PAGE_SIZE)
            return FALSE;
        UINT64 end = d->PhysicalStart + d->NumberOfPages * EFI_PAGE_SIZE;
        for (UINTN j = 0; j < i; ++j) {
            const EfiMemoryDescriptor *previous = mmap_get_descriptor(map, j);
            UINT64 previous_end = previous->PhysicalStart + previous->NumberOfPages * EFI_PAGE_SIZE;
            if (d->PhysicalStart < previous_end && previous->PhysicalStart < end)
                return FALSE;
        }
    }
    return TRUE;
}

/* Size is the last actual length. Never pass an earlier BUFFER_TOO_SMALL
 * result back as capacity. Only memory services are used during retries. */
EFI_STATUS refresh_memory_map(MemoryMap *map)
{
    if (!map || map != owner || map->Base != storage) return EFI_INVALID_PARAMETER;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        UINTN bytes = capacity, key = 0, stride = 0;
        UINT32 version = 0;
        EFI_STATUS status = uefi_call_wrapper(BS->GetMemoryMap, 5, &bytes,
            (EFI_MEMORY_DESCRIPTOR *)storage, &key, &stride, &version);
        if (status == EFI_SUCCESS) {
            if (version != EFI_MEMORY_DESCRIPTOR_VERSION) return EFI_INCOMPATIBLE_VERSION;
            if (!bytes || bytes > capacity || stride < sizeof(EfiMemoryDescriptor) || stride % sizeof(UINT64) ||
                stride > 256 || bytes % stride || bytes / stride > HOBBYOS_EFI_DESCRIPTORS)
                return EFI_BAD_BUFFER_SIZE;
            MemoryMap candidate = { .Base = storage, .Size = bytes,
                                   .DescriptorSize = stride, .MapKey = key };
            if (!valid_descriptors(&candidate)) return EFI_COMPROMISED_DATA;
            *map = candidate;
            return EFI_SUCCESS;
        }
        if (status != EFI_BUFFER_TOO_SMALL) return status;
        if (stride < sizeof(EfiMemoryDescriptor) || stride > 256 || stride % sizeof(UINT64) ||
            bytes <= capacity || bytes > HOBBYOS_EFI_DESCRIPTORS * stride)
            return EFI_BAD_BUFFER_SIZE;
        UINTN need = bytes + 16 * stride;
        EfiMemoryDescriptor *larger = handoff_pages(need);
        if (!larger) return EFI_OUT_OF_RESOURCES;
        if (storage) {
            status = uefi_call_wrapper(BS->FreePages, 2,
                (EFI_PHYSICAL_ADDRESS)(UINTN)storage, EFI_SIZE_TO_PAGES(capacity));
            if (status != EFI_SUCCESS) {
                uefi_call_wrapper(BS->FreePages, 2, (EFI_PHYSICAL_ADDRESS)(UINTN)larger,
                                  EFI_SIZE_TO_PAGES(need));
                return status;
            }
        }
        capacity = EFI_SIZE_TO_PAGES(need) * EFI_PAGE_SIZE;
        storage = larger;
        *map = (MemoryMap){ .Base = storage };
    }
    return EFI_BUFFER_TOO_SMALL;
}

static EFI_STATUS first_map_status = EFI_NOT_STARTED;

EFI_STATUS initial_map_status(void)
{
    return first_map_status;
}

MemoryMap *get_memory_map(void)
{
    first_map_status = EFI_ALREADY_STARTED;
    if (owner) return NULL;
    owner = handoff_pages(sizeof(*owner));
    first_map_status = EFI_OUT_OF_RESOURCES;
    if (!owner) return NULL;
    *owner = (MemoryMap){0};
    first_map_status = refresh_memory_map(owner);
    return first_map_status == EFI_SUCCESS ? owner : NULL;
}
