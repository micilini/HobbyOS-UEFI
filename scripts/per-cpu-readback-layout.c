/* Generate debugger offsets from the actual x86_64 C definitions. */
#include <stdio.h>
#include "../kernel/src/smp/cpu_local.h"
int main(void)
{
    _Static_assert(sizeof(void *) == 8, "readback requires x86_64 pointers");
    printf("{\"area_size\":%zu,\"self\":%zu,\"bound\":%zu,"
           "\"cpu_size\":%zu,\"state\":%zu,\"apic\":%zu,"
           "\"pointer_size\":%zu,\"word_size\":%zu}\n",
        sizeof(cpu_local_t), offsetof(cpu_local_t, self), offsetof(cpu_local_t, bound),
        sizeof(SmpCpuInfo), offsetof(SmpCpuInfo, state), offsetof(SmpCpuInfo, apic_id),
        sizeof(void *), sizeof(uint32_t));
    return 0;
}
