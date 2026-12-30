/* Actual ownership, leaf changes and readback. Model PMM, IRQ and delivery. */
#define STACK_BATCH_HOST 1
#define main inherited_main
#include "stack-runtime-host.c"
#undef main
#include <assert.h>

uint32_t g_cpu_count=129;
static stack_test_batch_t batch;
static unsigned notifications,proofs;
static const char *mode;
static bool is(const char *s) { return !strcmp(mode,s); }

bool stack_test_emit(const char *fmt,...)
{
    if (strstr(fmt,"[BATCH]")) {
        assert(!batch.request && notifications==1);
        ++proofs;
    }
    return true;
}
void stack_test_retirement_start(const stack_owner_view_t *owner) { CHECK(owner); }
void stack_test_retirement_failed(const stack_owner_view_t *owner,const cpu_request_result_t *result)
{ CHECK(owner && result); }

cpu_request_result_t kernel_mapping_invalidate(uint64_t first,uint64_t bytes)
{
    stack_owner_view_t v;
    assert(host_if && !held_locks && g_stack_phase==STACK_RUNTIME);
    unsigned slot=(unsigned)((first-STACK_REGION_BASE)/STACK_SLOT_BYTES);
    assert(kernel_stack_read(slot,&v));
    if (v.state==STACK_RETIRING || (v.state==STACK_ALLOCATED && !batch.count))
        return invalidate_single_stack(first,bytes);
    assert(v.state==STACK_ALLOCATED && !batch.request && !batch.next && !notifications);
    assert(batch.count==g_cpu_count);
    stack_handle_t h;void *p;
    assert(!kernel_stack_test_batch_take(&batch,&h,&p));
    uint64_t low=UINT64_MAX,high=0;
    for (unsigned i=0;i<batch.count;++i) {
        h=batch.handles[i];
        assert(kernel_stack_read(h.slot,&v) && v.state==STACK_ALLOCATED && v.generation==h.generation);
        assert(paging_stack_validate(h) && !v.ever_published && blocks[block_index(v.physical)].mapped);
        if (v.base<low) low=v.base;
        if (v.end>high) high=v.end;
    }
    assert(first==low && bytes==high-low);
    ++notifications;
    unsigned n=g_cpu_count-is("short-targets");
    uint32_t mask=g_cpu_count==1?1:UINT32_MAX;
    return (cpu_request_result_t){.generation=is("zero")?0:++request_generation,
        .status=is("timeout")?CPU_REQUEST_TIMEOUT:CPU_REQUEST_OK,
        .requested=mask,.acknowledged=mask,.target_count=n,.ack_count=n-is("upper-missing"),
        .missing_count=is("upper-missing"),.elapsed_ns=4000};
}

int main(int argc,char **argv)
{
    assert(argc==2);
    mode=argv[1];
    reset();boot();host_if=true;CHECK(kernel_stack_runtime_enable());
    if (is("single")) g_cpu_count=1;
    if (is("no-memory")) alloc_fail=alloc_calls+4;
    if (is("no-leaf")) install_fail=true;
    context_allowed=false;
    assert(!kernel_stack_test_batch_prepare(&batch,1));
    context_allowed=true;
    assert(!kernel_stack_test_batch_prepare(&batch,0));
    assert(!kernel_stack_test_batch_prepare(&batch,HOBBYOS_MAX_CPUS+1));
    if (is("timeout") || is("upper-missing") || is("short-targets") || is("zero")) {
        expect_panic=true;
        if (!setjmp(panic_return)) {
            (void)kernel_stack_test_batch_prepare(&batch,g_cpu_count);
            assert(0 && "uncertain batch accepted");
        }
        assert(!strcmp(panic_reason,"Private stack mappings have uncertain CPU completion"));
        assert(notifications==1 && !proofs && !freed_pages && !batch.request);
        for (unsigned i=0;i<batch.count;++i) {
            stack_owner_view_t v;
            assert(kernel_stack_read(batch.handles[i].slot,&v) && v.state==STACK_QUARANTINED);
        }
        assert(g_stack_quarantined==g_cpu_count);
    } else if (is("no-memory") || is("no-leaf")) {
        assert(!kernel_stack_test_batch_prepare(&batch,g_cpu_count));
        assert(!notifications && !batch.request && !proofs);
        assert(waits==(is("no-memory")?3u:0u) && freed_pages==(is("no-memory")?12u:4u));
    } else {
        assert(kernel_stack_test_batch_prepare(&batch,g_cpu_count));
        assert(notifications==1 && proofs==1 && batch.request==1);
        assert(!kernel_stack_test_batch_prepare(&batch,g_cpu_count));
        unsigned used=is("partial") ? 7 : g_cpu_count;
        stack_handle_t h;void *p;
        ++batch.handles[0].generation;
        assert(!kernel_stack_test_batch_take(&batch,&h,&p) && !batch.next);
        --batch.handles[0].generation;
        for (unsigned i=0;i<used;++i) {
            assert(kernel_stack_test_batch_take(&batch,&h,&p));
            assert(batch.next==i+1 && h.slot==batch.handles[i].slot);
            stack_owner_view_t v;
            assert(kernel_stack_read(h.slot,&v) && v.base==(uintptr_t)p && h.generation==v.generation);
            assert(kernel_stack_bind_task(h,1000+i,2000+i,"reader") && kernel_stack_publish(h));
        }
        kernel_stack_test_batch_close(&batch);
        assert(!kernel_stack_test_batch_take(&batch,&h,&p));
        assert(freed_pages==4*(g_cpu_count-used));
        for (unsigned i=0;i<used;++i) kernel_stack_retire(batch.handles[i],1000+i,2000+i);
        assert(!g_stack_quarantined && freed_pages==4*g_cpu_count && waits==g_cpu_count);
    }
    assert(host_if && !held_locks);
    puts("READER_STACK PASS");
}
