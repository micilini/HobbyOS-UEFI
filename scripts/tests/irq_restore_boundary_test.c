/* Actual guest C; hosted IF delivery and scheduler service are explicit seams. */
#define _GNU_SOURCE
#include <assert.h>
#include <asm/prctl.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "smp/cpu_local.h"
#include "core/preempt.h"
#include "core/idt.h"
#include "core/lock_validator.h"
#include "core/interrupt_context.h"
static cpu_local_t area;
static bool host_if;
static unsigned checks, depth, failures, deliveries, blocked_delivery, unserved_delivery;
static bool watch;
volatile int g_panic_in_progress;
bool cpu_local_runtime_ready(void){return true;}
bool cpu_local_access_ready(void){return !g_panic_in_progress;}
bool irq_is_enabled(void){return host_if;}
irq_flags_t irq_save(void){uint64_t f=host_if?512:0;host_if=false;return f;}
bool interrupts_reschedule_pending(void){return area.need_resched!=0;}
bool scheduler_cpu_bootstrap_handoff_complete(cpu_slot_t slot){return slot==area.slot;}
bool interrupt_context_snapshot(cpu_slot_t slot,interrupt_cpu_snapshot_t *s){assert(slot==area.slot);*s=(interrupt_cpu_snapshot_t){.depth=depth};return true;}
void kpanic(const char *message){fprintf(stderr,"Unexpected panic: %s\n",message);__builtin_trap();}
void scheduler_preempt_deferred(void){assert(!host_if&&!area.preempt_count&&!depth&&!area.exception_depth);++checks;if(failures)--failures;else area.need_resched=0;}
void host_restore_flags(uint64_t f){host_if=(f&512)!=0;if(watch&&host_if){++deliveries;if(area.preempt_count)++blocked_delivery;if(area.need_resched)++unserved_delivery;}}
#include "restore-body.inc"
static void reset(void){assert(!area.preempt_count);area.need_resched=0;area.restore_check=0;host_if=false;checks=depth=failures=deliveries=blocked_delivery=unserved_delivery=0;watch=false;}
int main(void){
 unsigned long old;assert(!syscall(SYS_arch_prctl,ARCH_GET_GS,&old));
 area=(cpu_local_t){.self=&area,.slot=0,.apic_id=7,.bound=1,.preempt_active=1};
 assert(!syscall(SYS_arch_prctl,ARCH_SET_GS,&area));
 reset();preempt_disable();area.need_resched=1;preempt_enable_no_resched();watch=true;
 irq_restore(512);assert(!blocked_delivery && "artificial reference exposed to enabled IRQ delivery");
 assert(!unserved_delivery && "reschedule check delayed until after IF restoration");
 assert(host_if&&checks==1&&!area.need_resched&&!area.preempt_count);watch=false;
 reset();preempt_disable();area.need_resched=1;preempt_enable_no_resched();enable_interrupts();
 assert(host_if&&checks==1&&!area.need_resched&&!area.preempt_count);
 reset();irq_restore(512);assert(host_if&&!checks&&!area.preempt_count);
 reset();preempt_disable();area.need_resched=1;irq_restore(512);assert(host_if&&area.preempt_count==1&&!checks&&area.need_resched);preempt_enable();assert(checks==1&&!area.need_resched);
 reset();area.need_resched=1;irq_restore(0);assert(!host_if&&!checks&&area.need_resched);
 reset();area.need_resched=1;depth=1;irq_restore(512);assert(host_if&&!checks&&area.need_resched);depth=0;
 reset();area.need_resched=1;area.exception_depth=1;irq_restore(512);assert(host_if&&!checks&&area.need_resched);area.exception_depth=0;
 reset();preempt_disable();area.need_resched=1;preempt_enable_no_resched();failures=1;irq_restore(512);assert(host_if&&checks==1&&area.need_resched);preempt_check_resched();assert(checks==2&&!area.need_resched);
 assert(!area.preempt_count);assert(!syscall(SYS_arch_prctl,ARCH_SET_GS,old));puts("PASS actual restore boundary cases=8");
}
