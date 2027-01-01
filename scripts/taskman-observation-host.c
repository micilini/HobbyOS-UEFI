/* Exercise the actual model, selection and renderer with deterministic
 * cut results. Real scheduler accounting is checked by test-task-monitor.py. */
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#ifndef TASKMAN_SOURCE
#define TASKMAN_SOURCE "../kernel/src/shell/commands/cmd_taskman.c"
#endif
#include TASKMAN_SOURCE

static unsigned allocated, freed, fail_at, refused, retries, population=3;
static uint64_t time_ns=1000000000u;
static task_affinity_t policy;
static task_handle_t owner={3,7};
static task_snapshot_t records[3]={
    {.id=7,.lifecycle_generation=3,.allowed_count=4},
    {.id=3,.lifecycle_generation=7,.allowed_count=4},
    {.id=5,.lifecycle_generation=5,.allowed_count=4}
};

void *kmalloc(size_t bytes)
{
    if (fail_at && allocated+1==fail_at) return NULL;
    void *block=malloc(bytes);
    assert(block);
    ++allocated;
    return block;
}
void kfree(void *p) {assert(p);++freed;free(p);}
bool scheduler_snapshot_affinity(task_handle_t key, task_affinity_t *out)
{
    if (key.id!=owner.id || key.lifecycle_generation!=owner.lifecycle_generation) return false;
    *out=policy;
    return true;
}
const char *scheduler_task_state_to_string(task_state_t s)
{ return s==TASK_RUNNING ? "RUNNING" : "BLOCKED"; }
const char *scheduler_task_kill_state_to_string(const task_snapshot_t *t)
{ (void)t; return "NO"; }
size_t scheduler_snapshot_workspace_bytes(uint32_t n) {return n*1024u;}

task_snapshot_result_t scheduler_snapshot_buffered(task_snapshot_t *out,uint32_t cap,
    uint32_t offset,void *workspace,size_t bytes)
{
    assert(!offset && (!cap || (workspace && bytes>=scheduler_snapshot_workspace_bytes(cap))));
    if (refused && (cap || refused==2))
        return (task_snapshot_result_t){.status=TASK_OBSERVE_EXHAUSTED};
    if (cap) memcpy(out,records,sizeof(records));
    return (task_snapshot_result_t){.status=TASK_OBSERVE_OK,.attempts=1+(cap && retries==1),
        .registry_generation=1+(cap && retries==2),.sample_time_ns=time_ns,
        .written=cap ? 3 : 0,.total=population};
}

static void exercise_identity(void)
{
    taskman_navigation_t v={0};
    taskman_model_t m={0};
    assert(model_capture(&m) && !m.capture_stale && !m.capture_changed);
    assert(m.tasks[0].id==3 && m.tasks[1].id==5 && m.tasks[2].id==7);
    taskman_navigation_reconcile(&v,m.tasks,3,1);
    assert(v.selected_id==3 && v.selected_generation==7);
    task_snapshot_t a[3]={m.tasks[1],m.tasks[2],m.tasks[0]};
    taskman_navigation_reconcile(&v,a,3,1);
    assert(v.selected_index==2 && v.page_index==2 && !v.selection_changed);
    a[2].lifecycle_generation++;
    taskman_navigation_reconcile(&v,a,3,1);
    assert(v.selected_index==1 && v.selected_id==7 && v.selection_changed);
    taskman_navigation_reconcile(&v,a,1,1);
    assert(v.selected_id==5 && v.selection_changed && v.page_index==0);
    a[0].lifecycle_generation++;
    taskman_navigation_reconcile(&v,a,1,1);
    assert(v.selection_changed && v.selected_generation==6);
    taskman_navigation_reconcile(&v,NULL,0,1);
    assert(v.selection_changed && !v.selected_generation && !v.selected_id);
    unsigned initial=allocated;
    void *work=m.workspace;
    assert(work && initial==3);
    for (unsigned i=0;i<1000;++i) {
        ++time_ns;
        assert(model_capture(&m) && m.workspace==work && initial==allocated);
    }
    char lines[2][DETAIL_CAP];
    for (refused=1;refused<=2;refused++) {
        ++time_ns;
        uint64_t before=m.sample_time_ns;
        assert(!model_capture(&m) && m.capture_stale && m.count==3);
        assert(m.frames==1001 && m.sample_time_ns==before && m.tasks[0].id==3);
        selected_details(&m,&v,time_ns,71,lines);
        assert(strstr(lines[1],"STALE"));
    }
    refused=0;
    for (retries=1;retries<=2;retries++) {
        assert(model_capture(&m) && !m.capture_stale && m.capture_changed);
        selected_details(&m,&v,time_ns,71,lines);
        assert(strstr(lines[1],"CHANGED"));
    }
    retries=0;
    population=129;
    fail_at=allocated+3;
    assert(!model_capture(&m) && m.allocation_failed && m.capture_stale);
    assert(m.workspace==work && m.tasks[0].id==3 && m.count==3);
    population=3;
    fail_at=0;
    assert(model_capture(&m) && !m.capture_stale && !m.capture_changed);
    taskman_model_release(&m);
    assert(!m.workspace && !m.frames && allocated==freed);
}

