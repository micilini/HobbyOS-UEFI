/* The real boot/controller code; only architectural/reference delivery is hosted. */
#define HOBBYOS_TSC_HOSTED 1
#define HOBBYOS_SELFTEST 1
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../kernel/src/core/tsc_clocksource.c"

void boot_activity_progress(void) {}

SmpCpuInfo g_cpus[HOBBYOS_MAX_CPUS];
uint32_t g_cpu_count=4,g_bsp_apic_id=31;
static _Thread_local unsigned host_cpu;
static _Thread_local bool host_if;
static uint64_t host_ns=1000000;
static uint32_t control,selecting,stop_workers,workers_ready;
static clocksource_id_t host_source=CLOCKSOURCE_HPET;
static uint64_t host_epoch=1;
static int64_t counter_shift[HOBBYOS_MAX_CPUS];
static uint64_t fixed_counter;
static uint32_t repeated_once;
static uint32_t recursive;
static uint32_t delayed_completed;
/* Exact four-CPU brackets from the preserved rejected native boot.
 * Hardware delivery is hosted; qualification and mailbox code are real. */
static unsigned retained_index[4];
static const tsc_reference_t retained_points[4][4] = {
    {
        {.before=2219139601ULL,.after=2219153849ULL,.ticks=632862ULL,.ns=6328620ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=2271405861ULL,.after=2271418801ULL,.ticks=2634537ULL,.ns=26345370ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=2323669793ULL,.after=2323682747ULL,.ticks=4636167ULL,.ns=46361670ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=2375955783ULL,.after=2375968787ULL,.ticks=6638642ULL,.ns=66386420ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
    },
    {
        {.before=2718160578ULL,.after=2718192356ULL,.ticks=19745024ULL,.ns=197450240ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=2770579530ULL,.after=2770613116ULL,.ticks=21752635ULL,.ns=217526350ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=2822851193ULL,.after=2822862579ULL,.ticks=23754003ULL,.ns=237540030ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=2875137991ULL,.after=2875149575ULL,.ticks=25756513ULL,.ns=257565130ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
    },
    {
        {.before=3207782604ULL,.after=3207814400ULL,.ticks=38496814ULL,.ns=384968140ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=3260150428ULL,.after=3260179188ULL,.ticks=40502331ULL,.ns=405023310ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=3312542368ULL,.after=3312571054ULL,.ticks=42508851ULL,.ns=425088510ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=3364995698ULL,.after=3365057516ULL,.ticks=44518820ULL,.ns=445188200ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
    },
    {
        {.before=3706627986ULL,.after=3706660368ULL,.ticks=57601835ULL,.ns=576018350ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=3758977544ULL,.after=3759008142ULL,.ticks=59606692ULL,.ns=596066920ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=3811316678ULL,.after=3811346872ULL,.ticks=61611190ULL,.ns=616111900ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
        {.before=3863669670ULL,.after=3863700266ULL,.ticks=63616231ULL,.ns=636162310ULL,.period_fs=10000000ULL,.mode=1,.retries=0,.valid=1},
    },
};

cpu_slot_t smp_bsp_cpu_slot(void) {return 2;}
bool cpu_local_current_slot(cpu_slot_t *out) {*out=host_cpu;return host_cpu<g_cpu_count;}
bool cpu_local_arch_id(uint32_t *out) {*out=g_cpus[host_cpu].apic_id;return control!=15;}
bool irq_is_enabled(void) {return host_if;}
clocksource_id_t clocksource_current(void) {return __atomic_load_n(&host_source,__ATOMIC_ACQUIRE);}
uint64_t clocksource_epoch(void) {return __atomic_load_n(&host_epoch,__ATOMIC_ACQUIRE);}
bool clocksource_read_local(cpu_slot_t slot,clocksource_sample_t *out)
{return tsc_clocksource_read_local(slot,out);}
void clocksource_invalidate(void) {__atomic_store_n(&host_source,CLOCKSOURCE_FAILED,__ATOMIC_RELEASE);host_epoch=5;}
bool cpu_read_msr_safe(uint32_t msr,uint64_t *value)
{
    assert(msr==TSC_ADJUST_MSR);
    if(control==10)return false;
    *value=control==11 && g_tsc_cpu[host_cpu].capability.adjust_read ? 19 : 17;
    return true;
}

bool cpu_get_cpuid_count(uint32_t leaf,uint32_t subleaf,uint32_t *a,uint32_t *b,uint32_t *c,uint32_t *d)
{
    assert(subleaf==0);*a=*b=*c=*d=0;
    switch(leaf) {
    case 0:*a=control==1 ? 0 : 0x16;*b=control==2 ? 0 : 0x756e6547;*c=0x6c65746e;*d=0x49656e69;break;
    case 1:*d=(1u<<4)|(1u<<5)|(1u<<26);if(control==4)*d&=~(1u<<4);if(control==5)*d&=~(1u<<26);break;
    case 7:*b=2;break;
    case 0x15:*a=2;*b=250;*c=24000000;
        if(control==7 || control==34)*c=0;
        if(control==8){*a=1;*b=*c=UINT32_MAX;}
        if(control==9)*b=260;
        break;
    case 0x16:*a=100;break; /* This tempting specification MHz is deliberately wrong. */
    case 0x80000000:*a=control==6 ? 0x80000001 : 0x80000007;break;
    case 0x80000001:*d=1u<<27;break;
    case 0x80000007:*d=control==3 || (control==16 && host_cpu==3) ? 0 : 1u<<8;break;
    default:return false;
    }
    return true;
}

uint64_t tsc_hosted_counter(void)
{
    if(recursive) {
        recursive=0;clocksource_sample_t sample;
        assert(!tsc_clocksource_read_local(host_cpu,&sample));
    }
    if(repeated_once){repeated_once=0;return g_tsc_cpu[host_cpu].last_counter;}
    if(fixed_counter)return fixed_counter;
    uint64_t ns=__atomic_add_fetch(&host_ns,10,__ATOMIC_RELAXED);
    if(control==34) {
        uint64_t cycles;assert(tsc_muldiv(ns,2611100000ULL,1000000000ULL,false,&cycles));
        return cycles+2202600000ULL;
    }
    return (uint64_t)((int64_t)(ns*3)+counter_shift[host_cpu]);
}
uint64_t hpet_period_fs(void) {return 10000000;}
uint64_t hpet_counter_to_ns(uint64_t ticks) {return ticks*10;}
bool hpet_read_counter_sample(hpet_counter_sample_t *out)
{
    uint64_t ns=__atomic_add_fetch(&host_ns,20,__ATOMIC_RELAXED);
    if(control==12)ns=0;
    *out=(hpet_counter_sample_t){.ticks=ns/10,.mode=1,.valid=control!=13};
    return out->valid;
}
bool hpet_read_counter_tsc_bracket(hpet_counter_sample_t *out,uint64_t *before,uint64_t *after)
{
    if(control==34) {
        assert(host_cpu<4 && retained_index[host_cpu]<4);
        /* The hosted BSP is slot 2; retain the original BSP's earliest
         * bracket there and permute the other complete CPU records. */
        const unsigned recorded_cpu[4]={1,2,0,3};
        const tsc_reference_t *p=&retained_points[recorded_cpu[host_cpu]][retained_index[host_cpu]++];
        host_ns=p->ns;*before=p->before;*after=p->after;
        *out=(hpet_counter_sample_t){.ticks=p->ticks,.mode=p->mode,.retries=p->retries,.valid=p->valid};
        return true;
    }
    *before=tsc_hosted_counter();bool valid=hpet_read_counter_sample(out);
    *after=tsc_hosted_counter();
    if(control==31 && clocksource_current()==CLOCKSOURCE_TSC)*after+=UINT64_C(600000000);
    return valid;
}
bool hpet_read_clock_sample(hpet_clock_sample_t *out)
{
    uint64_t step=__atomic_load_n(&selecting,__ATOMIC_RELAXED) ? 100 : 1000000;
    if(control==33 && selecting) {
        unsigned completed=0;
        for(unsigned cpu=0;cpu<g_cpu_count;++cpu)
            for(unsigned round=0;round<TSC_SYNC_ROUNDS;++round)
                completed+=g_tsc_cpu[cpu].exchange[round].bsp_receive!=0;
        /* Delay between completed exchanges, outside either measured RTT.
         * This isolates aging through later CPUs without changing offsets. */
        if(completed!=delayed_completed) {
            delayed_completed=completed;step+=2000000;
        }
    }
    uint64_t ns=__atomic_add_fetch(&host_ns,step,__ATOMIC_RELAXED);
    if(selecting)sched_yield();
    *out=(hpet_clock_sample_t){.ticks=ns/10,.ns=ns,.mode=1,.valid=1};
    return true;
}
void hpet_counter_stats_snapshot(hpet_counter_stats_t *out)
{
    *out=(hpet_counter_stats_t){.counter_width_bits=control==14 ? 32 : 64,
        .read_mode=control==14 ? HPET_COUNTER_READ_EXTENDED32 : HPET_COUNTER_READ_SPLIT64_STABLE};
}
int ksnprintf(char *out,size_t size,const char *format,...)
{
    va_list args;va_start(args,format);int n=vsnprintf(out,size,format,args);va_end(args);
    assert(n>0 && (size_t)n<size);return n;
}
void serial_write_all(const char *text) {assert(text && strlen(text)<1536);}

static void *worker(void *argument)
{
    host_cpu=(unsigned)(uintptr_t)argument;
    __atomic_add_fetch(&workers_ready,1,__ATOMIC_RELEASE);
    while(!__atomic_load_n(&stop_workers,__ATOMIC_ACQUIRE)) {
        tsc_clocksource_boot_poll(host_cpu);sched_yield();
    }
    return NULL;
}

static void run(unsigned scenario)
{
    control=scenario;
    for(unsigned i=0;i<g_cpu_count;++i)g_cpus[i]=(SmpCpuInfo){.slot=i,.apic_id=7+12*i};
    host_cpu=2;tsc_clocksource_prepare_local(2);
    for(unsigned i=0;i<g_cpu_count;++i)if(i!=2) {
        host_cpu=i;tsc_clocksource_prepare_local(i);
    }
    bool unsupported=(scenario>=1 && scenario<=6) || (scenario>=8 && scenario<=16);
    if(unsupported) {
        assert(g_tsc_cpu[scenario==16 ? 3 : 2].status!=TSC_PREPARED);
        host_cpu=2;assert(!tsc_clocksource_select());
        assert(clocksource_current()==CLOCKSOURCE_HPET && clocksource_epoch()==1);
        tsc_clocksource_report();return;
    }
    for(unsigned i=0;i<g_cpu_count;++i)assert(g_tsc_cpu[i].status==TSC_PREPARED);
    host_cpu=0;assert(!tsc_clocksource_select() && !g_tsc_decided);host_cpu=2;
    pthread_t threads[3];unsigned index=0;
    if(scenario==17)counter_shift[3]=3000000;
    if(scenario==18)g_tsc_cpu[3].acknowledged=8;
    for(unsigned i=0;i<g_cpu_count;++i)if(i!=2)
        assert(!pthread_create(&threads[index++],NULL,worker,(void *)(uintptr_t)i));
    while(__atomic_load_n(&workers_ready,__ATOMIC_ACQUIRE)!=3)sched_yield();
    host_cpu=2;__atomic_store_n(&selecting,1,__ATOMIC_RELEASE);
    bool selected=tsc_clocksource_select();
    __atomic_store_n(&stop_workers,1,__ATOMIC_RELEASE);
    for(unsigned i=0;i<3;++i)assert(!pthread_join(threads[i],NULL));
    tsc_clocksource_report();
    if(scenario==17 || scenario==18) {assert(!selected && !g_tsc_qualified);return;}
    if(scenario==34) {
        assert(selected && g_tsc_conversion.frequency==2610665767ULL);
        for(unsigned cpu=0;cpu<4;++cpu) {
            assert(retained_index[cpu]==4);
            for(unsigned j=1;j<4;++j) {
                uint64_t lo,hi;
                assert(tsc_frequency_interval(&retained_points[cpu][j-1],&retained_points[cpu][j],&lo,&hi));
                assert(tsc_rate_contains(lo,hi,g_tsc_conversion.frequency));
            }
        }
        return;
    }
    assert(selected && g_tsc_conversion.frequency>=2999999000ULL &&
           g_tsc_conversion.frequency<=3000001000ULL);
    host_source=CLOCKSOURCE_TSC;host_epoch=4;
    assert(!tsc_clocksource_select());
    tsc_conversion_t saved=g_tsc_conversion;
    tsc_clocksource_prepare_local(2);
    assert(!memcmp(&saved,&g_tsc_conversion,sizeof(saved)));
    for(unsigned i=0;i<g_cpu_count;++i) {
        host_cpu=i;clocksource_sample_t sample;
        assert(tsc_clocksource_read_local(i,&sample));
        assert(sample.source==CLOCKSOURCE_TSC && sample.cpu==i && sample.epoch==4 && !sample.retries);
    }
    host_cpu=2;
    clocksource_sample_t sample,unchanged;memset(&sample,0xc3,sizeof(sample));unchanged=sample;
    if(scenario==32) {
        repeated_once=1;assert(tsc_clocksource_read_local(2,&sample));
        assert(sample.counter>g_tsc_cpu[2].points[3].after && clocksource_current()==CLOCKSOURCE_TSC);return;
    }
    if(scenario==19)fixed_counter=g_tsc_cpu[2].last_counter;
    if(scenario==20)fixed_counter=g_tsc_cpu[2].last_counter-1;
    if(scenario==21)recursive=1;
    if(scenario==22)g_tsc_cpu[2].reads=UINT64_MAX;
    if(scenario==23)counter_shift[2]=3000000000ULL;
    if(scenario==24)g_tsc_conversion.multiplier^=1;
    if(scenario==25)host_cpu=1;
    if(scenario>=19 && scenario<=25) {
        assert(!tsc_clocksource_read_local(2,&sample));
        assert(!memcmp(&sample,&unchanged,sizeof(sample)) && clocksource_current()==CLOCKSOURCE_FAILED && host_epoch==5);
        assert(!tsc_clocksource_read_local(2,&sample));return;
    }
    __atomic_add_fetch(&host_ns,1100000000ULL,__ATOMIC_RELAXED);
    if(scenario==31) {
        assert(!tsc_clocksource_read_local(2,&sample));
        assert(g_tsc_cpu[2].reference_count==4 && g_tsc_cpu[2].reason==TSC_REASON_RUNTIME_REFERENCE);
        assert(!memcmp(&sample,&unchanged,sizeof(sample)));return;
    }
    assert(tsc_clocksource_read_local(2,&sample) && g_tsc_cpu[2].references==1);
    assert(g_tsc_cpu[2].reference_result[0]==TSC_REFERENCE_ACCEPTED);
    if(scenario>=26 && scenario<=29) {
        tsc_diagnostic_t snapshot;uint32_t reason=0;
        assert(tsc_clocksource_fault(2,scenario-25,&reason,&snapshot));
        assert(reason==(scenario==26 ? TSC_REASON_COUNTER : scenario==27 ? TSC_REASON_STATE :
                       scenario==28 ? TSC_REASON_REENTRY : TSC_REASON_RUNTIME_REFERENCE));
        if(scenario==29)assert(snapshot.count==1 && (snapshot.result[0]==TSC_REFERENCE_MISMATCH || snapshot.result[0]==TSC_REFERENCE_INVALID));
        return;
    }
    if(scenario==30) {
        __atomic_add_fetch(&host_ns,UINT64_C(5000000000),__ATOMIC_RELAXED);
        assert(tsc_clocksource_read_local(2,&sample) && g_tsc_cpu[2].references==2);
        assert(g_tsc_cpu[2].reference_result[0]==TSC_REFERENCE_ACCEPTED);
    }
    assert(tsc_clocksource_global_floor(1,100001));
    assert(!tsc_clocksource_global_floor(1,100002));
    host_if=true;assert(!tsc_clocksource_read_local(2,&sample));
    assert(!tsc_clocksource_read_local(HOBBYOS_MAX_CPUS,&sample));
}

int main(void)
{
    for(unsigned i=0;i<35;++i) {
        pid_t child=fork();assert(child>=0);
        if(!child){run(i);_exit(0);}
        int status;assert(waitpid(child,&status,0)==child);
        if(!WIFEXITED(status) || WEXITSTATUS(status)) {fprintf(stderr,"TSC_CONTROLLER scenario=%u status=%d\n",i,status);return 1;}
    }
    puts("TSC_CONTROLLER PASS scenarios=35 actual_mailbox_threads=3 bsp=2 native_msr_writes=0 privileged_boundaries=HOSTED");
    return 0;
}
