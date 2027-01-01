/* Force a concurrent reaper line after the first UART submission. */
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "../kernel/src/libc/string.h"

static char observed[512];
static unsigned writes, g_test_quiet_lifecycle;
enum { TASK_CLASS_NORMAL, TASK_CLASS_INTERACTIVE };
#define OTHER_LINE "[REAPER] FREE id=14 generation=1 reason=NORMAL stack_bytes=16384\n"
static void serial_write_all(const char *s)
{
    if (strlen(observed)+strlen(s)+sizeof(OTHER_LINE)>=sizeof(observed))
        __builtin_trap();
    strcat(observed,s);
    if (++writes==1) strcat(observed,OTHER_LINE);
}

#include "creation.inc"

int main(void)
{
    const char *names[]={"usb-activation", "abcdefghijklmnopqrstuvwxyz12345", "input-thread"};
    for (unsigned i=0;i<3;++i) {
        uint64_t id=i==1 ? UINT64_MAX : 15;
        uint32_t flags=i==1 ? UINT32_MAX : 10;
        int kind=i ? TASK_CLASS_INTERACTIVE : TASK_CLASS_NORMAL;
        char wanted[512];
        snprintf(wanted,sizeof(wanted),
            "[TASK][CREATE] id=%llu name=%s flags=0x%016llX class=%s source=kthread\n" OTHER_LINE,
            (unsigned long long)id,names[i],(unsigned long long)flags,i ? "INTERACTIVE":"NORMAL");
        for (unsigned quiet=0;quiet<2;++quiet) {
            observed[0]=0;
            writes=0;
            g_test_quiet_lifecycle=quiet;
            publish(id,names[i],flags,kind);
            if (writes!=1-quiet || strcmp(observed,quiet ? "" : wanted)) {
                fprintf(stderr,"creation report mismatch %u %u writes=%u\n",i,quiet,writes);
                return 1;
            }
        }
    }
    puts("TASK_CREATE_LOG PASS reports=3 silent=3");
    return 0;
}
