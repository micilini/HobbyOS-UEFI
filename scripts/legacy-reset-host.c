/* Exercise the real loader handoff checks, memory ownership decisions,
 * page-table builder and assembler relocator. The privileged entry and
 * control-register probes are intercepted by the test linker. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/power/legacy_reset.c"

static BootInfo boot;
static AcpiFadt fadt;
static acpi_power_plan_t plan;
static bool published, matching;
static ram_map_plan_t map;
static uint8_t low[ROM_LAST];
static PageTable kernel;
static boot_physical_objects_t objects;
static device_instance_t device;
static unsigned slot, fadt_count, acquires, releases, ap_claims, refusals;
static bool refuse_heap, ready, controls, committed, frozen, interrupts, rooted, ap_ok;
static jmp_buf jumped;
physical_contract_t g_physical_contract;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count;

bool irq_is_enabled(void) { return interrupts; }
bool cpu_local_runtime_ready(void) { return ready; }
bool cpu_local_validate_current(cpu_slot_t *s, uint64_t *base)
{ assert(!base); *s = slot; return true; }
cpu_slot_t smp_bsp_cpu_slot(void) { return 1; }
bool power_smp_committed_on_bsp(void) { return committed; }
bool device_registry_frozen(void) { return frozen; }
unsigned device_registry_count(void) { return 1; }
const device_instance_t *device_registry_at(unsigned i) { assert(!i); return &device; }
const acpi_power_plan_t *acpi_power_plan(void) { return published ? &plan : NULL; }
bool acpi_power_registers_match(const AcpiFadt *f, const acpi_power_plan_t *p)
{ assert(f == &fadt && p == &plan && published); return matching; }
unsigned acpi_retained_observe(const char *sig, const void **p, uint64_t *pa, uint64_t *size)
{
    assert(!strcmp(sig, "FACP"));
    *p = &fadt; *pa = 0x400000; *size = sizeof(fadt);
    return fadt_count;
}
void *kmalloc(size_t size) { return refuse_heap ? NULL : malloc(size); }
void kfree(void *p) { free(p); }
const boot_physical_objects_t *physical_boot_objects(void) { return &objects; }
bool pmm_topology_limits(PmmTopologyLimits *l)
{
    *l = (PmmTopologyLimits){ .minimum=ROM_LAST, .bitmap_first=0x400000,
                              .bitmap_end=0x401000 };
    return true;
}
bool pmm_claim_bootstrap(bootstrap_claim_t *claim)
{
    ++ap_claims;
    claim->physical = 0x1000;
    return ap_ok;
}
bool physical_pointer_range(uint64_t address, size_t size, physical_kind_t type, void **out)
{
    assert(type == PHYSICAL_RAM);
    if (address == 0x800000 && size == 4096) *out = &kernel;
    else {
        assert(address < ROM_FIRST && address+size <= ROM_FIRST);
        uint64_t translated;
        if (!physical_contract_translate(&g_physical_contract,address,size,type,&translated))
            return false;
        assert(translated == RAM_DIRECT_BASE + address);
        *out = low+address;
    }
    return true;
}
bool physical_image_address_range(uint64_t address, size_t size, uint64_t *out)
{
    assert(address == (uintptr_t)transition && size == 4*4096);
    *out = 0x200000;
    return true;
}
uint64_t paging_kernel_root_physical(void) { return 0x800000; }
bool paging_low_half_empty(void) { return rooted; }
mapping_status_t firmware_mapping_acquire(uint64_t p, size_t len, mapping_view_t *out)
{
    assert((p == 0xe0000 || p == 0xf0000) && p + len == ROM_LAST);
    *out = (mapping_view_t){.cpu=low+p, .physical=p, .bytes=len};
    ++acquires;
    return MAPPING_OK;
}
mapping_status_t owned_mapping_release(mapping_handle_t h)
{ (void)h; ++releases; return MAPPING_OK; }

bool __wrap_legacy_reset_controls(uint64_t root)
{ assert(root == paging_kernel_root_physical()); return controls; }
void __wrap_legacy_reset_enter(uint64_t root, uint32_t physical)
{
    assert(committed && !interrupts && root == 0x200000 && physical == 0x3000);
    assert(transition[0].entries[511] == kernel.entries[511]);
    longjmp(jumped,1);
}

static void seal(void *ptr, size_t length, unsigned index)
{
    uint8_t *p = ptr;
    p[index] = 0;
    for (size_t i = 0; i < length; ++i) if (i != index) p[index] -= p[i];
}
static void reset_inputs(void)
{
    if (legacy.ready) free(legacy.snapshot);
    memset(&legacy,0,sizeof(legacy));
    memset(transition,0,sizeof(transition));
    memset(low,0,sizeof(low));
    boot = (BootInfo){.header=HOBBYOS_BOOT_HEADER_INIT};
    boot.header.required_flags = BOOT_INFO_LEGACY_BIOS_PRESENT;
    fadt = (AcpiFadt){.header={.signature="FACP", .length=sizeof(fadt), .revision=3},
                     .iapc_boot_arch=1};
    seal(&fadt,sizeof(fadt),9);
    low[0x40e] = 0xc0; low[0x40f] = 0x9f;
    low[0x413] = 0x7f; low[0x414] = 2;
    low[0x472] = 0x34; low[0x473] = 0x12;
    uint8_t *table = low+0xf0800;
    memcpy(table,"IFE$",4); table[5]=104; table[13]=0xf0; table[15]=0x20;
    seal(table,table[5],4);
    low[0xf2000]=0x55;
    low[0xf4000]=0xfa;
    low[VECTOR]=0xea; low[VECTOR+2]=0x40; low[VECTOR+4]=0xf0;
    g_cpu_count=2; slot=1; g_cpus[1].is_bsp=true;
    interrupts=refuse_heap=committed=false;
    published=false;
    matching=true;
    ready=controls=frozen=rooted=ap_ok=true;
    fadt_count=1; acquires=releases=ap_claims=0;
    device = (device_instance_t){0};
    objects = (boot_physical_objects_t){.handoff=0x2000};
    map.ready=true; map.features=(ram_features_t){.nx=true,.physical_bits=40};
    map.intervals[0]=(ram_interval_t){.first=0,.end=0x9f000}; map.count=1;
    g_physical_contract=(physical_contract_t){
        .ready=true, .identity_retired=true, .direct_map=&map, .count=3,
        .image_first=KERNEL_IMAGE_OFFSET+0x100000, .image_end=KERNEL_IMAGE_OFFSET+0x300000,
        .regions={{.first=0,.end=0x1000,.type=EFI_BOOT_SERVICES_DATA},
                  {.first=0x1000,.end=0x9f000,.type=EFI_CONVENTIONAL_MEMORY},
                  {.first=ROM_FIRST,.end=ROM_LAST,.type=EFI_RESERVED_MEMORY_TYPE}}};
    kernel.entries[511]=0x601003;
}
static void reject(void)
{
    power_legacy_reset_init(&boot);
    assert(!legacy.ready && !power_legacy_reset_ready() && acquires == releases);
    for (size_t i=0x1000; i<0xa0000; ++i) assert(!low[i]);
    assert(get16(low+0x472)==0x1234);
    ++refusals;
}
#define DENY(change) do { reset_inputs(); change; reject(); } while (0)
#define FADT(change) DENY(change; seal(&fadt,sizeof(fadt),9))
#define CHANGED(change,restore) do { change; assert(!power_legacy_reset_ready()); \
    power_legacy_reset(); restore; assert(power_legacy_reset_ready()); ++refusals; } while (0)

int main(void)
{
    DENY(boot.header.required_flags=0);
    assert(!acquires && !ap_claims);
    DENY(boot.header.required_flags |= 1);
    DENY(boot.header.version++);
    DENY(interrupts=true);
    DENY(map.features.nx=false);
    DENY(g_physical_contract.identity_retired=false);
    DENY(fadt_count=2);
    DENY(fadt.header.checksum++);
    FADT(fadt.iapc_boot_arch=0);
    FADT(fadt.iapc_boot_arch=33);
    FADT(fadt.flags=1u<<20);
    FADT(fadt.header.revision=2);
    FADT(fadt.smi_cmd=0x70);
    FADT(fadt.reset_reg.address_space_id=1; fadt.reset_reg.address=0x71);
    FADT(fadt.pm1a_cnt_blk=0x6f; fadt.pm1_cnt_len=2);
    FADT(fadt.x_gpe1_blk.address_space_id=1; fadt.x_gpe1_blk.address=0x70);
    FADT(fadt.x_gpe0_blk=((AcpiGas){1,8,0,0,0x6b}); fadt.gpe0_blk_len=6);
    FADT(fadt.x_pm_tmr_blk=((AcpiGas){1,8,0,3,0x6e}));
    FADT(fadt.reset_reg=((AcpiGas){1,8,1,0,0x6f}));
    DENY(g_physical_contract.regions[0].attributes=ATTR_RO);
    DENY(g_physical_contract.regions[0].attributes=ATTR_RP);
    DENY(g_physical_contract.regions[0].type=EFI_RUNTIME_SERVICES_DATA);
    DENY(map.intervals[0].first=PAGE_SIZE);
    DENY(g_physical_contract.regions[0].first=1);
    DENY(g_physical_contract.regions[0].end=0x470);
    DENY(low[0x40e]++);
    DENY(low[0x414]++);
    DENY(g_physical_contract.regions[1].attributes=ATTR_XP);
    DENY(g_physical_contract.regions[1].end=0x3000);
    DENY(g_physical_contract.regions[2].type=EFI_CONVENTIONAL_MEMORY);
    DENY(g_physical_contract.regions[2].attributes=ATTR_RP);
    DENY(g_physical_contract.regions[2].attributes=UINT64_C(1)<<63);
    DENY(g_physical_contract.regions[2].end--);
    DENY(low[0xf0800]=0);
    DENY(low[0xf0804]++);
    DENY(memcpy(low+0xf1000,low+0xf0800,104));
    DENY(low[0xf0805]=16; seal(low+0xf0800,16,4));
    DENY(low[0xf0805]=32; seal(low+0xf0800,32,4));
    DENY(low[0xf0805]=82; seal(low+0xf0800,82,4));
    DENY(low[0xf0805]=84; seal(low+0xf0800,84,4));
    DENY(low[0xf0805]=98; seal(low+0xf0800,98,4));
    DENY(memcpy(low+VECTOR-96, low+0xf0800, 96); low[0xf0800]=0;
         seal(low+VECTOR-96,104,4));
    DENY(low[0xf080d]=0; seal(low+0xf0800,104,4));
    DENY(low[VECTOR]=0);
    DENY(low[VECTOR+4]=0xe0);
    DENY(low[VECTOR+2]=0x08);
    DENY(low[VECTOR+2]=0x20);
    DENY(low[0xf4000]=0xf4);
    DENY(low[0xf2000]=0xff);
    DENY(ap_ok=false);
    DENY(rooted=false);
    DENY(refuse_heap=true);

    for (unsigned size = 83; size <= 99; size += 16) {
        reset_inputs();
        low[0xf0805] = size;
        seal(low+0xf0800,size,4);
        power_legacy_reset_init(&boot);
        published=true;
        assert(power_legacy_reset_ready());
    }
    reset_inputs();
    assert(!legacy_reset_stage(legacy.image,1,0x4000));
    assert(!legacy_reset_stage(legacy.image,sizeof(legacy.image),0));
    assert(!legacy_reset_stage(legacy.image,sizeof(legacy.image),0x4001));
    assert(!legacy_reset_stage(legacy.image,sizeof(legacy.image),0xa0000));
    power_legacy_reset_init(&boot);
    assert(legacy.ready && !power_legacy_reset_ready());
    ++refusals;
    published=true;
    assert(power_legacy_reset_ready() && ap_claims==1 && legacy.physical==0x3000);
    assert(legacy.length>0 && legacy.length<=sizeof(legacy.image));
    assert(!memcmp(low+0x3000,legacy.image,legacy.length));
    for (size_t i=0x1000; i<0x3000; ++i) assert(!low[i]);
    for (unsigned i=0;i<4;++i)
        for (unsigned j=0;j<512;++j)
            assert(transition[i].entries[j]==(i==3 ? (j==3 ? 0x3001u : 0) :
                                                (j ? 0 : 0x201001u+i*4096)));
    power_legacy_reset_init(&boot);
    assert(acquires==1);
    power_legacy_reset();
    committed=true;
    CHANGED(published=false,published=true);
    CHANGED(matching=false,matching=true);
    CHANGED(slot=0,slot=1);
    CHANGED(ready=false,ready=true);
    CHANGED(frozen=false,frozen=true);
    CHANGED(controls=false,controls=true);
    CHANGED(fadt.header.checksum++,fadt.header.checksum--);
    CHANGED(low[0x413]++,low[0x413]--);
    CHANGED(low[0xf4001]++,low[0xf4001]--);
    CHANGED(low[0x3000]++,low[0x3000]--);
    CHANGED(transition[3].entries[3] |= PAGE_RW, transition[3].entries[3] &= ~PAGE_RW);
    CHANGED(transition[3].entries[1]=0x1001,transition[3].entries[1]=0);
    device.resources[0]=(device_resource_t){.kind=DEVICE_IO,.first=0x6f,.bytes=2};
    CHANGED(device.resource_count=1,device.resource_count=0);
    if (!setjmp(jumped)) {
        power_legacy_reset();
        abort();
    }
    assert(get16(low+0x472)==0x1234);
    reset_inputs();
    g_physical_contract.regions[2].first=0xf0000;
    power_legacy_reset_init(&boot);
    published=true;
    assert(power_legacy_reset_ready() && legacy.rom.bytes==65536);
    free(legacy.snapshot);
    printf("LEGACY_RESET_HOST status=PASS positive=4 refused=%u assembler-refused=4\n", refusals);
    return 0;
}