static void exercise_fields(uint32_t width)
{
    char lines[2][DETAIL_CAP], row[256];
    taskman_navigation_t nav={0};
    task_snapshot_t t={.id=3,.lifecycle_generation=7,.state=TASK_BLOCKED,
        .flags=TASK_FLAG_SYSTEM,.wait_active=1,.wait_kind=TASK_WAIT_SEMAPHORE,
        .last_cpu_slot=1,.last_run_end_ns=690000000,.last_run_slot=2,.allowed_count=4};
    taskman_model_t m={.tasks=&t,.count=1,.sample_time_ns=1000000000};
    taskman_layout_t layout;
    assert(taskman_layout_compute(width,9,0,0,&layout) && layout.visible_task_rows==1);
    taskman_navigation_reconcile(&nav,&t,1,1);
    selected_details(&m,&nav,1001000000,width,lines);
    assert(!strcmp(lines[0],"CPU - | Last 2 | Allowed all 0-3 | Wait semaphore"));
    assert(!strcmp(lines[1],"Last run 310ms ago | Sample 1ms old | Gen 7"));
    task_format_fields_t fields;
    assert(task_format_snapshot_fields(&t,NULL,TASK_FORMAT_LONG,&fields));
    assert(!strcmp(fields.affinity,"All") && !strcmp(fields.kind,"Sys"));
    assert(!strcmp(fields.last_cpu,"2") && !strcmp(fields.cpu,"-"));
    t.state=TASK_RUNNING;t.on_cpu=1;t.wait_active=0;t.current_cpu_slot=3;
    t.flags=TASK_FLAG_USER;
    assert(task_format_snapshot_fields(&t,NULL,TASK_FORMAT_LONG,&fields));
    assert(!strcmp(fields.kind,"User") && !strcmp(fields.cpu,"3"));
    selected_details(&m,&nav,999999999,width,lines);
    assert(strstr(lines[0],"CPU 3 | Last 2") && strstr(lines[0],"Wait none"));
    assert(strstr(lines[1],"Last run active | Sample unknown"));
    t.on_cpu=0;t.state=TASK_READY;t.last_run_end_ns=0;
    t.affinity_restricted=1;t.allowed_count=1;t.first_allowed_cpu=2047;t.flags=TASK_FLAG_IDLE;
    selected_details(&m,&nav,1001000000,width,lines);
    assert(strstr(lines[0],"Last - | Allowed 2047 | Wait runqueue"));
    assert(strstr(lines[1],"Last run never"));
    assert(task_format_snapshot_fields(&t,NULL,TASK_FORMAT_LONG,&fields));
    assert(!strcmp(fields.kind,"Idle") && !strcmp(fields.affinity,"Pin"));
    t.last_run_end_ns=m.sample_time_ns+1;
    selected_details(&m,&nav,1001000000,width,lines);
    assert(strstr(lines[1],"Last run unknown"));
    t.state=TASK_SLEEPING;t.wait_active=1;t.wait_kind=TASK_WAIT_TIMER_SLEEP;
    assert(!strcmp(task_format_wait_reason(&t),"timer"));
    t.wait_kind=TASK_WAIT_INPUT_QUEUE;
    assert(!strcmp(task_format_wait_reason(&t),"input"));
    t.transition=TASK_TRANSITION_WAKE;
    assert(!strcmp(task_format_wait_reason(&t),"waking"));
    t.transition=TASK_TRANSITION_NONE;t.state=TASK_ZOMBIE;
    assert(!strcmp(task_format_wait_reason(&t),"exited"));

    t.state=TASK_BLOCKED;t.wait_kind=TASK_WAIT_SEMAPHORE;
    policy=(task_affinity_t){.restricted=true};
    unsigned cpus[]={1,2,63,64,1024,2046,2047};
    for (unsigned i=0;i<7;++i) assert(task_mask_add(&policy.allowed,cpus[i]));
    t.first_allowed_cpu=1;t.allowed_count=7;t.last_run_slot=2047;
    selected_details(&m,&nav,1001000000,width,lines);
    if (width==71) {
        assert(strstr(lines[0],"Allowed 1,2 1/4 <>"));
        for (unsigned page=1;page<=3;++page) {
            assert(taskman_navigation_input(&nav,input_event_special(KEY_SPECIAL_RIGHT),1,1)==
                   TASKMAN_ACTION_SELECTION);
            taskman_navigation_reconcile(&nav,&t,1,1);
            selected_details(&m,&nav,1001000000,width,lines);
            assert(nav.affinity_page==page && strstr(lines[0],
                page==1 ? "63,64 2/4" : page==2 ? "1024,2046 3/4" : "2047 4/4"));
        }
        assert(taskman_navigation_input(&nav,input_event_special(KEY_SPECIAL_LEFT),1,1)==
               TASKMAN_ACTION_SELECTION && nav.affinity_page==2);
    } else assert(strstr(lines[0],"1,2,63,64,1024,2046,2047"));
    ++owner.lifecycle_generation;
    selected_details(&m,&nav,1001000000,width,lines);
    assert(strstr(lines[0],"Allowed unknown") && strstr(lines[1],"CHANGED"));
    --owner.lifecycle_generation;
    t.lifecycle_generation=owner.lifecycle_generation=UINT64_MAX;
    t.id=owner.id=UINT64_MAX;
    t.last_run_end_ns=1;m.sample_time_ns=UINT64_MAX/2;
    m.capture_changed=1;
    taskman_navigation_reconcile(&nav,&t,1,1);
    selected_details(&m,&nav,UINT64_MAX,width,lines);
    assert(strlen(lines[0])<=width && strlen(lines[1])<=width && strstr(lines[1],"CHANGED"));
    taskman_row_diagnostics_t diag;
    assert(taskman_format_row(&layout,&t,NULL,true,row,sizeof(row),&diag));
    assert(diag.length==width && diag.mandatory_columns_present);
    owner=(task_handle_t){3,7};
}

int main(void)
{
    exercise_identity();
    exercise_fields(71);
    exercise_fields(118);
    printf("PASS widths=71,118 stable=1000 allocations=%u releases=%u nav=%zu frames=%zu inputs=%zu\n",
           allocated,freed,offsetof(taskman_ui_context_t,nav),offsetof(taskman_ui_context_t,full_frames),
           offsetof(taskman_ui_context_t,inputs));
}
