/* Actual guarded-stack preparation, owner transitions, PTEs and reaping.
 * The idle BSP cannot block for a shootdown. The reaper can. */
#define main inherited_stack_runtime_main
#include "stack-runtime-host.c"
#undef main

#ifdef HOBBYOS_SELFTEST
bool stack_test_emit(const char *format,...) { return format!=NULL; }
void stack_test_retirement_start(const stack_owner_view_t *owner) { CHECK(owner!=NULL); }
void stack_test_retirement_failed(const stack_owner_view_t *owner,const cpu_request_result_t *result)
{ CHECK(owner && result); }
#endif

static const char *const workers[] = {
    "memory-invalidation","dpc-worker","input-thread","shell-thread","reaper",
#ifdef HOBBYOS_ARCH_TEST
    "arch-trace-observer",
#endif
    "rcu",
#ifdef HOBBYOS_SERIAL_CONSOLE
    "uart-rx",
#endif
    "device-initialization","usb-activation"
};
enum { COUNT = sizeof(workers)/sizeof(workers[0]) };

static void run_boot(bool reaped)
{
    reset();
    boot();
    host_if=true;
    CHECK(kernel_stack_runtime_enable());
    context_allowed=false;
    stack_handle_t owners[COUNT],extra;
    void *base;
    for (unsigned i=0;i<COUNT;++i) {
        bool ok=kernel_stack_acquire(&owners[i],&base);
        if (!ok) fprintf(stderr,"missing prepared stack for %s\n",workers[i]);
        CHECK(ok);
        CHECK(kernel_stack_bind_task(owners[i],100+i,300+i,workers[i]));
        CHECK(kernel_stack_publish(owners[i]));
        CHECK(paging_stack_validate(owners[i]));
        for (unsigned j=0;j<i;++j) CHECK(owners[i].slot!=owners[j].slot);
        if (reaped && i==COUNT-2) {
            context_allowed=true;
            kernel_stack_retire(owners[i],100+i,300+i);
            context_allowed=false;
            stack_owner_view_t v;
            CHECK(kernel_stack_read(owners[i].slot,&v) && v.state==STACK_FREE);
        }
    }
    CHECK(!kernel_stack_acquire(&extra,&base));
    CHECK(!held_locks && host_if && waits==(unsigned)reaped);
    context_allowed=true;
    CHECK(kernel_stack_acquire(&extra,&base));
    CHECK(waits==1u+(unsigned)reaped);
    kernel_stack_discard(extra);
    CHECK(waits==2u+(unsigned)reaped);
}

int main(void)
{
    run_boot(false);
    run_boot(true);
    for (unsigned point=1;point<=COUNT;++point) {
        reset();alloc_fail=point;
        CHECK(!kernel_stack_prepare(&image,&ram));
        CHECK(freed_pages==(point-1)*4 && !waits && !held_locks && !host_if);
    }
    printf("BOOT_WORKERS PASS count=%u rollback=%u reaper_orders=2\n",COUNT,COUNT);
    return 0;
}
