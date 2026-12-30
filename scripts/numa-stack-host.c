/* Actual stack adapter and page-table lifecycle with modeled PMM storage.
 * C15 guests separately exercise the real PMM and physical AP execution. */
#define HOBBYOS_SELFTEST 1
#define main inherited_stack_runtime_main
#include "stack-runtime-host.c"
#undef main

static numa_plan_t node_plan;
static numa_range_t node_ranges[2];
const numa_plan_t *numa_topology_view(void){return &node_plan;}
bool stack_test_emit(const char *format,...){return format!=NULL;}
void stack_test_retirement_start(const stack_owner_view_t *owner){CHECK(owner!=NULL);}
void stack_test_retirement_failed(const stack_owner_view_t *owner,const cpu_request_result_t *result)
{CHECK(owner && result);}
bool pmm_test_alloc_range(size_t count,size_t alignment,uint64_t first,uint64_t end,uint64_t *physical)
{
    CHECK(count==4 && alignment==1 && physical && first<end && host_if && !held_locks);
    for(unsigned i=0;i<BLOCKS;++i)if(address(i)>=first && address(i)+count*4096<=end &&
        (!blocks[i].pages || blocks[i].freed==blocks[i].pages)){
        blocks[i].pages=(uint32_t)count;blocks[i].freed=0;blocks[i].mapped=blocks[i].ack=false;
        memset(blocks[i].data,0xcc,sizeof(blocks[i].data));*physical=address(i);return true;}
    return false;
}
int main(void)
{
    reset();boot();host_if=true;CHECK(kernel_stack_runtime_enable());
    node_ranges[0]=(numa_range_t){address(100),address(120),0};
    node_ranges[1]=(numa_range_t){address(900),address(920),1};
    node_plan=(numa_plan_t){.source=NUMA_SRAT,.node_count=2,.ranges=node_ranges,.range_count=2};
    for(unsigned n=0;n<2;++n){
        stack_handle_t h;void *base;stack_owner_view_t view;uint64_t physical;
        unsigned before=freed_pages,wait=waits;
        CHECK(kernel_stack_test_acquire_node(n,&h,&base));
        CHECK(kernel_stack_read(h.slot,&view) && view.generation==h.generation && view.state==STACK_ALLOCATED);
        CHECK(kernel_stack_physical((uintptr_t)base,STACK_TASK_BYTES,&physical));
        CHECK(physical>=node_ranges[n].first && physical+STACK_TASK_BYTES<=node_ranges[n].end);
        CHECK(waits==wait+1 && blocks[block_index(physical)].mapped);
        CHECK(kernel_stack_bind_task(h,700+n,900+n,"node-stack") && kernel_stack_publish(h));
        kernel_stack_retire(h,700+n,900+n);
        CHECK(waits==wait+2 && freed_pages==before+4 && blocks[block_index(physical)].ack);
        CHECK(!kernel_stack_physical((uintptr_t)base,STACK_TASK_BYTES,&physical));
    }
    stack_handle_t unchanged={17,19};void *base=(void *)23;
    CHECK(!kernel_stack_test_acquire_node(2,&unchanged,&base) && unchanged.generation==17 && unchanged.slot==19 && base==(void *)23);
    install_fail=true;unsigned before=freed_pages;
    CHECK(!kernel_stack_test_acquire_node(1,&unchanged,&base) && freed_pages==before+4);
    install_fail=false;context_allowed=false;
    CHECK(!kernel_stack_test_acquire_node(0,&unchanged,&base));context_allowed=true;
    node_plan.source=NUMA_COMPATIBILITY;
    CHECK(!kernel_stack_test_acquire_node(0,&unchanged,&base));
    CHECK(!held_locks && host_if);
    puts("NUMA_STACK_HOST PASS actual_stack_mapper=1 nodes=2 retirement=2 rollback=1 boundary=HOSTED");
    return 0;
}
