/* Real construction/ownership/walker and extracted production observer/caller.
 * CR3, scheduling and serial/panic are the only runtime boundary substitutes. */
#define main inherited_direct_map_main
#include "direct-map-host.c"
#undef main
#include "../kernel/src/memory/image_walk.h"
#include <pthread.h>
#include <stdarg.h>
#include <sched.h>
#include <sys/prctl.h>

static stack_owner_record_t owners[STACK_OWNER_COUNT];
static stack_layout_t layout;
static uint64_t g_image_mapping_epoch,g_kernel_root_physical,test_root;
static unsigned mutation,table_calls,progress_calls,panics,passes,callbacks;
static unsigned thread_start,thread_done,thread_ok;
static bool progress_allowed=true,change_final,reenter,change_plan,change_capture;
static unsigned final_callback;
#define g_boot_build build
#define g_physical_contract contract
#define g_image_permissions permissions
#define g_ram_plan plan
typedef struct { image_leaf_consumer_t consume; image_owner_consumer_t owners; void *context; } image_reader_context_t;

static bool lifecycle(void)
{
    stack_handle_t h;
    return stack_owner_take_prepared(&owners[STACK_REGION_SLOTS-1],&h) &&
        stack_owner_bind_task(&owners[h.slot],h,9001,7001,"snapshot-fixture") &&
        stack_owner_return_prepared(&owners[h.slot],h);
}
bool __real_stack_owner_read(const stack_owner_record_t *,stack_owner_view_t *);
bool __wrap_stack_owner_read(const stack_owner_record_t *record,stack_owner_view_t *view)
{
    if (change_capture && record==&owners[STACK_REGION_SLOTS-1]) {
        change_capture=false;CHECK(lifecycle());
    }
    return __real_stack_owner_read(record,view);
}
bool __real_stack_backing_allowed(const stack_layout_t *,const image_permissions_t *,const ram_map_plan_t *,const stack_owner_view_t *);
bool __wrap_stack_backing_allowed(const stack_layout_t *l,const image_permissions_t *p,const ram_map_plan_t *r,const stack_owner_view_t *v)
{
    if (change_plan) { CHECK(!table_calls);change_plan=false;CHECK(lifecycle()); }
    return __real_stack_backing_allowed(l,p,r,v);
}
static void *writer(void *unused)
{
    (void)unused;
    while (!__atomic_load_n(&thread_start,__ATOMIC_ACQUIRE)) sched_yield();
    thread_ok=lifecycle();
    __atomic_store_n(&thread_done,1,__ATOMIC_RELEASE);return NULL;
}

static const stack_layout_t *kernel_stack_layout(void) { return &layout; }
static const PageTable *image_main_table(void *context,uint64_t frame,unsigned level)
{
    (void)context;++table_calls;
    if ((mutation==1 && table_calls==1) || (mutation==2 && level==4) ||
        (mutation==3 && table_calls==5)) CHECK(lifecycle());
    if ((mutation==4 && table_calls==1) || (mutation==5 && level==4)) g_image_mapping_epoch+=2;
    if (mutation==7 && table_calls==1) {
        stack_handle_t h;unsigned slot=STACK_CPU_SLOTS+1;
        CHECK(stack_owner_reserve(&owners[slot],slot,STACK_KIND_TASK,STACK_TASK_BYTES,UINT64_C(0x100500000),true,0,&h));
        CHECK(stack_owner_cancel_reservation(&owners[slot],h));
    }
    if (mutation==6 && table_calls==1) {
        __atomic_store_n(&thread_start,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&thread_done,__ATOMIC_ACQUIRE)) sched_yield();
        CHECK(thread_ok);
    }
    for (unsigned i=0;i<build.count;++i)
        if (build.tables[i].table.physical==frame)
            return build.tables[i].level==level ? build.tables[i].table.cpu : NULL;
    return NULL;
}
static bool image_progress(void *context)
{ (void)context;++progress_calls;sched_yield();return progress_allowed; }
static int ksnprintf(char *out,size_t bytes,const char *format,...)
{
    va_list args;va_start(args,format);int n=vsnprintf(out,bytes,format,args);va_end(args);return n;
}
static void serial_write_all(const char *line)
{ if (strstr(line,"status=PASS")) ++passes; }
static void kpanic(const char *reason) { (void)reason;++panics; }

#include "image-snapshot-extracted.h"

