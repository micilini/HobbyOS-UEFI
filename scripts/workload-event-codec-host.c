/* Exercise the actual post-window encoder; these are serialization fixtures,
 * not workload samples and never qualify physical performance. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#ifndef WORKLOAD_ACTUAL_SOURCE
#define WORKLOAD_ACTUAL_SOURCE "../kernel/src/shell/commands/cmd_concurrency.c"
#endif
#include WORKLOAD_ACTUAL_SOURCE

static concurrency_event_t cases[37];
int main(void)
{
    uint64_t value = UINT64_C(0x8102030405060708);
    for (unsigned i = 0; i < 37; ++i) {
        uint64_t fields[9];
        for (unsigned j = 0; j < 9; ++j) {
            value ^= value << 13; value ^= value >> 7; value ^= value << 17;
            fields[j] = i == 0 ? 0 : i == 1 ? UINT64_MAX : value;
        }
        cases[i] = (concurrency_event_t){.kind=fields[0], .id=fields[1],
            .lifecycle=fields[2], .wait_generation=fields[3], .wake_sequence=fields[4],
            .slot=fields[5], .ns=fields[6], .aux=fields[7], .valid=fields[8]};
        const concurrency_event_t *e = &cases[i];
        printf("EXPECTED %u %u %llu %llu %llu %llu %u %llu %u %u\n", i, e->kind,
            (unsigned long long)e->id, (unsigned long long)e->lifecycle,
            (unsigned long long)e->wait_generation, (unsigned long long)e->wake_sequence,
            e->slot, (unsigned long long)e->ns, e->aux, e->valid);
    }
    char output[640];
    assert(!pack_events(NULL, sizeof(output), cases, 1));
    assert(!pack_events(output, 0, cases, 1));
    assert(!pack_events(output, sizeof(output), NULL, 1));
    assert(!pack_events(output, sizeof(output), cases, 0));
    assert(!pack_events(output, sizeof(output), cases, 5));
    for (unsigned i = 0; i < 37; i += 4) {
        unsigned count = 37-i < 4 ? 37-i : 4;
        assert(pack_events(output, sizeof(output), &cases[i], count));
        size_t length = strlen(output);
        assert(length < sizeof(output));
        char exact[640];
        assert(!pack_events(exact, length, &cases[i], count));
        assert(pack_events(exact, length+1, &cases[i], count));
        assert(!strcmp(output, exact));
        printf("[CONCURRENCY][EVENTSHEX] first=%u count=%u samples=%s\n", i, count, output);
    }
    return 0;
}
