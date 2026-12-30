/* Actual image observer/walker and fixture exporter. Privileged progress and
 * output are controlled boundaries; the ownership writers are the real C. */
#include "image-snapshot-fixture-base.h"
#include "../kernel/src/memory/tlb_proof.h"
static tlb_proof_t g_proof;
static uint64_t g_proof_rights,g_proof_rights_limit,g_invocation=1;
static unsigned emitted_leaves,emitted_owners,emitted_summaries,emitted_diagnostics;
static unsigned observed_status,observed_attempts,observed_first_reason;
static uint64_t emitted_bytes,summary_bytes;
static bool refuse_transport,publish_churn;
bool cpu_request_context_allowed(void) { return progress_allowed; }
void schedule_voluntary(void) { ++progress_calls;sched_yield(); }
static bool record(const char *format,...)
{
    va_list args;va_start(args,format);
    (void)va_arg(args,unsigned long long);(void)va_arg(args,unsigned);
    if (strstr(format,"[TLB][RIGHTS]")) {
        ++emitted_leaves;
        (void)va_arg(args,unsigned long long);(void)va_arg(args,unsigned long long);
        emitted_bytes+=va_arg(args,unsigned long long);
    }
    if (strstr(format,"[TLB][STACK]")) ++emitted_owners;
    if (strstr(format,"[TLB][RIGHTSSCAN]")) {
        ++emitted_summaries;
        (void)va_arg(args,unsigned long long);(void)va_arg(args,unsigned long long);
        (void)va_arg(args,unsigned long long);summary_bytes=va_arg(args,unsigned long long);
    }
    if (strstr(format,"[IMAGE_EXPORT][OBSERVATION]")) {
        ++emitted_diagnostics;observed_status=va_arg(args,unsigned);
        observed_attempts=va_arg(args,unsigned);
        (void)va_arg(args,unsigned);(void)va_arg(args,unsigned);
        observed_first_reason=va_arg(args,unsigned);
        if (publish_churn) CHECK(lifecycle());
    }
    va_end(args);
    return !refuse_transport;
}
#include "tlb-image-export-extracted.h"

