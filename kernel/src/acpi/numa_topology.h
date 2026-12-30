#ifndef NUMA_TOPOLOGY_H
#define NUMA_TOPOLOGY_H
#include "numa_plan.h"

bool numa_topology_prepare_boot(void);
bool numa_topology_publish_boot(void);
const numa_plan_t *numa_topology_view(void);
bool numa_topology_report(bool raw);
#endif
