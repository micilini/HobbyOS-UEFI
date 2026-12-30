/* The actual owner and provenance producer, with page/CPU privileged seams. */
#define main inherited_origin_main
#include "device-origin-host.c"
#undef main
static unsigned late_lines, late_fences;
void cpu_cache_test_fence(bool completion)
{
    C(completion ? late_fences==1 && late_lines>0 : late_fences==0);
    ++late_fences;
}
void cpu_cache_test_line(uint64_t va,cpu_cache_method_t method)
{
    C(method==CPU_CACHE_CLFLUSHOPT && late_fences==1);
    C(va==last_cache_va+(uint64_t)late_lines*64);
    C(page_backing[(va-DEVICE_WINDOW_BASE)/4096]!=0);
    bool owner=false;
    for(unsigned i=0;i<OWNED_MAPPING_CAPACITY;++i)
        if(g_views[i].state==VIEW_QUARANTINED &&
           va>=DEVICE_WINDOW_BASE+g_views[i].first_page*4096 &&
           va<DEVICE_WINDOW_BASE+(g_views[i].first_page+g_views[i].range.pages)*4096)
            owner=true;
    C(owner);++late_lines;
}
static void reset_owner(void)
{
    memset(g_views,0,sizeof(g_views));memset(g_window_bits,0,sizeof(g_window_bits));
    memset(page_backing,0,sizeof(page_backing));memset(&g_cache_history,0,sizeof(g_cache_history));
    g_admission=0;g_generation=0;g_bootstrap_closed=false;fail_cache=fail_flush=false;low_empty=true;
    effects=sequence_count=0;
    static ram_map_plan_t ram={.ready=true};
    g_physical_contract.direct_map=&ram;g_physical_contract.identity_retired=true;
    g_physical_contract.count=1;
    g_physical_contract.regions[0]=(physical_region_t){.first=0x91000000,.end=0x92000000,.kind=PHYSICAL_FIRMWARE};
    cache_capability=(cpu_cache_capability_t){64,CPU_CACHE_CLFLUSHOPT};
    C(!owned_mapping_seal_cache_history());
    owned_mapping_close_bootstrap();C(owned_mapping_seal_cache_history());
    C(!owned_mapping_seal_cache_history());
}
static mmio_origin_t pci(uint64_t physical,uint64_t bytes)
{
    pci_source=0x123400;pci_base=physical;pci_bytes=bytes;
    mmio_origin_t r;C(mmio_origin_resolve(MMIO_PCI_BAR,pci_source,&r));return r;
}
int main(void)
{
    C(inherited_origin_main()==0);
    reset_owner();mapping_view_t wb,wb2,view,other,sentinel;
    memset(&sentinel,0xa5,sizeof(sentinel));view=sentinel;
    mmio_origin_t clean=pci(0x90000001,0x1000000);
    sequence_count=0;C(mmio_mapping_acquire(&clean,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    const unsigned no_cache[]={3};C(sequence_count==1&&!memcmp(sequence,no_cache,sizeof(no_cache)));
    C(owned_mapping_release(view.handle)==MAPPING_OK);
    C(firmware_mapping_acquire(0x91000001,0x5fff,&wb)==MAPPING_OK);
    C(firmware_mapping_acquire(0x91002000,4096,&wb2)==MAPPING_OK);
    mmio_origin_t target=pci(0x91002001,1);view=sentinel;
    sequence_count=0;C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_CONFLICT);
    C(!sequence_count&&!memcmp(&view,&sentinel,sizeof(view)));
    C(owned_mapping_release(wb.handle)==MAPPING_OK);
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_CONFLICT);
    C(owned_mapping_release(wb2.handle)==MAPPING_OK);
    /* Reuse the freed slot/VA for unrelated physical bytes before transition. */
    mmio_origin_t unrelated=pci(0x93000000,4096);
    C(mmio_mapping_acquire(&unrelated,CACHE_UNCACHEABLE,&other)==MAPPING_OK);
    C(other.handle.slot==wb.handle.slot);
    target=pci(0x91002001,1);sequence_count=0;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    const unsigned residual[]={3,6};C(sequence_count==2&&!memcmp(sequence,residual,sizeof(residual)));
    C(last_cache_va==((uintptr_t)view.cpu&~UINT64_C(4095)) && last_cache_bytes==4096);
    C(last_cache_va!=(uintptr_t)wb.cpu && g_cache_history.count==2);
    C(g_cache_history.extents[0].first==0x91000000 && g_cache_history.extents[0].end==0x91002000);
    C(g_cache_history.extents[1].first==0x91003000 && g_cache_history.extents[1].end==0x91006000);
    C(owned_mapping_release(view.handle)==MAPPING_OK);
    sequence_count=0;C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    C(sequence_count==1&&!memcmp(sequence,no_cache,sizeof(no_cache)));
    C(owned_mapping_release(view.handle)==MAPPING_OK);
    /* A global maintenance of a disjoint range cannot erase a live WB alias. */
    C(firmware_mapping_acquire(0x91100000,4096,&wb)==MAPPING_OK);
    target=pci(0x91003000,4096);cache_capability.method=CPU_CACHE_NO_LINES;sequence_count=0;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    const unsigned global[]={3,4};C(sequence_count==2&&!memcmp(sequence,global,sizeof(global)));
    C(owned_mapping_release(wb.handle)==MAPPING_OK);
    target=pci(0x91100000,4096);cache_capability.method=CPU_CACHE_CLFLUSHOPT;sequence_count=0;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&wb2)==MAPPING_OK);
    C(sequence_count==2&&!memcmp(sequence,residual,sizeof(residual)));
    reset_owner();C(firmware_mapping_acquire(0x91000000,5*4096,&wb)==MAPPING_OK);
    C(owned_mapping_release(wb.handle)==MAPPING_OK);target=pci(0x91000000,5*4096);sequence_count=0;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    C(sequence_count==2&&!memcmp(sequence,global,sizeof(global)));
    /* The whole firmware window is not device-eligible, but its reserved tail
     * is. Excluding a mixed window must never lose that tail's WB history. */
    reset_owner();g_physical_contract.count=2;
    g_physical_contract.regions[0]=(physical_region_t){.first=0x91000000,.end=0x91001000,
        .kind=PHYSICAL_RAM|PHYSICAL_FIRMWARE};
    g_physical_contract.regions[1]=(physical_region_t){.first=0x91001000,.end=0x92000000,
        .kind=PHYSICAL_FIRMWARE};
    C(!physical_device_extent_allowed(0x91000000,8192));
    C(firmware_mapping_acquire(0x91000001,8191,&wb)==MAPPING_OK);
    C(owned_mapping_release(wb.handle)==MAPPING_OK);
    target=pci(0x91001001,1);sequence_count=0;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    C(last_cache_bytes==4096 && sequence_count==2 && sequence[1]==6);
    reset_owner();
    for(unsigned i=0;i<CACHE_ALIAS_CAPACITY;++i)C(cache_alias_mark(&g_cache_history,0x10000000+(uint64_t)i*8192,4096));
    view=sentinel;sequence_count=0;uint64_t generation=g_generation;
    C(firmware_mapping_acquire(0x91000000,4096,&view)==MAPPING_EXHAUSTED);
    C(!sequence_count && g_generation==generation && !memcmp(&view,&sentinel,sizeof(view)));
    reset_owner();C(firmware_mapping_acquire(0x91000000,4096,&wb)==MAPPING_OK);
    C(owned_mapping_release(wb.handle)==MAPPING_OK);target=pci(0x91000000,4096);
    fail_cache=true;view=sentinel;sequence_count=0;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_QUARANTINED);
    C(page_backing[(last_cache_va-DEVICE_WINDOW_BASE)/4096]==target.physical);
    C(sequence_count==2&&!memcmp(sequence,residual,sizeof(residual)));
    C(!memcmp(&view,&sentinel,sizeof(view)) && g_cache_history.count==1);
    C(owned_mapping_release(g_views[0].view.handle)==MAPPING_QUARANTINED);
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_CONFLICT);
    /* A previously claimed handler executes only now, after caller failure.
     * Its real primitive must still have the installed VA and quarantined owner. */
    C(cpu_cache_execute(last_cache_va,last_cache_bytes,&cache_capability,&cache_capability));
    C(late_lines==64 && late_fences==2 && g_views[0].state==VIEW_QUARANTINED);
    C(owned_mapping_release(g_views[0].view.handle)==MAPPING_QUARANTINED);
    unrelated=pci(0x93000000,4096);fail_cache=false;
    C(mmio_mapping_acquire(&unrelated,CACHE_UNCACHEABLE,&other)==MAPPING_OK);
    C(other.handle.slot!=0 && (uintptr_t)other.cpu!=last_cache_va);
    /* A missing seal retains both invalidations. A seal alone cannot hide a
     * reappearing low mapping or a nonempty leaf in the reserved window. */
    reset_owner();g_cache_history.sealed=false;target=pci(0x94000000,4096);sequence_count=0;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    const unsigned unsealed[]={1,2,3,2,4};
    C(sequence_count==5&&!memcmp(sequence,unsealed,sizeof(unsealed)));
    reset_owner();low_empty=false;view=sentinel;target=pci(0x94000000,4096);
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_QUARANTINED);
    C(!sequence_count&&!memcmp(&view,&sentinel,sizeof(view)));
    reset_owner();page_backing[0]=0x94000000;target=pci(0x94000000,4096);view=sentinel;
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_QUARANTINED);
    C(!sequence_count&&!memcmp(&view,&sentinel,sizeof(view)));
    /* Failed retirement leaves the bitmap allocated even though PTEs have
     * already been cleared. A different PFN must get another VA and owner. */
    reset_owner();target=pci(0x94000000,4096);
    C(mmio_mapping_acquire(&target,CACHE_UNCACHEABLE,&view)==MAPPING_OK);
    sequence_count=0;fail_flush=true;
    C(owned_mapping_release(view.handle)==MAPPING_QUARANTINED);
    const unsigned retirement[]={5,2};
    C(sequence_count==2&&!memcmp(sequence,retirement,sizeof(retirement)));
    C(g_views[view.handle.slot].state==VIEW_QUARANTINED && (g_window_bits[0]&1));
    C(owned_mapping_release(view.handle)==MAPPING_QUARANTINED);
    unrelated=pci(0x95000000,4096);fail_flush=false;
    C(mmio_mapping_acquire(&unrelated,CACHE_UNCACHEABLE,&other)==MAPPING_OK);
    C(other.cpu!=view.cpu && other.handle.slot!=view.handle.slot);
    C(owned_mapping_release(other.handle)==MAPPING_OK);
    unrelated=pci(0x96000000,4096);
    C(mmio_mapping_acquire(&unrelated,CACHE_UNCACHEABLE,&wb)==MAPPING_OK);
    C(wb.cpu==other.cpu && wb.handle.generation!=other.handle.generation);
    C(owned_mapping_release(other.handle)==MAPPING_STALE);
    printf("DEVICE_CACHE_OWNED_HOST checks=%u status=PASS transition=HOSTED late_handler=RETAINED\n",checks);
    return 0;
}
