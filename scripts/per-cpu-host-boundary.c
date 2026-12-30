/* Privileged boundary for inherited hosted lock tests. The real GS counter is
 * linked unchanged; each host thread supplies independent GS storage. */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "../kernel/src/smp/cpu_local.h"
#include "../kernel/src/core/interrupt_context.h"

static _Thread_local cpu_local_t local;
static _Thread_local unsigned long previous_gs;
static _Thread_local bool installed;
static pthread_once_t key_once=PTHREAD_ONCE_INIT;
static pthread_key_t thread_key;
volatile int g_panic_in_progress;

static void restore(void *unused)
{
    (void)unused;
    if (installed) {
        assert(local.preempt_count==0);
        assert(syscall(SYS_arch_prctl,ARCH_SET_GS,previous_gs)==0);
        installed=false;
    }
}
static void create_key(void) { assert(!pthread_key_create(&thread_key,restore)); }
static void __attribute__((destructor)) restore_main(void) { restore(NULL); }
bool cpu_local_access_ready(void)
{
    if (!installed) {
        assert(!pthread_once(&key_once,create_key));
        assert(syscall(SYS_arch_prctl,ARCH_GET_GS,&previous_gs)==0);
        local=(cpu_local_t){.self=&local,.bound=1,.preempt_active=1};
        assert(syscall(SYS_arch_prctl,ARCH_SET_GS,&local)==0);
        assert(!pthread_setspecific(thread_key,&local));
        installed=true;
    }
    return true;
}
bool cpu_local_runtime_ready(void) { return installed; }
bool interrupts_reschedule_pending(void) { return false; }
bool interrupt_context_snapshot(cpu_slot_t slot,interrupt_cpu_snapshot_t *out)
{ (void)slot; *out=(interrupt_cpu_snapshot_t){0};return true; }
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot) { (void)slot;return true; }
void scheduler_preempt_deferred(void) { abort(); }
void kpanic(const char *message) { fprintf(stderr,"unexpected panic: %s\n",message);abort(); }
