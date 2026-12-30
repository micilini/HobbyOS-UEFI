#include "mem.h"

/* BootInfo and every early dereference must be reachable through the
 * initial identity tables. AllocateMaxAddress naturally fits small VMs. */
static UINTN capacity;
static MemoryMap *owner;

void *handoff_pages(UINTN bytes)
{
    if (!bytes || bytes > UINTPTR_MAX - (EFI_PAGE_SIZE - 1)) return NULL;
    EFI_PHYSICAL_ADDRESS limit = 0xffffffffULL;
    UINTN pages = EFI_SIZE_TO_PAGES(bytes);
    EFI_STATUS status = uefi_call_wrapper(BS->AllocatePages, 4, AllocateMaxAddress,
                                         EfiLoaderData, pages, &limit);
    if (EFI_ERROR(status) || limit < EFI_PAGE_SIZE ||
        limit > 0xffffffffULL || bytes > 0x100000000ULL - limit) return NULL;
    return (void *)(UINTN)limit;
}

/* Size is the last actual length. Never pass an earlier BUFFER_TOO_SMALL
 * result back as capacity. Only memory services are used during retries. */
EFI_STATUS refresh_memory_map(MemoryMap *map)
{
    if (!map || map != owner) return EFI_INVALID_PARAMETER;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        UINTN bytes = capacity, key = 0, stride = 0;
        UINT32 version = 0;
        EFI_STATUS status = uefi_call_wrapper(BS->GetMemoryMap, 5, &bytes,
            (EFI_MEMORY_DESCRIPTOR *)map->Base, &key, &stride, &version);
        if (status == EFI_SUCCESS) {
            if (!bytes || bytes > capacity || stride < sizeof(EfiMemoryDescriptor) ||
                stride > 256 || bytes % stride || bytes / stride > HOBBYOS_EFI_DESCRIPTORS)
                return EFI_BAD_BUFFER_SIZE;
            map->Size = bytes;
            map->DescriptorSize = stride;
            map->MapKey = key;
            return EFI_SUCCESS;
        }
        if (status != EFI_BUFFER_TOO_SMALL) return status;
        if (stride < sizeof(EfiMemoryDescriptor) || stride > 256 ||
            bytes <= capacity || bytes > HOBBYOS_EFI_DESCRIPTORS * stride)
            return EFI_BAD_BUFFER_SIZE;
        UINTN need = bytes + 16 * stride;
        EfiMemoryDescriptor *larger = handoff_pages(need);
        if (!larger) return EFI_OUT_OF_RESOURCES;
        if (map->Base) {
            status = uefi_call_wrapper(BS->FreePages, 2,
                (EFI_PHYSICAL_ADDRESS)(UINTN)map->Base, EFI_SIZE_TO_PAGES(capacity));
            if (EFI_ERROR(status)) return status;
        }
        capacity = EFI_SIZE_TO_PAGES(need) * EFI_PAGE_SIZE;
        map->Base = larger;
    }
    return EFI_BUFFER_TOO_SMALL;
}

MemoryMap *get_memory_map(void)
{
    if (owner) return NULL;
    owner = handoff_pages(sizeof(*owner));
    if (!owner) return NULL;
    *owner = (MemoryMap){0};
    return EFI_ERROR(refresh_memory_map(owner)) ? NULL : owner;
}
