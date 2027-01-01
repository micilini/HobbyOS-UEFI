#ifdef ACPI_HOST_IO
/* Force-include only while compiling acpi.c. No privileged instructions. */
#define IO_H
#include <stdint.h>
void outb(uint16_t port, uint8_t byte);
uint16_t inw(uint16_t port);
void io_wait(void);
#else
/* Hosted firmware and PMM sources. The ACPI, MADT, console debug switch,
 * boot NUMA integration and NUMA planner are compiled as separate real objects.
 * There is no UART, watchdog action, AP execution or physical address access. */
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "acpi/acpi.h"
#include "acpi/madt.h"
#include "acpi/numa_topology.h"
#include "acpi/sleep.h"
#include "core/spinlock.h"
#include "drivers/serial.h"
#include "graphics/console.h"
#include "memory/boot_address.h"
#include "memory/firmware_mapping.h"
#include "memory/heap.h"
#include "memory/physical_internal.h"
#include "memory/pmem.h"
#include "smp/smp_topology.h"

_Static_assert(sizeof(AcpiSdtHeader)==36 && sizeof(AcpiRsdp)==36, "ACPI header layout");
enum table { RSDP, ROOT, FADT, DSDT, WDAT, WDDT, WDRT, MADT, SRAT, SLIT, MCFG_A, MCFG_B, NTABLE };
enum order { TAIL, SPLIT, BEFORE, MISS, ABSENT };
static const char *const layouts[] = {"tail", "split", "before", "watchdog-miss", "absent"};
static const char *const modes[] = {"printed", "silent", "omitted"};
typedef struct { uint64_t physical; uint32_t bytes; uint8_t raw[512]; } image_t;
static image_t images[NTABLE];
static enum table directory[NTABLE];
static boot_physical_objects_t boot;
static unsigned entries, width;
static uint32_t apics[2] = {7, 17};
physical_contract_t g_physical_contract;
uint32_t g_cpu_count;
SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];

static void store(uint8_t *p, unsigned bytes, uint64_t v)
{
    assert(bytes && bytes <= 8);
    for (unsigned i=0; i<bytes; ++i) p[i]=(uint8_t)(v>>(8*i));
}
static void seal(uint8_t *p, size_t length, unsigned pos)
{
    p[pos]=0;
    unsigned acc=0;
    for(size_t i=0;i<length;++i) acc+=p[i];
    p[pos]=(uint8_t)(0-acc);
}
static uint8_t *sdt(enum table id, const char *tag, unsigned len, uint8_t revision)
{
    assert(len>=36 && len<=sizeof(images[id].raw));
    uint8_t *p=images[id].raw;
    images[id].bytes=len;
    memcpy(p,tag,4); store(p+4,4,len); p[8]=revision;
    memcpy(p+10,"LABOS ",6); memcpy(p+16,"HOSTTEST",8);
    store(p+24,4,1); memcpy(p+28,"TEST",4); store(p+32,4,1);
    return p;
}
static void add(enum table id)
{
    assert(id>ROOT && images[id].bytes && entries<NTABLE);
    directory[entries]=id;
    store(images[ROOT].raw+36+entries*width,width,images[id].physical);
    ++entries;
}
static void make_tables(enum order order)
{
    for(unsigned i=0;i<NTABLE;++i)
        images[i].physical=0x300000u+4096u*i+(width==8 && i!=RSDP ? UINT64_C(0x100000000) : 0);
    uint8_t *p=images[RSDP].raw;
    images[RSDP].bytes=width==8?36:20;
    memcpy(p,"RSD PTR ",8); memcpy(p+9,"LABOS ",6);
    if(width==8) {
        p[15]=2; store(p+20,4,36); store(p+24,8,images[ROOT].physical);
    } else store(p+16,4,images[ROOT].physical);
    seal(p,20,8);
    if(width==8) seal(p,36,32);
    boot.rsdp=images[RSDP].physical; boot.rsdp_bytes=images[RSDP].bytes;
    p=sdt(FADT,"FACP",276,6);
    if(width==8) store(p+140,8,images[DSDT].physical);
    else store(p+40,4,images[DSDT].physical);
    sdt(DSDT,"DSDT",36,2);
    /* Only the watchdog signatures participate in the lookup exercise. */
    sdt(WDAT,"WDAT",68,1); sdt(WDDT,"WDDT",64,1);
    if(order!=MISS) sdt(WDRT,"WDRT",71,1);
    p=sdt(MADT,"APIC",72,5);
    store(p+36,4,0xfee00000); store(p+40,4,1);
    for(unsigned i=0;i<2;++i) {
        uint8_t *cpu=p+44+i*8;
        cpu[1]=8; cpu[2]=(uint8_t)i; cpu[3]=(uint8_t)apics[i]; store(cpu+4,4,1);
    }
    p[60]=1; p[61]=12; p[62]=2; store(p+64,4,0xfec00000);
    if(order!=ABSENT) {
        p=sdt(SRAT,"SRAT",160,3); store(p+36,4,1);
        for(unsigned i=0;i<2;++i) {
            uint8_t *cpu=p+48+i*16, *ram=p+80+i*40;
            cpu[1]=16; cpu[2]=(uint8_t)i; cpu[3]=(uint8_t)apics[i]; store(cpu+4,4,1);
            ram[0]=1; ram[1]=40; store(ram+2,4,i);
            store(ram+8,8,0x100000+i*0x80000); store(ram+16,8,0x80000); store(ram+28,4,1);
        }
        p=sdt(SLIT,"SLIT",48,1); store(p+36,8,2);
        p[44]=10; p[45]=21; p[46]=37; p[47]=10;
    }
    for(unsigned i=MCFG_A;i<=MCFG_B;++i) {
        p=sdt((enum table)i,"MCFG",60,1); store(p+44,8,0xe0000000);
        p[54]=2; p[55]=7;
    }
    add(FADT); add(WDAT); add(WDDT); if(order!=MISS) add(WDRT);
    if(order==BEFORE || order==SPLIT) add(SRAT);
    if(order==BEFORE) add(SLIT);
    add(MADT);
    if(order==TAIL || order==MISS) add(SRAT);
    if(order!=ABSENT && order!=BEFORE) add(SLIT);
    add(MCFG_A); add(MCFG_B);
    sdt(ROOT,width==8?"XSDT":"RSDT",36+width*entries,1);
    for(unsigned i=ROOT;i<NTABLE;++i)
        if(images[i].bytes) seal(images[i].raw,images[i].bytes,9);
}
static void emit_images(void)
{
    for(unsigned i=0;i<NTABLE;++i) {
        if(!images[i].bytes) continue;
        printf("FW %016" PRIx64 " ",images[i].physical);
        for(unsigned j=0;j<images[i].bytes;++j) printf("%02x",images[i].raw[j]);
        putchar('\n');
    }
}

