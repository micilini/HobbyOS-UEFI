/* The transmitter owns its lock for one call. Count the exact opportunities
 * for a second CPU to insert a stack diagnostic inside a single record. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "cmd_taskman.c"
#include "cmd_taskmantest.c"

static unsigned writes, used, created;
static char wire[512];
static bool quiet;
static uint64_t stamp;
void serial_write_all(const char *s)
{
    assert(s && *s && used+strlen(s)<sizeof(wire));
    ++writes;
    memcpy(wire+used,s,strlen(s)+1);
    used+=strlen(s);
}
void serial_putc_all(char c)
{
    char pair[2]={c,0};
    serial_write_all(pair);
}
static void expect(const char *text)
{
    assert(!strcmp(wire,text) && used==strlen(text));
    printf("%u %s",writes,wire);
    writes=used=0;
    wire[0]=0;
}
void task_cancel_point(void) {assert(0);}
uint64_t clock_monotonic_ns(void) {return ++stamp;}
void timer_sleep(uint64_t ms) {(void)ms;assert(0);}
uint32_t scheduler_reap_zombies(uint64_t grace_ms) {(void)grace_ms;assert(0);return 0;}
bool scheduler_snapshot_task_by_handle(task_handle_t h,task_snapshot_t *out)
{assert(h.id && h.id==h.lifecycle_generation && out);return false;}
void scheduler_test_set_lifecycle_log_quiet(bool v) {assert(v!=quiet);quiet=v;}
task_snapshot_result_t scheduler_snapshot_tasks(task_snapshot_t *out,uint32_t n,uint32_t start)
{
    assert(!out && !n && !start);
    return (task_snapshot_result_t){.registry_generation=1+created,.status=TASK_OBSERVE_OK};
}
bool thread_create_named_with_class_flags_handle(void (*entry)(void *),void *arg,int cls,
    const char *name,uint32_t flags,task_handle_t *out)
{
    assert(entry && name && cls==TASK_CLASS_NORMAL && out);
    if (entry==live_churn_worker)
        assert(arg==&g_live_churn && !quiet && flags==TASK_FLAG_SYSTEM);
    else assert(entry==short_worker && !arg && quiet && flags==TASK_FLAG_KILLABLE);
    ++created;
    *out=(task_handle_t){created,created};
    return true;
}

int main(void)
{
    taskman_ui_context_t c={.auto_exit_target_full_frames=48,.full_frames=48,.nav.page_count=1,
        .model.count=24,.layout.mode=TASKMAN_LAYOUT_WIDE,.max_full_frame_gap_ns=53999999};
    auto_exit_sentinel(&c,true);
    expect("[TASKMAN][AUTO_EXIT] PASS target=48 full_frames=48 fallback_frames=0 mode=WIDE pages=1 captured=24 render_failures=0 modal_scroll=0 shell_exit_scroll=0 max_gap_ms=53\n");
    c.full_frames=c.fallback_frames=c.render_failures=c.modal_scroll_delta=c.shell_exit_scroll_delta=UINT64_MAX;
    c.nav.page_count=c.model.count=c.auto_exit_target_full_frames=UINT32_MAX;
    c.layout.mode=TASKMAN_LAYOUT_TOO_NARROW;
    c.max_full_frame_gap_ns=UINT64_MAX;
    auto_exit_sentinel(&c,false);
    expect("[TASKMAN][AUTO_EXIT] FAIL target=4294967295 full_frames=18446744073709551615 fallback_frames=18446744073709551615 mode=TOO_NARROW pages=4294967295 captured=4294967295 render_failures=18446744073709551615 modal_scroll=18446744073709551615 shell_exit_scroll=18446744073709551615 max_gap_ms=18446744073709\n");
    assert(churn_start(10000));
    expect("[TASKMANTEST][CHURN_LIVE] START rounds=10000\n");
    assert(churn_status(false));
    expect("[TASKMANTEST][CHURN_LIVE] STATUS rounds=10000 completed=0 generation_changes=0 violations=0\n");
    live_churn_worker(&g_live_churn);
    expect("[TASKMANTEST][CHURN_LIVE] COMPLETE rounds=10000 generation_changes=625 violations=0\n");
    assert(created==10001 && !quiet && churn_status(true));
    expect("[TASKMANTEST][CHURN_LIVE] PASS rounds=10000 completed=10000 generation_changes=625 violations=0\n");
    return 0;
}
