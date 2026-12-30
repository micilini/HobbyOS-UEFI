#ifndef HOBBYOS_SCHEDULER_REGISTRY_TEST_H
#define HOBBYOS_SCHEDULER_REGISTRY_TEST_H
/* Linked only by the laboratory build role. */
int scheduler_registry_test_run(void);
int scheduler_registry_test_fault(void);
int scheduler_registry_test_state_run(void);
int scheduler_registry_test_state_fault(const char *kind);
#endif
