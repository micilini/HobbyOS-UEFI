/* Real release decision with deterministic time and semaphore boundaries. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include SUBJECT

uint32_t g_cpu_count;
static uint64_t now;
static unsigned posted, sleeps;
static bool expire_on_post;
uint64_t clock_monotonic_ns(void) { return now; }

bool sem_signal(semaphore_t *sem)
{
    assert(sem==&trial.start && !trial.go);
    ++posted;
    if (expire_on_post && posted==g_cpu_count) now=trial.deadline;
    return true;
}

void timer_sleep(uint64_t ms)
{
    assert(ms==1 && !posted && !trial.go && !sleeps++);
    trial.ready=g_cpu_count;
}

int main(int argc,char **argv)
{
    assert(argc==2);
    const char *which=argv[1];
    g_cpu_count=!strcmp(which,"single") ? 1 : 129;
    uint64_t run=1000000000, released=0;
    trial.deadline=run+READER_LIMIT_NS;
    assert(READER_LIMIT_NS==15000000000ULL);
    now=trial.deadline-1;
    unsigned made=g_cpu_count;
    trial.ready=made;
    bool valid=false;
    if (!strcmp(which,"partial")) trial.ready=--made;
    else if (!strcmp(which,"edge")) now=trial.deadline;
    else if (!strcmp(which,"late")) now=trial.deadline+1;
    else if (!strcmp(which,"clock")) now=run-1;
    else if (!strcmp(which,"not-ready")) { --trial.ready;now=trial.deadline; }
    else if (!strcmp(which,"last-wake")) expire_on_post=true;
    else if (!strcmp(which,"delayed")) { --trial.ready;valid=true; }
    else { assert(!strcmp(which,"wide") || !strcmp(which,"single"));valid=true; }
    bool opened=release_readers(made,run,&released);
    assert(opened==valid);
    assert(posted==made && trial.go==(valid?1u:2u));
    assert(sleeps==(!strcmp(which,"delayed")?1u:0u));
    assert(released==now && trial.deadline==run+15000000000ULL);
    puts("READER_RELEASE PASS");
}
