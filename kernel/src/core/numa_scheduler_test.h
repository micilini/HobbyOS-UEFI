#ifndef HOBBYOS_NUMA_SCHEDULER_TEST_H
#define HOBBYOS_NUMA_SCHEDULER_TEST_H
#include <stdbool.h>
#include <stdint.h>
bool scheduler_numa_test_equivalent(uint32_t anchor,uint32_t a,uint32_t b,uint32_t *level);
int scheduler_numa_test_run(void);
#endif
