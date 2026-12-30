/* Compile cpu_local.c unchanged except its two privileged instruction blocks.
 * The GS loads execute on the host; CR3/GDTR/MSR delivery is a test boundary. */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../../kernel/src/smp/cpu_local.h"
#include "../../kernel/src/memory/gdt.h"
#include "../../kernel/src/cpu/cpu.h"

SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count=3, g_bsp_apic_id=4;
GdtTable g_gdt;
volatile int g_panic_in_progress;
static GdtTable ap_gdt[3];
static unsigned current, online, failed, line_bytes=64, writes;
static bool enabled;
static bool deterministic=true, legacy_available=true, legacy_clflush=true;
static bool amd_vendor, extended_available=true;
static uint32_t l1d=0x40020040u, l1i=0x40020040u;
static uint32_t l2=0x02006040u, l3=0x00408040u;
static uint64_t active_base[3], root=0x123000;
static GdtPtr descriptor;
static uint16_t selector;
static unsigned long original_gs;

static void select_cpu(unsigned cpu)
{
    current=cpu;
    assert(!syscall(SYS_arch_prctl,ARCH_SET_GS,active_base[cpu]));
    descriptor=(GdtPtr){.size=sizeof(GdtTable)-1,
        .offset=(uintptr_t)(cpu==1 ? &g_gdt : &ap_gdt[cpu])};
    selector=GDT_KERNEL_DATA;
}
bool irq_is_enabled(void) { return enabled; }
bool cpu_local_arch_id(uint32_t *id) { *id=g_cpus[current].apic_id;return true; }
bool smp_cpu_slot_from_apic_id(uint32_t id,cpu_slot_t *slot)
{
    for (unsigned i=0;i<g_cpu_count;++i)
        if (g_cpus[i].apic_id==id) { *slot=i;return true; }
    *slot=CPU_SLOT_INVALID;return false;
}
uint32_t smp_online_cpu_count(void) { return online; }
uint32_t smp_failed_cpu_count(void) { return failed; }
uint64_t paging_kernel_root_physical(void) { return 0x123000; }
uint64_t cpu_read_msr(uint32_t msr)
{ assert(msr==CPU_LOCAL_GS_BASE_MSR);return active_base[current]; }
bool cpu_get_cpuid_count(uint32_t leaf,uint32_t sub,uint32_t *a,uint32_t *b,uint32_t *c,uint32_t *d)
{
    *a=*b=*c=*d=0;
    if (leaf==4) {
        *a=deterministic && !sub ? 1 : 0;*b=line_bytes-1;return true;
    }
    if (leaf==0) {
        if (amd_vendor) { *b=0x68747541u;*d=0x69746e65u;*c=0x444d4163u; }
        else { *b=0x756e6547u;*d=0x49656e69u;*c=0x6c65746eu; }
        return true;
    }
    if (leaf==0x80000005u || leaf==0x80000006u) {
        *c=leaf==0x80000005u ? l1d : l2;
        *d=leaf==0x80000005u ? l1i : l3;
        return extended_available;
    }
    assert(leaf==1 && !sub);
    *b=(line_bytes/8)<<8;*d=legacy_clflush ? 1u<<19 : 0;
    return legacy_available;
}
void per_cpu_host_descriptors(GdtPtr *g,uint64_t *r,uint16_t *s)
{ *g=descriptor;*r=root;*s=selector; }
void per_cpu_host_write_gs(uint64_t address)
{
    ++writes;active_base[current]=address;
    assert(!syscall(SYS_arch_prctl,ARCH_SET_GS,address));
}
int ksnprintf(char *buffer,size_t size,const char *format,...)
{
    va_list ap;va_start(ap,format);int n=vsnprintf(buffer,size,format,ap);va_end(ap);return n;
}
void serial_write_all(const char *text) { assert(strstr(text,"[CPU_LOCAL][BIND]")); }
void kpanic(const char *text) { fprintf(stderr,"unexpected binding panic: %s\n",text);abort(); }

