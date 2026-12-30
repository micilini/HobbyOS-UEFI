/* Layout only: real private definitions, discarded privileged functions. */
#include <stddef.h>
#include <stdio.h>
#include "../kernel/src/core/tsc_clocksource.c"
#define FIELD(type,name) printf("\"" #name "\":[%zu,%zu],",offsetof(type,name),sizeof(((type *)0)->name))
int main(void)
{
    printf("{\"schema\":1,\"maximum_cpus\":%u,\"cpu\":{",HOBBYOS_MAX_CPUS);
    FIELD(tsc_cpu_t,status);FIELD(tsc_cpu_t,reason);FIELD(tsc_cpu_t,busy);
    FIELD(tsc_cpu_t,capability);FIELD(tsc_cpu_t,last_counter);FIELD(tsc_cpu_t,last_ns);
    FIELD(tsc_cpu_t,last_reference_ns);FIELD(tsc_cpu_t,reads);FIELD(tsc_cpu_t,references);
    FIELD(tsc_cpu_t,reference_count);FIELD(tsc_cpu_t,reference_result);
    FIELD(tsc_cpu_t,previous_reference);FIELD(tsc_cpu_t,reference);
#if defined(HOBBYOS_SELFTEST)
    FIELD(tsc_cpu_t,diagnostic_previous);
#endif
    printf("\"size\":%zu},\"capability\":{",sizeof(tsc_cpu_t));
    FIELD(tsc_capability_t,apic);FIELD(tsc_capability_t,invariant_d);
    printf("\"size\":%zu},\"conversion\":{",sizeof(tsc_capability_t));
    FIELD(tsc_conversion_t,frequency);FIELD(tsc_conversion_t,multiplier);
    FIELD(tsc_conversion_t,origin_counter);FIELD(tsc_conversion_t,origin_ns);
    printf("\"size\":%zu},\"reference\":{",sizeof(tsc_conversion_t));
    FIELD(tsc_reference_t,before);FIELD(tsc_reference_t,after);FIELD(tsc_reference_t,ns);
    FIELD(tsc_reference_t,ticks);FIELD(tsc_reference_t,period_fs);
    FIELD(tsc_reference_t,retries);FIELD(tsc_reference_t,mode);FIELD(tsc_reference_t,valid);
    printf("\"size\":%zu},\"sample\":{",sizeof(tsc_reference_t));
    FIELD(clocksource_sample_t,counter);FIELD(clocksource_sample_t,ns);FIELD(clocksource_sample_t,epoch);
    FIELD(clocksource_sample_t,cpu);FIELD(clocksource_sample_t,retries);FIELD(clocksource_sample_t,source);
    printf("\"size\":%zu}",sizeof(clocksource_sample_t));
#if defined(HOBBYOS_SELFTEST)
    printf(",\"fault\":{");
    FIELD(tsc_fault_record_t,state);FIELD(tsc_fault_record_t,kind);FIELD(tsc_fault_record_t,slot);
    FIELD(tsc_fault_record_t,apic);FIELD(tsc_fault_record_t,reason);FIELD(tsc_fault_record_t,first);
    FIELD(tsc_fault_record_t,second);FIELD(tsc_fault_record_t,before_source);FIELD(tsc_fault_record_t,before_epoch);
    FIELD(tsc_fault_record_t,original);FIELD(tsc_fault_record_t,sample);
    printf("\"size\":%zu}",sizeof(tsc_fault_record_t));
#endif
    printf("}\n");
}