/* The host implements views using checked finite ranges. All firmware is
 * synthetic. Distinct map handles may refer to the same immutable bytes. */
static unsigned acquisitions, releases, max_live, addr_checks, preparations;
static bool live[256];
static spinlock_t *locked;
static unsigned lock_count;
static const char *phase="boot";
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(!locked && lock); locked=lock; ++lock_count; return 0x246;
}
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t flags)
{
    assert(locked==lock && flags==0x246); locked=NULL;
}
const boot_physical_objects_t *physical_boot_objects(void) { return &boot; }
mapping_status_t firmware_mapping_acquire(uint64_t physical,size_t bytes,mapping_view_t *out)
{
    assert(!locked && out && bytes && acquisitions<256);
    for(unsigned i=0;i<NTABLE;++i) {
        image_t *img=&images[i];
        if(physical!=img->physical || bytes>img->bytes) continue;
        unsigned n=acquisitions++;
        live[n]=true;
        if(acquisitions-releases>max_live) max_live=acquisitions-releases;
        *out=(mapping_view_t){.handle={.generation=n+1,.slot=n,.domain=1},.cpu=img->raw,
                              .physical=physical,.bytes=bytes};
        printf("MAP %s %016" PRIx64 " %zu\n",phase,physical,bytes);
        return MAPPING_OK;
    }
    assert(!"unexpected fixture address or extent");
    return MAPPING_INVALID;
}
mapping_status_t owned_mapping_release(mapping_handle_t handle)
{
    assert(!locked && handle.slot<acquisitions && live[handle.slot]);
    assert(handle.generation==handle.slot+1 && handle.domain==1);
    live[handle.slot]=false; ++releases; return MAPPING_OK;
}
physical_address_t physical_require_address(const void *pointer,size_t bytes)
{
    assert(!locked); ++addr_checks;
    for(unsigned i=0;i<NTABLE;++i)
        if(pointer==images[i].raw && bytes==images[i].bytes) return images[i].physical;
    assert(!"unknown firmware pointer"); return 0;
}
void *kmalloc(size_t bytes)
{
    assert(bytes && !locked); void *p=malloc(bytes); assert(p); return p;
}
void kfree(void *p) { assert(!locked && p); free(p); }
void pmm_numa_prepare_boot(const numa_plan_t *p)
{
    assert(p && p->source!=NUMA_UNREADY && !numa_topology_view()); ++preparations;
}
uint32_t smp_online_cpu_count(void){return g_cpu_count;}
uint32_t smp_failed_cpu_count(void){return 0;}
const SmpCpuInfo *smp_cpu_by_slot_const(cpu_slot_t slot)
{
    return slot<g_cpu_count ? &g_cpus[slot] : NULL;
}
uint64_t physical_allocation_ceiling(void){return 0x200000;}
int pmm_topology_next(uint64_t *cursor,uint64_t *first,uint64_t *end)
{
    if(*cursor) return 0;
    *first=0x100000; *end=*cursor=0x200000; return 1;
}
bool pmm_get_reachability(PmmReachability *out)
{
    *out=(PmmReachability){.eligible_frames=256};return true;
}