int main(void)
{
    assert(!syscall(SYS_arch_prctl,ARCH_GET_GS,&original_gs));
    const uint32_t ids[]={17,4,301};
    for (unsigned i=0;i<3;++i)
        g_cpus[i]=(SmpCpuInfo){.slot=i,.apic_id=ids[i],.is_bsp=i==1,.gdt_ptr=&ap_gdt[i]};
    select_cpu(1);
    assert(cpu_local_gdt_reload_allowed() && !cpu_local_access_ready());
    enabled=true;assert(!cpu_local_prepare());enabled=false;
    assert(cpu_local_prepare() && !cpu_local_prepare());
    assert(!cpu_local_bind(0));
    root=0x321000;assert(!cpu_local_bind(1));root=0x123000;
    ++descriptor.offset;assert(!cpu_local_bind(1));--descriptor.offset;
    selector=0;assert(!cpu_local_bind(1));selector=GDT_KERNEL_DATA;
    line_bytes=256;assert(!cpu_local_bind(1));line_bytes=64;
    active_base[1]=0x1234;assert(!cpu_local_bind(1));active_base[1]=0;
    deterministic=false;legacy_clflush=false;
    assert(!cpu_local_bind(1) && !writes); /* Plausible but undefined EBX. */
    amd_vendor=true;extended_available=false;
    assert(!cpu_local_bind(1) && !writes);extended_available=true;
    l1d=0x40020018u;assert(!cpu_local_bind(1) && !writes);l1d=0x40020040u;
    l1i=0x40020000u;assert(!cpu_local_bind(1) && !writes);l1i=0x40020040u;
    l2=0x02006018u;assert(!cpu_local_bind(1) && !writes);l2=0x02006040u;
    l3=0x00408018u;assert(!cpu_local_bind(1) && !writes);l3=0x00408040u;
    amd_vendor=false;
    legacy_clflush=true;legacy_available=false;
    assert(!cpu_local_bind(1) && !writes);legacy_available=true;
    line_bytes=0;assert(!cpu_local_bind(1) && !writes);
    line_bytes=24;assert(!cpu_local_bind(1) && !writes);
    line_bytes=256;assert(!cpu_local_bind(1) && !writes);
    line_bytes=64;deterministic=true;legacy_clflush=false;
    assert(!writes && cpu_local_bind(1) && writes==1);
    assert(cpu_local_access_ready() && !cpu_local_gdt_reload_allowed());
    assert(!cpu_local_bind(1) && writes==1);
    assert(!cpu_local_publish_runtime());
    select_cpu(0);
    assert(!cpu_local_access_ready()); /* BSP readiness must not release this AP. */
    deterministic=false;legacy_clflush=true; /* Valid legacy geometry is still supported. */
    assert(cpu_local_gdt_reload_allowed() && cpu_local_bind(0));
    deterministic=false;legacy_clflush=false;amd_vendor=true;
    l3=0x00408080u; /* Include the widest cache, independently of CLFSH. */
    select_cpu(2);assert(!cpu_local_access_ready() && cpu_local_bind(2));
    online=3;failed=1;assert(!cpu_local_publish_runtime());failed=0;
    assert(cpu_local_publish_runtime() && !cpu_local_publish_runtime());
    for (unsigned i=0;i<3;++i) {
        select_cpu(i);cpu_slot_t slot;uint64_t base;
        assert(cpu_local_validate_current(&slot,&base) && slot==i);
        assert(cpu_local_current_slot(&slot) && slot==i);
        const cpu_local_t *area=cpu_local_remote(i);
        assert(area==(void *)(uintptr_t)base && area==cpu_local_self_raw());
        assert(area->slot==i && area->apic_id==ids[i] && area->self==area);
        assert(!(base%CPU_LOCAL_ALIGNMENT) && sizeof(*area)==CPU_LOCAL_ALIGNMENT);
        assert(area->cache_line_bytes==(i==2 ? 128u : 64u));
        assert(!area->preempt_count && !area->preempt_active && !area->scheduler &&
               !area->timers && !area->allocator);
        assert(!cpu_local_gdt_reload_allowed());
        uint64_t saved=active_base[i];active_base[i]=active_base[(i+1)%3];
        assert(!cpu_local_validate_current(NULL,NULL));active_base[i]=saved;
        cpu_local_exception_enter();assert(area->exception_depth==1);
        cpu_local_exception_exit();assert(!area->exception_depth);
    }
    assert(!cpu_local_remote(3) && !cpu_local_remote(CPU_SLOT_INVALID));
    assert(!cpu_local_msr_write_allowed(CPU_LOCAL_GS_BASE_MSR));
    assert(!cpu_local_msr_write_allowed(CPU_LOCAL_KERNEL_GS_BASE_MSR));
    assert(cpu_local_msr_write_allowed(0x1b));
    g_panic_in_progress=1;assert(!cpu_local_access_ready());
    assert(!syscall(SYS_arch_prctl,ARCH_SET_GS,original_gs));
    puts("PASS actual binding C: nonzero BSP, sparse APIC IDs, per-CPU readiness, descriptor/root order, guard before mutation, MSR identity, stride and emergency resolver");
    return 0;
}
