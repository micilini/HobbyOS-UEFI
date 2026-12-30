#ifndef HOBBYOS_TEST_RCU_RUNTIME_H
#define HOBBYOS_TEST_RCU_RUNTIME_H
#include "../kernel/src/core/rcu_internal.h"
bool rcu_host_boot(unsigned participants);
void rcu_host_except(unsigned slot);
void rcu_host_drain(void);
#endif