/* Only the final serial destination and framebuffer writers are replaced.
 * The console debug gate and kernel formatter are compiled unchanged. */
static unsigned tx_bytes, shell_bytes, madt_reports;
static unsigned tx_rows, shell_rows;
static char tx[2048], shell[2048], expected[2048];

static void append(char *buf, unsigned *count, const char *s)
{
    assert(!locked && s);
    size_t n = strlen(s);
    /* Require exactly one complete line at the sink. A concatenated string
     * alone cannot detect an interleaving window in a single APIC row. */
    assert(n>1 && strchr(s,'\n')==s+n-1 && !strchr(s,'\r'));
    assert(*count+n<sizeof(tx));
    if (buf==tx) ++tx_rows;
    else ++shell_rows;
    strcpy(buf+*count,s);
    *count+=(unsigned)n;
}

void serial_putc_all(char c){append(tx,&tx_bytes,(char[]){c,0});}
void serial_write_all(const char *s)
{
    assert(!locked && s);
    if(!strncmp(s,"[IRQ][MADT]",11)) {
        assert(strstr(s,"PASS cpus=2 ioapics=1")); ++madt_reports; return;
    }
    append(tx,&tx_bytes,s);
}
void serial_write_hex64_all(uint64_t v)
{
    char buf[17];
    snprintf(buf,sizeof(buf),"%016" PRIX64,v);
    append(tx,&tx_bytes,buf);
}
void __wrap_console_write(const char *s){append(shell,&shell_bytes,s);}
void __wrap_console_put_char(char c){append(shell,&shell_bytes,(char[]){c,0});}
void __wrap_console_print_hex(uint64_t n)
{
    char buf[17];
    snprintf(buf,sizeof(buf),"%016" PRIX64,n);
    append(shell,&shell_bytes,buf);
}
void __wrap_console_print_dec(uint64_t n)
{
    char buf[24];
    snprintf(buf,sizeof(buf),"%" PRIu64,n);
    append(shell,&shell_bytes,buf);
}

