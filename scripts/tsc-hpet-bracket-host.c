/* Execute the real HPET split reader; replace only MMIO and ordered TSC. */
#define HOBBYOS_TSC_HOSTED 1
#define HOBBYOS_ARCH_HOST_TEST 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/src/timer/hpet.c"

static unsigned accesses, mode;
static uint64_t counter, low_before, low_after;
static uint32_t registers[128];

uint64_t tsc_hosted_counter(void) { return ++counter; }
void arch_host_mmio_access_point(void)
{
    unsigned position=accesses++%3;
    counter+=position==1 ? 17 : 10000;
    if(position==1) {low_before=counter-17;low_after=counter;registers[HPET_REG_MAIN_COUNTER/4]=42;}
    else registers[HPET_REG_MAIN_COUNTER/4+1]=
        (mode==2 || (mode==1 && accesses<=3)) && position==0 ? 3 : 4;
}
irq_flags_t spin_lock_irqsave(spinlock_t *lock) {(void)lock;abort();}
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t flags) {(void)lock;(void)flags;abort();}

int main(void)
{
    g_hpet_base=(uintptr_t)registers;g_hpet_counter_is_64bit=1;
    for(mode=0;mode<3;++mode) {
        accesses=0;counter=100;uint64_t before=71,after=73;hpet_counter_sample_t sample;
        bool ok=hpet_read_counter_tsc_bracket(&sample,&before,&after);
        if(mode==2) {assert(!ok && !sample.valid && accesses==15 && before==71 && after==73);continue;}
        assert(ok && sample.valid && sample.ticks==((UINT64_C(4)<<32)|42));
        assert(before==low_before && after==low_after+1 && after-before==18);
        assert(accesses==(mode ? 6 : 3) && sample.retries==mode);
    }
    mode=0;accesses=0;counter=100;hpet_counter_sample_t sample;
    assert(hpet_read_counter_sample(&sample) && accesses==3 && counter==20117);
    uint64_t before=71,after=73;g_hpet_counter_is_64bit=0;
    assert(!hpet_read_counter_tsc_bracket(&sample,&before,&after) && accesses==3);
    assert(before==71 && after==73);
    puts("TSC_HPET_BRACKET PASS low-read=bounded high-low-high=preserved retry=observed exhaustion=rejected ordinary-tsc-reads=0");
}
