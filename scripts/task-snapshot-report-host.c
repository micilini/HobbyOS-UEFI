/* Real ps command; scripted copy-only observations and console/format sinks
 * replace kernel boundaries. This tests refusal reporting, not scheduling. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef PS_IMPLEMENTATION
#define PS_IMPLEMENTATION "../kernel/src/shell/commands/cmd_ps.c"
#endif
#include PS_IMPLEMENTATION
#define CHECK(x,why) do { if (!(x)) {fprintf(stderr,"SNAPSHOT_REPORT_ASSERT %s\n",why);abort();} } while(0)
static unsigned scenario,calls,lines;
static char output[8192];
static size_t used;
void serial_write_all(const char *text)
{
    size_t size=strlen(text);CHECK(size<sizeof(output)-used,"bounded_capture");
    memcpy(output+used,text,size+1);used+=size;
    if (strstr(text,"[PS][SNAPSHOT_REJECT]")) ++lines;
}
void serial_putc_all(char c) {char text[2]={c,0};serial_write_all(text);}
void console_write(const char *text) {(void)text;}
void console_set_color(uint32_t foreground,uint32_t background) {(void)foreground;(void)background;}
void console_print_dec(uint64_t value) {(void)value;}
int ksnprintf(char *out,size_t capacity,const char *format,...)
{va_list args;va_start(args,format);int result=vsnprintf(out,capacity,format,args);va_end(args);return result;}
task_id_parse_result_t task_id_parse_decimal_ex(const char *text,task_id_t *value)
{(void)text;(void)value;CHECK(false,"fixture_uses_default_page");return TASK_ID_PARSE_INVALID_ARGUMENT;}
void task_snapshot_sort_by_pid(task_snapshot_t *tasks,uint32_t count)
{(void)tasks;CHECK(!count,"only_empty_success_is_scripted");}
bool task_cpu_sampler_sample(task_cpu_sampler_t *sampler,const task_snapshot_t *tasks,
    uint32_t count,uint64_t now,task_cpu_sample_t *samples,uint32_t capacity)
{(void)sampler;(void)tasks;(void)now;(void)samples;(void)capacity;CHECK(!count,"rejected_rows_not_sampled");return true;}
bool task_format_snapshot_fields(const task_snapshot_t *task,const task_cpu_sample_t *sample,
    task_format_style_t style,task_format_fields_t *fields)
{(void)task;(void)sample;(void)style;(void)fields;CHECK(false,"rejected_rows_not_formatted");return false;}
void task_view_trace_emit(const char *source,const task_snapshot_t *task,const task_cpu_sample_t *sample)
{(void)source;(void)task;(void)sample;CHECK(false,"rejected_rows_not_exported");}

task_snapshot_result_t scheduler_snapshot_tasks(task_snapshot_t *out,uint32_t capacity,uint32_t offset)
{
    (void)out;++calls;
    task_snapshot_result_t result={.schema=TASK_SNAPSHOT_SCHEMA,.offset=offset,.attempts=1,
        .registry_generation=10,.sample_time_ns=100,.total=scenario?1:0,.written=capacity&&scenario?1:0};
    if (scenario==1 || (scenario==2 && capacity) || (scenario==4 && calls==3)) {
        result.status=TASK_OBSERVE_EXHAUSTED;result.first_status=TASK_OBSERVE_CHANGED;
        result.first_stage=TASK_OBSERVE_VALIDATE;result.first_task=(task_handle_t){17,31};
        result.attempts=4;return result;
    }
    if (scenario==3 || scenario==4) result.registry_generation=10+calls-1;
    return result;
}

int main(void)
{
    char *argv[]={"ps"};
    for (scenario=0;scenario<5;scenario++) {
        calls=lines=0;used=0;output[0]=0;
        int result=cmd_ps(1,argv);
        CHECK(result==(scenario?1:0),"refusal_is_not_success");
        if (!scenario) {
            CHECK(!lines && calls==2 && strstr(output,"[PS][SNAPSHOT]"),"empty_valid_snapshot_is_distinct");
            continue;
        }
        CHECK(lines==1 && !strstr(output,"[PS][SNAPSHOT]") && !strstr(output,"[PS][ROW]"),
              "one_rejection_without_partial_publication");
        if (scenario==1 || scenario==2)
            CHECK(calls==scenario && strstr(output,"status=5 first=3 stage=3 id=17 lifecycle=31 attempts=4 page_attempts=1"),
                  "typed_first_cause_survives_command_failure");
        else {
            CHECK(calls==(scenario==3?8u:3u) &&
                  strstr(output,"status=3 first=3 stage=4 id=0 lifecycle=0") &&
                  strstr(output,"probe_generation=10 observed_generation=11"),
                  "first_pagination_change_survives_later_failure");
        }
    }
    used=lines=0;output[0]=0;
    task_snapshot_result_t maximum={.status=TASK_OBSERVE_EXHAUSTED,.first_status=TASK_OBSERVE_CHANGED,
        .first_stage=TASK_OBSERVE_VALIDATE,.first_task={UINT64_MAX,UINT64_MAX},.attempts=UINT32_MAX};
    serial_snapshot_rejection(&maximum,UINT32_MAX,UINT64_MAX,UINT64_MAX);
    CHECK(lines==1 && used<320 && output[used-1]=='\n',"maximum_identity_fits_one_bounded_record");
    puts("TASK_SNAPSHOT_REPORT PASS cases=6 guest_boots=0");return 0;
}
