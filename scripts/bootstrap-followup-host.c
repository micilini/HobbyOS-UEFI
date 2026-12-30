/* Actual lifetime C and the extracted, otherwise unchanged BSP followup block.
 * Hardware polling, delivery and the peer's ONLINE publication are explicit
 * deterministic seams. This fixture makes no concurrency or timing claim. */
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/memory/bootstrap_memory.h"
#include "../kernel/src/memory/physical_layout.h"
#include "../kernel/src/smp/smp_topology.h"
#include "../kernel/src/smp/smp_boot.h"
#include "../kernel/src/apic/lapic_delivery.h"
#include "../kernel/src/cpu/control_policy_bits.h"

static bootstrap_lifetime_t g_bootstrap_life;
static SmpCpuInfo subject;
static volatile uint32_t status_word;
static uint64_t request_generation;
static unsigned scenario, polls, sends;
static bool timeout_report;
static const char *panic_reason;
static jmp_buf panic_target;

#include BOOTSTRAP_LIFETIME_SOURCE

static void host_poll(void)
{
    ++polls;
    if (polls==7 && scenario!=7) {
        if (scenario==3)
            __atomic_store_n(&g_bootstrap_life.cpus[1].completed,1,__ATOMIC_RELEASE);
        subject.state=scenario==13 ? CPU_STATE_FAILED : CPU_STATE_ONLINE;
    }
}
static void __attribute__((unused)) boot_activity_progress(void) {}
static lapic_delivery_result_t lapic_send_sipi(uint32_t id, uint32_t vector)
{
    assert(id==subject.apic_id && vector==8);
    ++sends;
    return scenario==8 ? LAPIC_DELIVERY_WRITE_FAILED : LAPIC_DELIVERY_SUBMITTED;
}
static _Noreturn void kpanic(const char *reason)
{
    panic_reason=reason;
    longjmp(panic_target,1);
}
static void serial_write_all(const char *text)
{
    if (strstr(text,"AP_BOOT_TIMEOUT")) timeout_report=true;
}
static void smp_print_dec(uint32_t value) { assert(value==subject.apic_id); }
static int ksnprintf(char *buffer, size_t bytes, const char *format, ...)
{
    (void)format;
    assert(bytes>=2);
    buffer[0]='x'; buffer[1]=0;
    return 1;
}

#include BOOTSTRAP_CALLER_SOURCE

int main(int argc, char **argv)
{
    assert(argc==2);
    scenario=(unsigned)strtoul(argv[1],NULL,10);
    assert(scenario<14);
    const uint32_t ids[]={0,2};
#ifdef HOBBYOS_BOOTSTRAP_LEGACY_MASK
    assert(bootstrap_lifetime_begin(&g_bootstrap_life,9,0x10000,0x120000,2,ids,2));
#else
    smp_mask_t mask={0};
    assert(smp_add(&mask,1));
    assert(bootstrap_lifetime_begin(&g_bootstrap_life,9,0x10000,0x120000,&mask,ids,2));
#endif
    subject=(SmpCpuInfo){.slot=1,.apic_id=2,.state=CPU_STATE_STARTING};
    status_word=CPU_BOOT_APPLIED;
    request_generation=9;
    if (scenario!=0) assert(bootstrap_lifetime_start(&g_bootstrap_life,1,2,9));
    bool departed=scenario==2 || scenario==3 || scenario==6 || scenario==7 ||
                  scenario==10 || scenario==11 || scenario==12 || scenario==13;
    if (departed) {
        bootstrap_departure_t d={.previous_root=0x10000,.root=0x120000,
            .rsp=RAM_DIRECT_BASE+0x303f00,.gdtr=RAM_DIRECT_BASE+0x310000,
            .idtr=KERNEL_IMAGE_OFFSET+0x204000,.tss=RAM_DIRECT_BASE+0x320000,
            .ist1=RAM_DIRECT_BASE+0x348000,.ist2=RAM_DIRECT_BASE+0x358000,
            .ist3=RAM_DIRECT_BASE+0x368000,.stack_first=RAM_DIRECT_BASE+0x300000,
            .stack_bytes=16384,.generation=9,.apic_id=2,.slot=1,.cs=8,.tr=0x28};
        assert(bootstrap_lifetime_depart(&g_bootstrap_life,&d));
        assert(!bootstrap_lifetime_retry(&g_bootstrap_life,1,2,9));
    }
    if (scenario==3) {
        /* Model the publication gap after the real departure claim. */
        g_bootstrap_life.cpus[1].completed=0;
        assert(!bootstrap_lifetime_seal(&g_bootstrap_life,0x120000));
    }
    if (scenario==4) request_generation=8;
    if (scenario==5) subject.apic_id=4;
    if (scenario==6) assert(bootstrap_lifetime_seal(&g_bootstrap_life,0x120000));
    if (scenario==9) {
        g_bootstrap_life.cpus[1].started=0;
        g_bootstrap_life.cpus[1].completed=1;
    }
    if (scenario==10) g_bootstrap_life.cpus[1].completed=2;
    if (scenario==11) subject.state=CPU_STATE_FAILED;
    if (scenario==12) status_word=CPU_BOOT_APPLIED+1;
    volatile bool online=false;
    if (!setjmp(panic_target)) online=actual_followup();
    bool invalid=scenario==0 || scenario==4 || scenario==5 || scenario==6 ||
                 scenario==8 || scenario==9 || scenario==10;
    assert((panic_reason!=NULL)==invalid);
    assert(sends==(unsigned)(scenario==1 || scenario==8));
    if (invalid || scenario==11 || scenario==12) {
        assert(!online && polls==0 && !timeout_report);
    } else if (scenario==7 || scenario==13) {
        assert(!online && subject.state==CPU_STATE_FAILED && timeout_report);
        assert(polls==(scenario==7 ? 10000000u : 7u));
    } else {
        assert(online && subject.state==CPU_STATE_ONLINE && polls==7 && !timeout_report);
    }
    if (scenario==2 || scenario==3)
        assert(bootstrap_lifetime_seal(&g_bootstrap_life,0x120000));
    printf("PASS scenario=%u sends=%u polls=%u online=%u panic=%u\n",
           scenario,sends,polls,(unsigned)online,(unsigned)(panic_reason!=NULL));
    return 0;
}
