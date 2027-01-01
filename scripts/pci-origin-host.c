/* Exercise the real ECAM catalogue and mapping owner with the existing
 * simulated page table, cache maintenance and interrupt operations. */
#define main inherited_origin_main
#include "device-origin-host.c"
#undef main

static const uint64_t base = UINT64_C(0xe0000000);
static const uint64_t first = UINT64_C(0xe0400000);
static const uint64_t bytes = 4u << 20;
static const uint64_t source = 0x60000u + sizeof(McfgHeader);

static void refused(uint64_t identity)
{
    mmio_origin_t out, prior;
    memset(&out, 0xa5, sizeof(out)); prior=out;
    unsigned before=effects;
    uint64_t generation=g_generation;
    assert(!mmio_origin_resolve(MMIO_PCI_ECAM, identity, &out));
    assert(!memcmp(&out, &prior, sizeof(out)) && before==effects && generation==g_generation);
}

int main(void)
{
    g_physical_contract = (physical_contract_t){.ready=true, .epoch=7,
        .image_first=KERNEL_IMAGE_OFFSET+0x2000000, .image_end=KERNEL_IMAGE_OFFSET+0x2400000,
        .identity_limit=UINT64_C(1)<<32};
    cpu_policy_features_t features = {.basic_edx=CPU_FEATURE_REQUIRED,
        .extended_edx=CPU_FEATURE_LM|CPU_FEATURE_NX, .basic_valid=true,
        .extended_valid=true, .identity_valid=true};
    assert(cpu_policy_build(&features,&policy)==CPU_POLICY_OK);
    McfgHeader *mcfg = &mcfg_storage.table;
    mcfg->Header.length=sizeof(*mcfg)+sizeof(McfgDeviceConfig);
    McfgDeviceConfig *config=(void *)(mcfg_storage.bytes+sizeof(*mcfg));
    *config=(McfgDeviceConfig){.BaseAddress=base,.StartBus=4,.EndBus=7};
    refused(source);
    publish_mcfg();
    refused(0x60000);
    refused(source+1);
    refused(source+sizeof(*config));
    mmio_origin_t window;
    assert(mmio_origin_resolve(MMIO_PCI_ECAM,source,&window));
    assert(window.physical==first && window.bytes==bytes && window.source==source);
    assert(window.generation==7 && mmio_origin_valid(&window));
    mmio_origin_t bad=window;
    bad.physical=base; assert(!mmio_origin_valid(&bad));
    bad=window; bad.bytes++; assert(!mmio_origin_valid(&bad));
    bad=window; bad.generation++; assert(!mmio_origin_valid(&bad));
    bad=window; bad.source++; assert(!mmio_origin_valid(&bad));

    boot.framebuffer=first+bytes-1; boot.framebuffer_bytes=4096;
    refused(source);
    boot.framebuffer=first+bytes;
    assert(mmio_origin_valid(&window));
    boot.framebuffer=UINT64_MAX; refused(source);
    boot.framebuffer=0; boot.framebuffer_bytes=0;
    g_physical_contract.count=1;
    for(unsigned type=0; type<14; ++type) {
        g_physical_contract.regions[0]=(physical_region_t){
            .first=first+bytes-4096, .end=first+bytes,
            .type=type, .kind=mmap_is_ram(type)?PHYSICAL_RAM:0};
        if (type==EFI_RESERVED_MEMORY_TYPE || type==EFI_MEMORY_MAPPED_IO) {
            assert(mmio_origin_valid(&window));
            continue;
        }
        refused(source);
        mapping_view_t rejected;
        unsigned before=effects;
        assert(mmio_mapping_acquire(&window,CACHE_UNCACHED_MINUS,&rejected)==MAPPING_INVALID);
        assert(before==effects && !g_generation);
    }
    g_physical_contract.count=0;
    assert(mmio_origin_valid(&window));
    mapping_view_t m;
    assert(mmio_mapping_acquire(&window,CACHE_UNCACHED_MINUS,&m)==MAPPING_OK);
    assert(m.physical==first && m.bytes==bytes);
    void *ptr;
    assert(owned_mapping_subview(m.handle,0,4096,&ptr) && ptr==m.cpu);
    assert(owned_mapping_subview(m.handle,bytes-4096,4096,&ptr) &&
           (uintptr_t)ptr==(uintptr_t)m.cpu+bytes-4096);
    assert(!owned_mapping_subview(m.handle,bytes-4096,4097,&ptr));
    assert(owned_mapping_release(m.handle)==MAPPING_OK);
    assert(!owned_mapping_subview(m.handle,0,1,&ptr));
    config->EndBus=6;
    ++mcfg->Header.checksum;
    refused(source);
    puts("PASS PCI_ORIGIN buses=4-7 descriptors=14");
}
