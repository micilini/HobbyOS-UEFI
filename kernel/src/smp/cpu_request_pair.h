#ifndef HOBBYOS_CPU_REQUEST_PAIR_H
#define HOBBYOS_CPU_REQUEST_PAIR_H

#include <stdbool.h>
#include <stdint.h>

/* Laboratory storage owned by one fixture invocation. The two synchronous
 * callers retain storage until both requests and the fixture workers finish. */
typedef struct {
    uint64_t state;
    uint64_t owner_generation;
    uint64_t completed_generation[2];
    uint32_t completed_spins[2];
} cpu_request_pair_t;

typedef struct {
    uint32_t epoch, owner, contender;
    uint64_t owner_generation, completed_generation[2];
    uint32_t completed_spins[2];
} cpu_request_pair_snapshot_t;

typedef enum {
    CPU_REQUEST_PAIR_INVALID,
    CPU_REQUEST_PAIR_OWNER,
    CPU_REQUEST_PAIR_FOLLOWER
} cpu_request_pair_role_t;

typedef enum {
    CPU_REQUEST_PAIR_REFUSED,
    CPU_REQUEST_PAIR_WAIT,
    CPU_REQUEST_PAIR_READY
} cpu_request_pair_wait_t;

bool cpu_request_pair_prepare(cpu_request_pair_t *pair, uint32_t epoch);
bool cpu_request_pair_enter(cpu_request_pair_t *pair, uint32_t epoch, unsigned member);
cpu_request_pair_role_t cpu_request_pair_acquired(cpu_request_pair_t *pair,
    uint32_t epoch, unsigned member, uint64_t generation);
bool cpu_request_pair_busy(cpu_request_pair_t *pair, uint32_t epoch,
    unsigned member, uint64_t active_generation, uint32_t admission_spins);
cpu_request_pair_wait_t cpu_request_pair_wait(const cpu_request_pair_t *pair,
    uint32_t epoch, unsigned member);
bool cpu_request_pair_complete(cpu_request_pair_t *pair, uint32_t epoch,
    unsigned member, uint64_t generation, uint32_t admission_spins, bool success);
bool cpu_request_pair_close(cpu_request_pair_t *pair, uint32_t epoch,
    cpu_request_pair_snapshot_t *out);

#endif
