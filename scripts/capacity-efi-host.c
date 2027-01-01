/* Actual bootloader code with mock GNU-EFI memory services and a low arena. */
#include "../bootloader/src/mem.h"
#include <assert.h>
#include <stdio.h>

static unsigned char arena[40][4096] __attribute__((aligned(4096)));
static unsigned used, freed, reads;
static UINTN required, descriptor_bytes=48, capacity_seen;
static EFI_STATUS EFIAPI allocate(EFI_ALLOCATE_TYPE type, EFI_MEMORY_TYPE pool,
                                 UINTN pages, EFI_PHYSICAL_ADDRESS *address)
{
    assert(type==AllocateMaxAddress && pool==EfiLoaderData && *address==0xffffffff);
    if (used+pages>40) return EFI_OUT_OF_RESOURCES;
    *address=(uintptr_t)arena[used];
    used+=pages;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI release(EFI_PHYSICAL_ADDRESS address,UINTN pages)
{
    assert(address==(uintptr_t)arena[1] && pages==1 && !freed);
    ++freed;
    return EFI_SUCCESS;
}
static EFI_STATUS EFIAPI read_map(UINTN *size, EFI_MEMORY_DESCRIPTOR *data, UINTN *key,
                                 UINTN *stride, UINT32 *version)
{
    capacity_seen=*size;
    *stride=descriptor_bytes;
    *version=1;
    ++reads;
    *key=100+reads;
    *size=required;
    if (capacity_seen<required) return EFI_BUFFER_TOO_SMALL;
    assert(data && (uintptr_t)data<UINT64_C(0x100000000));
    if (descriptor_bytes>=sizeof(EFI_MEMORY_DESCRIPTOR)) {
        for (UINTN i=0;i<required/descriptor_bytes;++i) {
            EfiMemoryDescriptor *d=(void *)((UINT8 *)data+i*descriptor_bytes);
            *d=(EfiMemoryDescriptor){.Type=EfiLoaderData,.PhysicalStart=(i+1)*EFI_PAGE_SIZE,
                                     .NumberOfPages=1};
        }
    }
    return EFI_SUCCESS;
}
static EFI_BOOT_SERVICES services={.AllocatePages=allocate,.FreePages=release,.GetMemoryMap=read_map};
EFI_BOOT_SERVICES *BS=&services;
int main(void)
{
    assert(!handoff_pages(0) && !handoff_pages(UINTPTR_MAX) && !used);
    required=12*48;
    MemoryMap *m=get_memory_map();
    assert(m && reads==2 && m->MapKey==102 && used==2 && !get_memory_map());
    required=230*48;
    assert(refresh_memory_map(m)==EFI_SUCCESS && reads==4 && m->MapKey==104);
    assert(freed==1 && m->Size==required && m->DescriptorSize==48 && capacity_seen==3*4096);
    required=40*48;
    assert(refresh_memory_map(m)==EFI_SUCCESS && m->Size==required);
    required=225*48;
    assert(refresh_memory_map(m)==EFI_SUCCESS && reads==6 && m->MapKey==106);
    assert(capacity_seen==12288 && m->Size==required && used==5);
    ++required;
    assert(refresh_memory_map(m)==EFI_BAD_BUFFER_SIZE && m->MapKey==106);
    descriptor_bytes=16;
    assert(refresh_memory_map(m)==EFI_BAD_BUFFER_SIZE);
    descriptor_bytes=48;
    required=(HOBBYOS_EFI_DESCRIPTORS+1)*48;
    assert(refresh_memory_map(m)==EFI_BAD_BUFFER_SIZE && used==5 && freed==1);
    assert(refresh_memory_map(NULL)==EFI_INVALID_PARAMETER && !handoff_pages(36*4096));
    puts("UEFI capacity, resize, exact key, ownership and refusal status=PASS");
}
