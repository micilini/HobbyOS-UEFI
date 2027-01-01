#ifndef HOBBYOS_TASKMAN_COST_H
#define HOBBYOS_TASKMAN_COST_H
#ifdef HOBBYOS_SELFTEST
#include "cmd_taskman.h"
bool taskman_cost_command(const char *mode);
void taskman_cost_begin_frame(void);
void taskman_cost_collect(bool start);
void taskman_cost_selection(input_event_t e);
bool taskman_cost_end_frame(const taskman_model_t *model, bool rendered,
                            uint64_t samples, uint64_t next_ms);
#endif
#endif
