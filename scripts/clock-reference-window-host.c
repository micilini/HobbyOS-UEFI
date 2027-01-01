/* Two consecutive runtime comparisons with a controlled HPET read position.
 * No wall-clock sleeps. The real pvclock page interpolation, qualification,
 * reference controller and public clock read run in each child. */
#include "../kernel/src/timer/hpet.h"
static void sample_window(hpet_clock_sample_t *point);
#define CLOCK_REFERENCE_WINDOW_HOST 1
#define main clocksource_suite_main
#include "clocksource-host.c"
#undef main

static uint64_t width, crossing;
static unsigned wide, delayed, fault, recorded, groups;
static unsigned outcomes[8];
static pvclock_reference_t predecessor;

static void sample_window(hpet_clock_sample_t *point)
{
    if (wide) {
        --wide;
        assert(width>=tsc_step && crossing<=width);
        point->ns+=crossing;
        point->ticks=point->ns/10;
        host_time+=width-tsc_step;
    } else if (delayed) {
        --delayed;
        host_time+=30000000;
    } else if (fault==1) {
        point->ns+=20000000;
        point->ticks=point->ns/10;
    } else if (fault==2) {
        point->valid=false;
    }
}
uint64_t concurrency_measurement_reference_begin(uint32_t slot)
{
    assert(slot==1 && groups<2);
    predecessor=g_source_cpu[slot].previous_reference;
    return ++groups;
}
void concurrency_measurement_reference_record(uint64_t token, uint32_t attempt,
    pvclock_reference_status_t outcome, const pvclock_reference_t *previous,
    const pvclock_reference_t *current)
{
    assert(token==groups && attempt==recorded+1 && attempt<=4 && current);
    assert(previous->before.tsc==predecessor.before.tsc &&
           previous->after.ns==predecessor.after.ns && previous->ticks==predecessor.ticks);
    outcomes[recorded++]=outcome;
}
void concurrency_measurement_reference_end(uint64_t token)
{
    assert(token==groups && recorded && recorded<=4);
}
void concurrency_measurement_native_reference_record(uint64_t token, uint32_t attempt,
    tsc_reference_result_t outcome, uint64_t frequency,
    const tsc_reference_t *previous, const tsc_reference_t *current)
{
    (void)token; (void)attempt; (void)outcome; (void)frequency; (void)previous; (void)current;
    abort();
}

static void period(const char *expected, bool accepted)
{
    source_cpu_t *cpu=&g_source_cpu[1];
    unsigned hp=hpet_reads;
    uint64_t value=17, old=cpu->last_reference_ns, reads=cpu->reads;
    host_time+=UINT64_C(1000000000);
    host_flags=514;
    recorded=0;
    bool ok=clock_monotonic_read_ns(&value);
    assert(ok==accepted && host_flags==514 && recorded==strlen(expected));
    assert(hpet_reads==hp+recorded && cpu->references==groups && !cpu->busy);
    for(unsigned i=0;i<recorded;++i)
        assert(outcomes[i]==(unsigned)(expected[i]-'0'));
    assert(cpu->reads==reads+ok);
    if (ok) {
        assert(value>17 && clocksource_current()==CLOCKSOURCE_KVM && clocksource_epoch()==2);
        assert(cpu->last_reference_ns>old && cpu->previous_reference.after.ns==cpu->last_reference_ns);
        assert(pvclock_reference_drift(&predecessor,&cpu->previous_reference));
    } else {
        assert(value==17 && clocksource_current()==CLOCKSOURCE_FAILED && clocksource_epoch()==3);
        assert(cpu->last_reference_ns==old && cpu->reason==SOURCE_REASON_REFERENCE);
    }
}

static void run(unsigned test)
{
    setup();
    assert(clocksource_current()==CLOCKSOURCE_KVM && hpet_reads==8);
    host_cpu=1;
    tsc_step=50000;
    uint64_t epoch_start=g_source_cpu[1].last_reference_ns;
    int64_t offset=g_source_offset;
    width=10550000; crossing=10022500; wide=1;
#ifdef OBSERVE_OLD_REFERENCE
    assert(test==0);
    period("1",true);
    period("2222",false);
#else
    switch(test) {
    case 0: period("61",true);period("1",true);break;
    case 1: width=5000000;crossing=2500000;period("1",true);break;
    case 2: width=5000010;crossing=2500000;period("61",true);break;
    case 3: width=8000000;crossing=4000000;wide=4;period("6661",true);break;
    case 4: fault=1;period("63",false);break;
    case 5: fault=2;period("64",false);break;
    case 6: delayed=3;period("6222",false);break;
    case 7: wide=0;delayed=4;period("2222",false);break;
    case 8: wide=0;delayed=1;period("21",true);period("1",true);break;
    case 9: wide=0;fault=1;period("3",false);break;
    case 10: width=10120000;crossing=10018800;period("61",true);period("1",true);break;
    default: abort();
    }
#endif
    assert(offset==g_source_offset);
    if (!test) {
        assert(g_source_cpu[1].maximum_reference_ns==10550000);
        assert(g_source_cpu[1].maximum_reference_previous.after.ns==epoch_start);
    }
}

int main(void)
{
#ifdef OBSERVE_OLD_REFERENCE
    const unsigned cases=1;
#else
    const unsigned cases=11;
#endif
    for(unsigned i=0;i<cases;++i) {
        pid_t child=fork();
        assert(child>=0);
        if(!child) {run(i);_exit(0);}
        int status;
        assert(waitpid(child,&status,0)==child);
        if (!WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr,"reference case %u failed\n",i);
            return 1;
        }
    }
    printf("%s cases=%u\n",cases==1?"REPRODUCED_REFERENCE_LOSS":"PASS_REFERENCE_WINDOWS",cases);
    return 0;
}
