/* Real summary producer; scripted snapshot and output boundaries test refusal
 * reporting and publication. This is not a scheduler concurrency test. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef TASKDIAG_IMPLEMENTATION
#define TASKDIAG_IMPLEMENTATION "../kernel/src/shell/commands/cmd_taskdiag.c"
#endif
#include TASKDIAG_IMPLEMENTATION
#define CHECK(x,why) do { if (!(x)) {fprintf(stderr,"SUMMARY_REPORT_ASSERT %s\n",why);abort();} } while(0)
static unsigned scenario, calls, lines;
static char output[4096];
static size_t used;

void serial_write_all(const char *text)
{
    size_t size=strlen(text); CHECK(size<sizeof(output)-used,"bounded_capture");
    memcpy(output+used,text,size+1); used+=size;
    if (strstr(text,"[TASKDIAG][SNAPSHOT_REJECT]")) ++lines;
}
void serial_putc_all(char c) {char text[2]={c,0};serial_write_all(text);}
void console_write(const char *text) {(void)text;}
void console_print_dec(uint64_t value) {(void)value;}
int ksnprintf(char *out,size_t capacity,const char *format,...)
{va_list args;va_start(args,format);int result=vsnprintf(out,capacity,format,args);va_end(args);return result;}

task_snapshot_result_t scheduler_snapshot_tasks(task_snapshot_t *out,uint32_t capacity,uint32_t offset)
{
    ++calls;
    uint32_t total=(scenario==0 || scenario==7)?0u:(scenario==6?65u:1u);
    uint32_t written=total>offset?total-offset:0;
    if (written>capacity) written=capacity;
    task_snapshot_result_t result={.schema=TASK_SNAPSHOT_SCHEMA,.offset=offset,
        .attempts=1,.registry_generation=10,.sample_time_ns=100,.total=total,.written=written};
    for (uint32_t i=0;i<written;++i)
        out[i]=(task_snapshot_t){.id=offset+i+1u,.state=TASK_SLEEPING};
    if (scenario==1 || (scenario==2 && capacity) ||
        (scenario==3 && calls>=3) || (scenario==5 && calls==3)) {
        result.status=(scenario==3 && calls==3)?TASK_OBSERVE_CLOCK:TASK_OBSERVE_EXHAUSTED;
        result.first_status=(scenario==3 && calls==3)?TASK_OBSERVE_CLOCK:TASK_OBSERVE_CHANGED;
        result.first_stage=(scenario==3 && calls==3)?TASK_OBSERVE_SAMPLE:TASK_OBSERVE_VALIDATE;
        result.first_task=(task_handle_t){17,31};result.attempts=4;
    }
    if ((scenario==4 && capacity) || (scenario==5 && calls==2) ||
        (scenario==7 && calls%2u==0)) result.registry_generation=11;
    if (scenario==8 && capacity) ++result.offset;
    return result;
}

int main(void)
{
    for (scenario=0;scenario<9;++scenario) {
        taskdiag_summary_t summary,sentinel;
        memset(&summary,0xa5,sizeof(summary));sentinel=summary;
        taskdiag_summary_rejection_t rejection;
        calls=0;
        bool ok=capture_summary(&summary,&rejection);
        CHECK(ok==(scenario==0 || scenario==6),"typed_refusal_remains_failure");
        if (ok) {
            CHECK(summary.total==(scenario?65u:0u) && summary.sleeping==summary.total,
                "complete_multipage_publication");
        } else {
            CHECK(!memcmp(&summary,&sentinel,sizeof(summary)),"rejected_summary_output_intact");
            if (scenario==1 || scenario==2)
                CHECK(calls==scenario && rejection.first.status==TASK_OBSERVE_EXHAUSTED &&
                    rejection.first.first_task.id==17 && rejection.first.first_task.lifecycle_generation==31 &&
                    rejection.first.attempts==4 && rejection.phase==scenario-1,
                    "typed_first_failure_preserved");
            else if (scenario==3)
                CHECK(calls==4 && rejection.phase==2 && rejection.first.status==TASK_OBSERVE_CLOCK,
                    "first_final_refusal_preserved");
            else
                CHECK(calls==(scenario==5?3u:8u) && rejection.first.status==TASK_OBSERVE_CHANGED &&
                    rejection.first.first_stage==TASK_OBSERVE_MEMBERSHIP && rejection.summary_attempt==1 &&
                    rejection.phase==(scenario==7?2u:1u) && rejection.expected_generation==10 &&
                    rejection.observed_generation==(scenario==8?10u:11u),
                    "first_pagination_change_survives_later_refusal");
        }
        calls=lines=0;used=0;output[0]=0;
        CHECK(diag_summary()==(ok?0:1),"command_status_matches_observation");
        CHECK(lines==(ok?0u:1u) && (strstr(output,"[TASKDIAG][SUMMARY] PASS")!=NULL)==ok,
            "one_diagnostic_without_false_success");
    }
    taskdiag_summary_rejection_t maximum={
        .first={.status=TASK_OBSERVE_EXHAUSTED,.first_status=TASK_OBSERVE_CHANGED,
            .first_stage=TASK_OBSERVE_VALIDATE,.first_task={UINT64_MAX,UINT64_MAX},.attempts=UINT32_MAX},
        .expected_generation=UINT64_MAX,.observed_generation=UINT64_MAX,
        .offset=UINT32_MAX,.summary_attempt=UINT32_MAX,.phase=UINT32_MAX};
    lines=0;used=0;output[0]=0;report_summary_rejection(&maximum);
    CHECK(lines==1 && used<400 && output[used-1]=='\n',"maximum_diagnostic_fits_one_record");
    puts("TASK_SUMMARY_REPORT PASS cases=10 guest_boots=0");return 0;
}
