/* Real finite runtime service with the native substituted platform. The line
 * primitive is real C; privileged line operations and fences are causal seams. */
#define main inherited_runtime_main
#define kernel_tlb_execute_local inherited_invalidation_executor
#include "tlb-runtime-host.c"
#undef kernel_tlb_execute_local
#undef main
#include "../kernel/src/cpu/cache_maintenance.h"

static _Thread_local unsigned cache_lines, cache_fences;
static const uint64_t cache_va = UINT64_C(0xffffd00000000000);

void cpu_cache_test_fence(bool completion)
{
    CHECK(!irq_is_enabled());
    CHECK(completion ? cache_fences == 1 && cache_lines == 64 :
                       cache_fences == 0 && cache_lines == 0);
    ++cache_fences;
}
void cpu_cache_test_line(uint64_t va, cpu_cache_method_t method)
{
    CHECK(!irq_is_enabled() && cache_fences == 1);
    CHECK(method == CPU_CACHE_CLFLUSHOPT && va == cache_va + cache_lines * 64u);
    ++cache_lines;
}
bool kernel_tlb_execute_local(const cpu_request_spec_t *spec, cpu_request_sample_t *sample)
{
    CHECK(!irq_is_enabled() && spec->operation == CPU_REQUEST_CACHE_RANGE);
    CHECK(spec->root == 0x1000 && spec->interval.first == cache_va && spec->interval.pages == 1);
    sample->cr3 = 0x1000;
    if (current_slot == bad_slot) return false;
    if (late && current_slot == 3) {
        __atomic_store_n(&late_entered, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&late_release, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
    }
    cache_lines = cache_fences = 0;
    cpu_cache_capability_t capability = {64, CPU_CACHE_CLFLUSHOPT};
    bool ok = cpu_cache_execute(spec->interval.first, 4096, &capability, &capability);
    CHECK(ok && cache_lines == 64 && cache_fences == 2);
    __atomic_add_fetch(&executions[current_slot], 1, __ATOMIC_RELEASE);
    return ok;
}
static cpu_request_result_t range_request(uint64_t va)
{
    tlb_interval_t interval;
    CHECK(tlb_interval_normalize(va, 4096, &interval));
    return cpu_request_mapping_run(CPU_REQUEST_CACHE_RANGE, &interval);
}
static void cache_case(unsigned which)
{
    initialize(4);
    if (which == 1) { fail_send = 1; virtual_clock = 1; clock_step = 10000; }
    if (which == 2) bad_slot = 3;
    if (which == 3) { skip_slot = 3; virtual_clock = 1; clock_step = 10000; }
    if (which == 4) late = 1;
    if (which == 5) {
        flags = 2; CHECK(range_request(cache_va).status == CPU_REQUEST_CONTEXT); flags = 514;
        depth = 1; CHECK(range_request(cache_va).status == CPU_REQUEST_CONTEXT); depth = 0;
        CHECK(range_request(0x200000).status == CPU_REQUEST_INVALID && !sends);
    }
    cpu_request_result_t result = range_request(cache_va);
    CHECK(irq_is_enabled() && result.generation == 1 && result.requested == 15);
    CHECK(result.notifications == (unsigned)__builtin_popcount(result.sent));
    if (which == 1) CHECK(result.status == CPU_REQUEST_TIMEOUT && result.send_failed == 14 &&
                          result.missing == 14 && result.acknowledged == 1);
    else if (which == 2) CHECK(result.status == CPU_REQUEST_LOCAL_FAILED && result.failed == 8 &&
                               result.acknowledged == 7 && !executions[3]);
    else if (which == 3 || which == 4)
        CHECK(result.status == CPU_REQUEST_TIMEOUT && result.missing == 8 && result.acknowledged == 7);
    else CHECK(result.status == CPU_REQUEST_OK && result.acknowledged == 15 && !result.failed);
    cpu_request_audit_t before, after;
    CHECK(cpu_request_audit_copy(1, &before));
    CHECK(before.mapping && before.spec.operation == CPU_REQUEST_CACHE_RANGE &&
          before.spec.interval.first == cache_va && before.spec.root == 0x1000);
    if (which >= 1 && which <= 4) {
        CHECK(range_request(cache_va).status == CPU_REQUEST_QUARANTINED);
        if (which == 4) {
            CHECK(late_entered && !executions[3]);
            __atomic_store_n(&late_release, 1, __ATOMIC_RELEASE);
            while (!__atomic_load_n(&executions[3], __ATOMIC_ACQUIRE)) sched_yield();
            CHECK(range_request(cache_va).status == CPU_REQUEST_QUARANTINED);
        }
    }
    stop();
    CHECK(cpu_request_audit_copy(1, &after) && !memcmp(&before, &after, sizeof(before)));
    uint64_t admitted, completed;
    CHECK(cpu_request_audit_snapshot(&admitted, &completed) && admitted == 1 && completed == 1);
    for (unsigned slot = 0; slot < 4; ++slot) CHECK(executions[slot] <= 1);
}
int main(void)
{
    for (unsigned which = 0; which < 6; ++which) {
        pid_t child = fork(); CHECK(child >= 0);
        /* Normal exit also runs sanitizer finalizers in each forked case. */
        if (!child) { cache_case(which); exit(0); }
        int status; CHECK(waitpid(child, &status, 0) == child);
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    puts("DEVICE_CACHE_RUNTIME_HOST status=PASS cases=6 privileged_operations=SUBSTITUTED schedules=CONCURRENT");
    return 0;
}
