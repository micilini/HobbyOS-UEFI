/* Exercise the real interior predicate with synthetic ordered event operands. */
#include "irq_latency_interior.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(name, expression) do { if (!(expression)) { \
    fprintf(stderr, "TSC_OBSERVER_REJECT %s\n", name); return 1; } } while (0)

int main(void)
{
    irq_latency_interior_point_t point={.tsc=100,.flags=2,.cpu=1,.epoch=1,
        .segment=4,.switches=3,.entries=7,.owner=112,.generation=2,
        .queries=20,.recorder_sequence=40};
    irq_latency_tick_witness_t native={.begin=point,.end=point,
        .sample_begin=110,.counter_end=115,.sample_end=120,.after_clock=130,
        .after_work=140,.sample_ticks=112,.sample_valid=1,.sample_source=4,
        .source_epoch=4,.sequence=1,.outer_sequence=11,.paths=1};
    native.end.tsc=150;native.end.queries=23;native.end.recorder_sequence=42;
    CHECK("native-valid",irq_latency_tick_valid(&native));
    irq_latency_tick_witness_t other=native;
    other.sample_source=2;other.source_epoch=2;
    CHECK("kvm-valid",irq_latency_tick_valid(&other));
    other.sample_source=1;other.source_epoch=1;other.sample_mode=1;other.sample_ticks=999;
    CHECK("hpet-valid",irq_latency_tick_valid(&other));
    static const char *names[]={"failed-source","unknown-source","native-epoch",
        "native-mode","native-retries","native-lower-endpoint","native-upper-endpoint",
        "invalid-sample","interrupted-identity","enabled-endpoint","missing-endpoint"};
    for (unsigned i=0;i<sizeof(names)/sizeof(names[0]);++i) {
        irq_latency_tick_witness_t bad=native;
        if (i==0) bad.sample_source=3;
        if (i==1) bad.sample_source=5;
        if (i==2) bad.source_epoch=2;
        if (i==3) bad.sample_mode=1;
        if (i==4) bad.sample_retries=1;
        if (i==5) bad.sample_ticks=bad.sample_begin;
        if (i==6) bad.sample_ticks=bad.counter_end;
        if (i==7) bad.sample_valid=0;
        if (i==8) ++bad.end.switches;
        if (i==9) bad.end.flags|=512;
        if (i==10) bad.counter_end=0;
        CHECK(names[i],!irq_latency_tick_valid(&bad));
    }
    puts("TSC_OBSERVER PASS positive=3 negative=11 actual_c=irq_latency_tick_valid");
    return 0;
}