static void clear_output(void)
{
    emitted_leaves=emitted_owners=emitted_summaries=emitted_diagnostics=0;
    emitted_bytes=summary_bytes=0;observed_status=observed_attempts=observed_first_reason=0;
    refuse_transport=publish_churn=false;
}
static void no_rows(void)
{ CHECK(!emitted_leaves && !emitted_owners && !emitted_summaries); }
static void run_case(const char *name,bool nx)
{
    setup(nx);clear_output();memset(&g_image_export,0,sizeof(g_image_export));
    CHECK(image_scan_record(0));
    unsigned leaves=emitted_leaves,stacks=emitted_owners;
    CHECK(leaves && stacks==2 && emitted_summaries==1 && emitted_bytes==summary_bytes);
    CHECK(observed_status==IMAGE_SNAPSHOT_OK && observed_attempts==1);
    clear_output();table_calls=progress_calls=0;
    image_walk_result_t out,before;image_snapshot_report_t report;
    memset(&out,0xa5,sizeof(out));before=out;
    if (!strcmp(name,"transient")) {
        mutation=1;
        CHECK(image_scan_record(1));
        CHECK(observed_status==IMAGE_SNAPSHOT_OK && observed_attempts==2 && progress_calls==1);
        CHECK(observed_first_reason==IMAGE_REASON_OWNER_CHANGED);
        CHECK(emitted_leaves==leaves && emitted_owners==stacks && emitted_summaries==1);
        CHECK(emitted_bytes==summary_bytes);
    } else if (!strcmp(name,"epoch")) {
        mutation=4;
        CHECK(image_scan_record(1));
        CHECK(observed_attempts==2 && observed_first_reason==IMAGE_REASON_EPOCH_CHANGED);
        CHECK(emitted_leaves==leaves && emitted_owners==stacks && emitted_summaries==1);
    } else if (!strcmp(name,"thread")) {
        pthread_t thread;thread_start=thread_done=thread_ok=0;mutation=6;
        CHECK(!pthread_create(&thread,NULL,writer,NULL));
        CHECK(image_scan_record(1));
        CHECK(!pthread_join(thread,NULL) && thread_ok);
        CHECK(observed_attempts==2 && emitted_leaves==leaves && emitted_owners==stacks);
    } else if (!strcmp(name,"exhausted")) {
        mutation=2;
        CHECK(image_scan_capture(&out,&report)==IMAGE_SNAPSHOT_EXHAUSTED);
        untouched(&out,&before);no_rows();
        CHECK(report.attempts==4 && progress_calls==3);
        CHECK(report.first.reason==IMAGE_REASON_OWNER_CHANGED && report.first.sequence_after<report.last.sequence_after);
        table_calls=progress_calls=0;
        CHECK(!image_scan_record(1));no_rows();
        CHECK(observed_status==IMAGE_SNAPSHOT_EXHAUSTED && observed_attempts==4);
    } else if (!strcmp(name,"no-progress")) {
        mutation=1;progress_allowed=false;
        CHECK(!image_scan_record(1));no_rows();
        CHECK(observed_status==IMAGE_SNAPSHOT_TRANSIENT && observed_attempts==1 && !progress_calls);
    } else if (!strcmp(name,"corrupt")) {
        uint64_t *pte=entry_at(KERNEL_IMAGE_OFFSET+0x200000,1),saved=*pte;
        *pte|=PAGE_RW;
        CHECK(image_scan_capture(&out,&report)==IMAGE_SNAPSHOT_VIOLATION);
        CHECK(report.attempts==1 && !progress_calls);untouched(&out,&before);no_rows();
        CHECK(!image_scan_record(1));no_rows();
        CHECK(observed_status==IMAGE_SNAPSHOT_VIOLATION && observed_attempts==1);
        *pte=saved;
    } else if (!strcmp(name,"root-guard")) {
        test_root+=4096;CHECK(!image_scan_record(1));no_rows();
        CHECK(observed_status==IMAGE_SNAPSHOT_VIOLATION && observed_attempts==1);
        test_root-=4096;clear_output();
        uint64_t guard=STACK_REGION_BASE+(uint64_t)STACK_CPU_SLOTS*STACK_SLOT_BYTES;
        uint64_t *pte=entry_at(guard,1);CHECK(!*pte);
        *pte=*entry_at(guard+4096,1);CHECK(!image_scan_record(1));no_rows();*pte=0;
    } else if (!strcmp(name,"capacity")) {
        image_leaf_run_t leaf={.bytes=4096};stack_owner_view_t owner={.slot=0};
        g_image_export.leaf_count=IMAGE_WALK_TABLES;
        CHECK(!image_leaf_stage(NULL,&leaf) && g_image_export.capacity);
        CHECK(g_image_export.leaf_count==IMAGE_WALK_TABLES);
        g_image_export.owner_count=STACK_OWNER_COUNT;g_image_export.capacity=false;
        CHECK(!image_owner_stage(NULL,&owner) && g_image_export.capacity);
        CHECK(g_image_export.owner_count==STACK_OWNER_COUNT);
        CHECK(image_scan_record(1));
        CHECK(emitted_leaves==leaves && emitted_owners==stacks && !g_image_export.capacity);
    } else if (!strcmp(name,"transport")) {
        refuse_transport=true;CHECK(!image_scan_record(1));no_rows();
        CHECK(emitted_diagnostics==1);
    } else if (!strcmp(name,"publish-churn")) {
        publish_churn=true;CHECK(image_scan_record(1));
        CHECK(observed_attempts==1 && emitted_leaves==leaves && emitted_owners==stacks);
        CHECK(emitted_summaries==1 && emitted_bytes==summary_bytes);
    } else CHECK(false);
    mutation=0;build.activated=false;reset_build();
    printf("TLB_IMAGE_EXPORT_HOST case=%s nx=%u status=PASS staged=1 attempts_max=4 guest_boots=0\n",name,nx);
}
int main(int argc,char **argv)
{
    CHECK(prctl(PR_SET_DUMPABLE,0)==0 && argc==2);
    run_case(argv[1],false);run_case(argv[1],true);return 0;
}