static void verify_directory(void)
{
    assert(acpi_inventory_count()==entries && !acpi_inventory_at(entries));
    assert(acpi_table_status("RSDP")==ACPI_TABLE_OK);
    assert(acpi_table_status(width==8?"XSDT":"RSDT")==ACPI_TABLE_OK);
    assert(acpi_get_fadt()==(const void *)images[FADT].raw);
    assert(acpi_get_dsdt()==(const void *)images[DSDT].raw);
    assert(acpi_find_table("MCFG")==images[MCFG_A].raw);
    uint64_t pa=0;
    assert(acpi_retained_table("MCFG",&pa)==(const void *)images[MCFG_A].raw);
    assert(pa==images[MCFG_A].physical);
    size_t n=snprintf(expected,sizeof(expected),"[ACPI] Using %s. Tables: %u\n",
                      width==8?"XSDT":"RSDT",entries);
    for(unsigned i=0;i<entries;++i) {
        const AcpiTableEntry *e=acpi_inventory_at(i);
        const image_t *img=&images[directory[i]];
        assert(e && e->index==i && e->status==ACPI_TABLE_OK);
        assert(e->physical==img->physical && e->table==(const void *)img->raw);
        assert(e->length==img->bytes && e->revision==img->raw[8]);
        assert(!memcmp(e->signature,img->raw,4) && !e->signature[4]);
        assert(acpi_table_status(e->signature)==ACPI_TABLE_OK);
        n+=snprintf(expected+n,sizeof(expected)-n,
                    "  [%u] %.4s addr=0x%016" PRIX64 " len=%u rev=%u\n",
                    i,(const char *)img->raw,img->physical,img->bytes,img->raw[8]);
        assert(n<sizeof(expected));
    }
}
static unsigned retained(enum table id, const char *sig)
{
    const void *ptr=NULL;
    uint64_t physical=0,bytes=0;
    unsigned before=acquisitions;
    unsigned n=acpi_retained_observe(sig,&ptr,&physical,&bytes);
    assert(acquisitions==before);
    if(n) assert(ptr==images[id].raw && physical==images[id].physical && bytes==images[id].bytes);
    else assert(!ptr && !physical && !bytes);
    return n;
}
static void snapshot(const char *stage)
{
    unsigned srat=retained(SRAT,"SRAT"), slit=retained(SLIT,"SLIT"), mcfg=retained(MCFG_A,"MCFG");
    unsigned dsdt=retained(DSDT,"DSDT"), madt=retained(MADT,"APIC");
    assert(!locked);
    printf("SNAP %s %u %u %u %u %u %u %u %u %u %u\n",stage,acquisitions,releases,
           addr_checks,tx_bytes,shell_bytes,srat,slit,mcfg,dsdt,madt);
}
static void verify_and_report(const numa_plan_t *plan)
{
    assert(plan && plan->managed_bytes==0x100000 && plan->inputs.cpus==2);
    assert(plan->node_count==1 || plan->node_count==2);
    assert(plan->range_count==plan->node_count);
    const bool dual=plan->node_count==2;
    assert(plan->source==(dual?NUMA_SRAT:NUMA_COMPATIBILITY));
    assert(plan->reason==(dual?NUMA_REASON_OK:NUMA_REASON_ABSENT));
    for(unsigned i=0;i<2;++i) {
        uint32_t apic,node,address_node;
        assert(numa_plan_cpu(plan,i,&apic,&node) && apic==apics[i]);
        assert(numa_plan_address(plan,0x100000+i*0x80000,0x80000,&address_node));
        assert(node==address_node && node==(dual?i:0));
    }
    for(unsigned i=0;i<plan->node_count;++i) {
        numa_node_t node;
        uint8_t d;
        assert(numa_plan_node(plan,i,&node));
        assert(node.domain==(dual?i:NUMA_NODE_NONE) && node.cpus==(dual?1:2));
        assert(node.managed_bytes==(dual?0x80000:0x100000));
        assert(numa_plan_distance(plan,i,i,&d) && d==10);
    }
    uint8_t forward=0,reverse=0;
    if(dual) {
        assert(numa_plan_distance(plan,0,1,&forward));
        assert(numa_plan_distance(plan,1,0,&reverse));
    }
    printf("PLAN %u %u %u %u %u %u %u %u %" PRIu64 "\n",plan->source,plan->reason,
           plan->node_count,plan->range_count,plan->distance_source,plan->distance_reason,
           forward,reverse,plan->managed_bytes);
}
static unsigned choice(const char *s,const char *const *opts,unsigned count)
{
    for(unsigned i=0;i<count;++i) if(!strcmp(s,opts[i])) return i;
    assert(!"bad scenario"); return 0;
}

/* Trap every attempted I/O operation and verify its width, order and count. */
static unsigned writes, reads, waits;
static uint16_t smi_port, control_port;
static bool timeout;

void outb(uint16_t port, uint8_t byte)
{
    assert(!writes && !reads && !waits && port==smi_port && byte==0xa1);
    ++writes;
}

uint16_t inw(uint16_t port)
{
    assert(writes==1 && waits==reads && reads<200000 && port==control_port);
    ++reads;
    return !timeout && reads==3;
}

void io_wait(void)
{
    assert(writes==1 && reads==waits+1);
    ++waits;
}

