#ifndef HOBBYOS_RCU_TEST_H
#define HOBBYOS_RCU_TEST_H
#ifdef HOBBYOS_SELFTEST
int rcu_test_readers(void);
int rcu_test_stall(void);
int rcu_test_kill(void);
int rcu_test_report(void);
int registry_test_contention(void);
#endif
#endif
