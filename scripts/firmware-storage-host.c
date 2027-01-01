/* Use the actual mapping owner and physical contract with simulated PTEs. */
#define main inherited_origin_main
#include "device-origin-host.c"
#undef main

static const uint64_t start = UINT64_C(0x91000000);

static void probe(uint64_t first, size_t bytes, bool accepted)
{
    mapping_view_t view, saved;
    memset(&view, 0xa5, sizeof(view));
    saved = view;
    unsigned before = effects;
    uint64_t generation = g_generation;
    mapping_status_t result = firmware_mapping_acquire(first, bytes, &view);
    if (!accepted) {
        if (result != MAPPING_INVALID)
            fprintf(stderr, "unexpected firmware admission type=%u first=%#llx bytes=%zu status=%u\n",
                    g_physical_contract.regions[1].type, (unsigned long long)first, bytes, result);
        C(result == MAPPING_INVALID);
        C(effects == before && g_generation == generation);
        C(!memcmp(&view, &saved, sizeof(view)));
        return;
    }
    C(result == MAPPING_OK && view.physical == first && view.bytes == bytes);
    C(g_generation == generation + 1 && g_views[view.handle.slot].state == VIEW_LIVE);
    C(!(g_views[view.handle.slot].flags & PAGE_RW));
    C(owned_mapping_release(view.handle) == MAPPING_OK);
}

int main(void)
{
    static const bool accept[] = {
        [EFI_RESERVED_MEMORY_TYPE]=true, [EFI_LOADER_DATA]=true, [EFI_BOOT_SERVICES_DATA]=true,
        [EFI_RUNTIME_SERVICES_DATA]=true, [EFI_ACPI_RECLAIM_MEMORY]=true, [EFI_ACPI_MEMORY_NVS]=true,
        [EFI_MEMORY_MAPPED_IO]=false, [12]=false
    };
    unsigned cases = 0;
    for (unsigned i=0; i<sizeof(accept)/sizeof(*accept); ++i) {
        unsigned type = (EFI_CONVENTIONAL_MEMORY+i) % (sizeof(accept)/sizeof(*accept));
        /* The firmware can supply descriptors in reverse order. */
        EfiMemoryDescriptor desc[2] = {
            {.PhysicalStart=start+4096, .NumberOfPages=1, .Type=type},
            {.PhysicalStart=start, .NumberOfPages=1, .Type=EFI_ACPI_RECLAIM_MEMORY}
        };
        MemoryMap map = {.Base=desc, .Size=sizeof(desc), .DescriptorSize=sizeof(*desc)};
        memset(&g_physical_contract,0,sizeof(g_physical_contract));
        C(physical_contract_init(&g_physical_contract, &map, KERNEL_IMAGE_OFFSET+0x2000000,
                                 KERNEL_IMAGE_OFFSET+0x2400000, 1));
        probe(start+4060, 36, true);
        probe(start+4060, 37, accept[type]);
        probe(start+4096, 1, accept[type]);
        probe(start+4095, 4098, false);
        g_physical_contract.regions[1].first += 4096;
        g_physical_contract.regions[1].end += 4096;
        probe(start+4095, 4098, false);
        cases += 5;
    }
    probe(0, 1, false);
    probe(start, 0, false);
    probe(UINT64_MAX - 20, 36, false);
    printf("FIRMWARE_STORAGE cases=%u status=PASS\n",cases+3);
    return 0;
}