static void setup(bool nx)
{
    memset(&contract,0,sizeof(contract));memset(&plan,0,sizeof(plan));initialize();
    memset(owners,0,sizeof(owners));
    if (!nx) {
        features.nx=false;features.extended_edx&=~(1u<<20);memset(&plan,0,sizeof(plan));
        CHECK(ram_map_plan_create(&plan,&contract,&features,&mtrrs,0x2000003,4096));
    }
    image_permission_input_t input=permissions.input;
    input.bsp_guard_first=0x3fb000;input.bsp_guard_end=input.bsp_stack_first=0x3fc000;input.bsp_stack_end=0x400000;
    CHECK(image_permissions_create(&permissions,&contract,&input));
    layout=(stack_layout_t){.owners=owners,.borrowed_ist={0x210000,0x218000,0x220000},
        .bsp_guard=KERNEL_IMAGE_OFFSET+0x3fb000};
    for (unsigned i=0;i<2;++i) {
        stack_handle_t h;unsigned slot=i ? STACK_REGION_SLOTS-1 : STACK_CPU_SLOTS;
        CHECK(stack_owner_reserve(&owners[slot],slot,STACK_KIND_TASK,STACK_TASK_BYTES,
            UINT64_C(0x100200000)+i*UINT64_C(0x100000),true,0,&h));
        CHECK(stack_owner_mapped(&owners[slot],h,true));
    }
    const mapping_table_ops_t ops={allocate,release};
    CHECK(paging_build_create(&build,&contract,&plan,&permissions,&layout,&ops,NULL));
    CHECK(verify());build.activated=true;
    test_root=g_kernel_root_physical=build.tables[0].table.physical;
    g_image_mapping_epoch=0;mutation=table_calls=progress_calls=panics=passes=callbacks=0;
    progress_allowed=true;change_final=reenter=change_plan=change_capture=false;final_callback=0;
}
static void untouched(const image_walk_result_t *a,const image_walk_result_t *b)
{ CHECK(!memcmp(a,b,sizeof(*a))); }
static image_snapshot_diagnostic_t observe(image_snapshot_status_t expected)
{
    image_walk_result_t out,before;memset(&out,0xa5,sizeof(out));before=out;
    image_snapshot_diagnostic_t diagnostic;table_calls=0;
    CHECK(paging_image_observe(&out,NULL,NULL,NULL,&diagnostic)==expected);
    if (expected==IMAGE_SNAPSHOT_OK) CHECK(out.complete && out.root==test_root);
    else untouched(&out,&before);
    return diagnostic;
}
static bool exported(void *context,const image_leaf_run_t *leaf)
{
    (void)context;CHECK(leaf->bytes);++callbacks;
    if (change_final && (!final_callback || callbacks==final_callback)) {CHECK(lifecycle());change_final=false;}
    if (reenter) {
        image_snapshot_diagnostic_t d=observe(IMAGE_SNAPSHOT_TRANSIENT);
        CHECK(d.reason==IMAGE_REASON_BUSY);reenter=false;
    }
    return true;
}
static bool refuse(void *context,const image_leaf_run_t *leaf)
{ (void)context;(void)leaf;return false; }
static bool export_owner(void *context,const stack_owner_view_t *owner)
{ (void)context;CHECK(owner->generation);return true; }