static void port_case(const char *name, bool passive)
{
    width=8;
    make_tables(TAIL);
    AcpiFadt *f=(void *)images[FADT].raw;
    f->smi_cmd=smi_port=0xb2;
    f->acpi_enable=0xa1;
    f->pm1_evt_len=4;
    f->pm1_cnt_len=2;
    f->pm1a_evt_blk=0x400;
    f->pm1a_cnt_blk=control_port=0x584;
    if(!strncmp(name,"gas-",4)) {
        f->pm1a_evt_blk=f->pm1a_cnt_blk=0;
        f->x_pm1a_evt_blk=(AcpiGas){1,32,0,3,0x400};
        f->x_pm1a_cnt_blk=(AcpiGas){1,16,0,2,0x584};
    }
    /* Isolate invalid control blocks: a valid event port would otherwise
     * let PMBASE succeed without exercising the control fallback. */
    if(!strncmp(name,"cnt-",4) || !strncmp(name,"gas-cnt-",8)) {
        f->pm1a_evt_blk=0;
        f->x_pm1a_evt_blk.address=0;
    }
#define CASE(s) (!strcmp(name,(s)))
    if (CASE("legacy") || CASE("gas-valid")) { /* Ready after three reads. */ }
    else if (CASE("legacy-edge")) {
        f->smi_cmd=smi_port=0xffff;
        f->pm1a_evt_blk=0xfffc;
        f->pm1a_cnt_blk=control_port=0xfffe;
    } else if (CASE("timeout")) timeout=true;
    else if (CASE("smi-over")) f->smi_cmd=0x100b2;
    else if (CASE("smi-none")) f->smi_cmd=0;
    else if (CASE("enable-none")) f->acpi_enable=0;
    else if (CASE("cnt-over")) f->pm1a_cnt_blk=0x10584;
    else if (CASE("cnt-range")) f->pm1a_cnt_blk=0xffff;
    else if (CASE("cnt-short")) f->pm1_cnt_len=1;
    else if (CASE("cnt-wide")) { f->pm1_cnt_len=4; f->pm1a_cnt_blk=0xfffe; }
    else if (CASE("evt-over")) f->pm1a_evt_blk=0x10400;
    else if (CASE("evt-range")) f->pm1a_evt_blk=0xfffd;
    else if (CASE("evt-short")) f->pm1_evt_len=2;
    else if (CASE("evt-wide")) { f->pm1_evt_len=8; f->pm1a_evt_blk=0xfffc; }
    else if (CASE("gas-implicit")) f->x_pm1a_cnt_blk.access_size=f->x_pm1a_evt_blk.access_size=0;
    else if (CASE("gas-legacy-first")) {
        f->pm1a_cnt_blk=control_port=0x604;
        f->pm1a_evt_blk=0x700;
    } else if (CASE("gas-cnt-space")) f->x_pm1a_cnt_blk.address_space_id=0;
    else if (CASE("gas-cnt-width")) f->x_pm1a_cnt_blk.register_bit_width=32;
    else if (CASE("gas-cnt-offset")) f->x_pm1a_cnt_blk.register_bit_offset=1;
    else if (CASE("gas-cnt-access")) f->x_pm1a_cnt_blk.access_size=1;
    else if (CASE("gas-cnt-over")) f->x_pm1a_cnt_blk.address=UINT64_C(0x100000584);
    else if (CASE("gas-cnt-range")) f->x_pm1a_cnt_blk.address=0xffff;
    else if (CASE("gas-evt-space")) f->x_pm1a_evt_blk.address_space_id=0;
    else if (CASE("gas-evt-width")) f->x_pm1a_evt_blk.register_bit_width=16;
    else if (CASE("gas-evt-offset")) f->x_pm1a_evt_blk.register_bit_offset=1;
    else if (CASE("gas-evt-access")) f->x_pm1a_evt_blk.access_size=1;
    else if (CASE("gas-evt-over")) f->x_pm1a_evt_blk.address=UINT64_C(0x100000400);
    else if (CASE("gas-evt-range")) f->x_pm1a_evt_blk.address=0xfffd;
    else if (CASE("gas-truncated")) {
        images[FADT].bytes=offsetof(AcpiFadt,x_pm1b_cnt_blk)-1;
        f->header.length=images[FADT].bytes;
    } else assert(!"unknown I/O test");
#undef CASE
    seal(images[FADT].raw,images[FADT].bytes,9);
    init_acpi(images[RSDP].raw);
    phase="ports";
    assert(acpi_get_fadt()==f);
    uint16_t base=acpi_get_pmbase();
    if (passive) {
        /* Replay each port layout through today's discovery independently
         * of the older, simulated mode switch below. No AML was supplied. */
        unsigned mapped = acquisitions;
        assert(!acpi_power_plan());
        acpi_power_discover(true);
        const acpi_power_plan_t *p = acpi_power_plan();
        assert(p && p->sleep == AML_STATIC_INCOMPLETE && !p->type_a && !p->type_b);
        assert(p->reset == ACPI_POWER_NOT_ADVERTISED && !p->reset_port && !p->reset_value);
        assert(p->i8042 == ACPI_POWER_NOT_ADVERTISED && !p->pm1b);
        assert(!writes && !reads && !waits && mapped == acquisitions);
        assert(p->pm1.address[PM1_CONTROL_A] == (!strcmp(name, "gas-cnt-space") ? 0x584u : 0u));
        for (unsigned i = PM1_CONTROL_B; i < PM1_WORDS; ++i) assert(!p->pm1.address[i]);
        printf("PASSIVE %s %04x %s %04x %s %04x %02x\n", name, base,
               acpi_power_status_name(p->control), p->pm1a, acpi_power_status_name(p->smi),
               p->smi_port, p->acpi_enable);
        return;
    }
    acpi_enable_mode();
    printf("PORT %s %04x %u %u %u\n",name,base,writes,reads,waits);
}

