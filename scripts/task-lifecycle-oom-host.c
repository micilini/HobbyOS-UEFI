/* Keep the actual static shell handler in its own translation unit. */
#ifndef SYNC_TEST_SOURCE
#define SYNC_TEST_SOURCE "../kernel/src/shell/commands/cmd_synctest.c"
#endif
#include SYNC_TEST_SOURCE

void console_write_debug(const char *text) { (void)text; }
int lifecycle_host_oom(void) { return run_oom(); }
bool lifecycle_host_oom_pending(const timer_stats_t *before, const timer_stats_t *after)
{
    return oom_pending_conserved(before, after);
}