static PageTable capacity_tables[4];
static uint64_t capacity_frame;
static const PageTable *capacity_table(void *context,uint64_t frame,unsigned level)
{
    (void)context;(void)frame;PageTable *t=&capacity_tables[level-1];memset(t,0,sizeof(*t));
    if (level>1) for (unsigned i=0;i<512;++i)
        if (level!=4 || i==256) {capacity_frame+=4096;t->entries[i]=capacity_frame|PAGE_PRESENT|PAGE_RW;}
    return t;
}
static void capacity_test(void)
{
    static image_walk_workspace_t workspace;
    image_walk_inputs_t input={.permissions=&permissions,.ram=&plan,.table=capacity_table,
        .scratch={{UINT64_C(0xffff800000000000),UINT64_MAX}}};
    image_snapshot_diagnostic_t d;image_walk_result_t out,before;
    memset(&out,0xa5,sizeof(out));before=out;capacity_frame=4096;
    CHECK(image_walk_observe(&input,4096,&workspace,&out,&d)==IMAGE_SNAPSHOT_CAPACITY);
    CHECK(d.reason==IMAGE_REASON_TABLE_LIMIT && workspace.count==IMAGE_WALK_TABLES);
    untouched(&out,&before);
}
static void tests(bool nx)
{
    setup(nx);capacity_test();
    image_snapshot_diagnostic_t d=observe(IMAGE_SNAPSHOT_OK);
    CHECK(d.reason==IMAGE_REASON_NONE);
    uint64_t capture_generation=owners[STACK_REGION_SLOTS-1].cells[STACK_META_GENERATION];
    uint64_t capture_sequence=owners[STACK_REGION_SLOTS-1].sequence;
    change_capture=true;d=observe(IMAGE_SNAPSHOT_TRANSIENT);
    CHECK(!change_capture && d.stage==IMAGE_STAGE_OWNERS && d.reason==IMAGE_REASON_OWNER_CHANGED);
    CHECK(d.generation==capture_generation && d.sequence_before==capture_sequence && d.sequence_after==capture_sequence+6);
    /* Reviewer refinement: all PTE bytes unchanged by real legal lifecycle. */
    uint64_t *copies=malloc(build.count*512*sizeof(*copies));CHECK(copies);
    for (unsigned i=0;i<build.count;++i) memcpy(copies+i*512,build.tables[i].table.cpu->entries,4096);
    uint64_t sequence=owners[STACK_REGION_SLOTS-1].sequence;
    mutation=1;d=observe(IMAGE_SNAPSHOT_TRANSIENT);
    CHECK(d.reason==IMAGE_REASON_OWNER_CHANGED && d.slot==STACK_REGION_SLOTS-1);
    CHECK(d.sequence_before==sequence && d.sequence_after==sequence+6);
    for (unsigned i=0;i<build.count;++i) CHECK(!memcmp(copies+i*512,build.tables[i].table.cpu->entries,4096));
    free(copies);
    mutation=0;observe(IMAGE_SNAPSHOT_OK);
    change_plan=true;table_calls=0;d=observe(IMAGE_SNAPSHOT_TRANSIENT);CHECK(!change_plan);
    mutation=7;d=observe(IMAGE_SNAPSHOT_TRANSIENT);
    CHECK(d.slot==STACK_CPU_SLOTS+1 && owners[d.slot].cells[STACK_META_GENERATION]==1);
    mutation=0;observe(IMAGE_SNAPSHOT_OK);
    owners[STACK_CPU_SLOTS].sequence++;
    d=observe(IMAGE_SNAPSHOT_TRANSIENT);CHECK(d.reason==IMAGE_REASON_OWNER_ACTIVE);
    owners[STACK_CPU_SLOTS].sequence++;observe(IMAGE_SNAPSHOT_OK);
    mutation=3;observe(IMAGE_SNAPSHOT_TRANSIENT);mutation=0;
    g_image_mapping_epoch=1;d=observe(IMAGE_SNAPSHOT_TRANSIENT);CHECK(d.reason==IMAGE_REASON_EPOCH_ACTIVE);
    g_image_mapping_epoch=2;mutation=4;d=observe(IMAGE_SNAPSHOT_TRANSIENT);
    CHECK(d.reason==IMAGE_REASON_EPOCH_CHANGED && d.epoch_after==d.epoch_before+2);mutation=0;

    image_walk_result_t out,before;image_snapshot_report_t report;
    memset(&out,0x5a,sizeof(out));before=out;
    mutation=2;table_calls=progress_calls=0;
    CHECK(paging_image_collect(&out,&report)==IMAGE_SNAPSHOT_EXHAUSTED);
    untouched(&out,&before);CHECK(report.attempts==4 && progress_calls==3);
    CHECK(report.first.reason==IMAGE_REASON_OWNER_CHANGED && report.first.sequence_after<report.last.sequence_after);
    mutation=1;table_calls=progress_calls=0;
    CHECK(paging_image_collect(&out,&report)==IMAGE_SNAPSHOT_OK && report.attempts==2 && progress_calls==1);
    CHECK(report.first.reason==IMAGE_REASON_OWNER_CHANGED && out.complete);
    mutation=2;table_calls=progress_calls=0;progress_allowed=false;
    out=before;CHECK(paging_image_collect(&out,&report)==IMAGE_SNAPSHOT_TRANSIENT && report.attempts==1);
    untouched(&out,&before);progress_allowed=true;
    mutation=5;table_calls=0;out=before;
    CHECK(paging_image_collect(&out,&report)==IMAGE_SNAPSHOT_EXHAUSTED);untouched(&out,&before);

    /* Stable corruption remains terminal even with unrelated owner churn. */
    uint64_t *pte=entry_at(KERNEL_IMAGE_OFFSET+0x200000,1),saved=*pte;
    *pte|=PAGE_RW;mutation=2;table_calls=progress_calls=0;out=before;
    CHECK(paging_image_collect(&out,&report)==IMAGE_SNAPSHOT_VIOLATION);
    CHECK(report.attempts==1 && progress_calls==0);untouched(&out,&before);*pte=saved;
    mutation=4;table_calls=0;*pte|=PAGE_RW;
    d=observe(IMAGE_SNAPSHOT_VIOLATION);CHECK(d.reason==IMAGE_REASON_PERMISSIONS && d.epoch_before!=d.epoch_after);*pte=saved;
    uint64_t saved_physical=owners[STACK_REGION_SLOTS-1].cells[STACK_META_PHYSICAL];
    owners[STACK_REGION_SLOTS-1].cells[STACK_META_PHYSICAL]=owners[STACK_CPU_SLOTS].cells[STACK_META_PHYSICAL];
    mutation=0;d=observe(IMAGE_SNAPSHOT_VIOLATION);CHECK(d.reason==IMAGE_REASON_OWNER_OVERLAP);
    CHECK(d.slot==STACK_REGION_SLOTS-1 && d.other_slot==STACK_CPU_SLOTS);
    CHECK(d.generation==owners[d.slot].cells[STACK_META_GENERATION] &&
        d.sequence_before==owners[d.slot].sequence && d.sequence_after==owners[d.slot].sequence);
    CHECK(d.other_generation==owners[d.other_slot].cells[STACK_META_GENERATION] &&
        d.other_sequence_before==owners[d.other_slot].sequence && d.other_sequence_after==owners[d.other_slot].sequence);
    owners[STACK_REGION_SLOTS-1].cells[STACK_META_PHYSICAL]=saved_physical;
    mutation=0;test_root+=4096;d=observe(IMAGE_SNAPSHOT_VIOLATION);CHECK(d.reason==IMAGE_REASON_ROOT);test_root-=4096;
    uint64_t guard=STACK_REGION_BASE+(uint64_t)STACK_CPU_SLOTS*STACK_SLOT_BYTES;
    pte=entry_at(guard,1);CHECK(!*pte);
    *pte=*entry_at(guard+4096,1);observe(IMAGE_SNAPSHOT_VIOLATION);*pte=0;
    pte=entry_at(guard+4096,1);saved=*pte;*pte=0;
    observe(IMAGE_SNAPSHOT_VIOLATION);observe(IMAGE_SNAPSHOT_VIOLATION);*pte=saved;
    uint64_t old=owners[STACK_CPU_SLOTS].cells[STACK_META_CAPACITY];
    owners[STACK_CPU_SLOTS].cells[STACK_META_CAPACITY]=1;observe(IMAGE_SNAPSHOT_VIOLATION);
    owners[STACK_CPU_SLOTS].cells[STACK_META_CAPACITY]=old;observe(IMAGE_SNAPSHOT_OK);
    CHECK(paging_image_observe(NULL,NULL,NULL,NULL,&d)==IMAGE_SNAPSHOT_INVALID);

    /* Single-attempt callback export is provisional and never retried. */
    callbacks=0;change_final=true;out=before;
    CHECK(paging_image_observe(&out,exported,export_owner,NULL,&d)==IMAGE_SNAPSHOT_TRANSIENT);
    untouched(&out,&before);CHECK(callbacks>0);unsigned rejected_callbacks=callbacks;
    callbacks=0;reenter=true;
    CHECK(paging_image_observe(&out,exported,export_owner,NULL,&d)==IMAGE_SNAPSHOT_OK);
    CHECK(callbacks==rejected_callbacks && !reenter && out.complete);
    final_callback=callbacks;callbacks=0;change_final=true;out=before;
    CHECK(paging_image_observe(&out,exported,export_owner,NULL,&d)==IMAGE_SNAPSHOT_TRANSIENT);
    CHECK(d.stage==IMAGE_STAGE_FINAL && !change_final);untouched(&out,&before);
    final_callback=0;
    out=before;CHECK(paging_image_observe(&out,refuse,NULL,NULL,&d)==IMAGE_SNAPSHOT_CALLBACK);untouched(&out,&before);

    /* The direct walker also promises transactional output, independently of
     * the observer's additional local staging. */
    static image_walk_workspace_t direct_workspace;
    image_walk_inputs_t direct_input={.permissions=&permissions,.ram=&plan,.stacks=&layout,.table=image_main_table};
    mutation=1;table_calls=0;out=before;
    CHECK(image_walk_observe(&direct_input,test_root,&direct_workspace,&out,&d)==IMAGE_SNAPSHOT_TRANSIENT);
    untouched(&out,&before);mutation=0;

    /* Real thread publication: writer runs while the reader is inside walk. */
    pthread_t thread;thread_start=thread_done=thread_ok=0;mutation=6;
    CHECK(!pthread_create(&thread,NULL,writer,NULL));observe(IMAGE_SNAPSHOT_TRANSIENT);
    CHECK(!pthread_join(thread,NULL) && thread_ok);mutation=0;observe(IMAGE_SNAPSHOT_OK);
    mutation=1;table_calls=panics=passes=0;actual_boot_site();CHECK(!panics && passes==1);
    mutation=2;table_calls=0;actual_boot_site();CHECK(panics==1 && passes==1);
    mutation=0;build.activated=false;reset_build();
    printf("IMAGE_SNAPSHOT nx=%u status=PASS legal_lifecycle=1 ptes_unchanged=1 bounded=4 real_threads=1\n",nx);
}
int main(int argc,char **argv)
{ CHECK(prctl(PR_SET_DUMPABLE,0)==0);if (argc==2) tests(argv[1][0]!='0');else {tests(true);tests(false);}printf("IMAGE_SNAPSHOT_HOST checks=%u status=PASS\n",checks);return 0; }