int main(int argc,char **argv)
{
    if(argc==3 && (!strcmp(argv[1],"ports") || !strcmp(argv[1],"plan"))) {
        port_case(argv[2], !strcmp(argv[1],"plan"));
        return 0;
    }
    assert(argc==4);
    width=!strcmp(argv[1],"xsdt")?8:4;
    assert(width==8 || !strcmp(argv[1],"rsdt"));
    enum order order=choice(argv[2],layouts,5);
    unsigned mode=choice(argv[3],modes,3);
    make_tables(order);
    emit_images();
    g_physical_contract.ready=true;
    g_physical_contract.count=1;
    g_physical_contract.regions[0]=(physical_region_t){.first=0x100000,.end=0x200000,
                                                       .type=EFI_CONVENTIONAL_MEMORY};
    console_set_debug_enabled(1);
    init_acpi(images[RSDP].raw);
    assert(!tx_bytes && !shell_bytes);
    verify_directory();
    snapshot("init");
    phase="diagnostic";
    /* Poison the synthetic root after publication. A new walk would either
     * observe nonsense or change the selected tables and the rendered log. */
    memset(images[ROOT].raw,0,images[ROOT].bytes);
    init_acpi(NULL);
    if(mode==1) console_set_debug_enabled(0);
    if(mode!=2) acpi_list_tables_debug();
    console_set_debug_enabled(1);
    assert(!strcmp(tx,mode==0?expected:""));
    assert(tx_rows==(mode==0?entries+1:0) && !shell_rows);
    snapshot("listed");
    phase="lookups";
    /* Reproduce only the signatures and order of the TCO/watchdog queries.
     * Calling those drivers here would introduce unrelated hardware actions. */
    assert(acpi_find_table("FACP")==images[FADT].raw);
    assert(acpi_find_table("WDAT")==images[WDAT].raw);
    assert(acpi_find_table("WDDT")==images[WDDT].raw);
    assert(acpi_find_table("WDRT")== (order==MISS ? NULL : images[WDRT].raw));
    snapshot("queried");
    phase="madt";
    assert(init_madt() && madt_get_cpu_count()==2 && madt_get_ioapic_count()==1 && madt_reports==1);
    g_cpu_count=madt_get_cpu_count();
    uint32_t ids[2]={0};
    assert(madt_get_cpu_apic_ids(ids,2)==2);
    for(unsigned i=0;i<2;++i) {
        assert(ids[i]==apics[i]);
        g_cpus[i]=(SmpCpuInfo){.slot=i,.apic_id=ids[i]};
    }
    snapshot("madt");
    phase="numa";
    assert(!numa_topology_view() && numa_topology_prepare_boot() && preparations==1);
    assert(!numa_topology_view() && numa_topology_publish_boot());
    const numa_plan_t *p=numa_topology_view();
    verify_and_report(p);
    snapshot("published");
    phase="shell";
    acpi_list_tables();
    assert(shell_rows==entries+1 && !strcmp(shell,expected));
    snapshot("shell");
    assert(numa_topology_view()==p);
    verify_and_report(p);
    phase="again";
    unsigned start=tx_bytes, prior_rows=tx_rows;
    acpi_list_tables_debug();
    assert(tx_rows==prior_rows+entries+1 && !strcmp(tx+start,expected));
    verify_directory();
    snapshot("again");
    assert(!locked && !lock_count && !addr_checks && acquisitions-releases==entries+3);
    printf("DONE %u %u %u %u\n",entries,max_live,lock_count,madt_reports);
    return 0;
}
#endif
