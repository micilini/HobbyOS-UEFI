#define ALLOCATOR_CACHE_HOST 1
#define main inherited_heap_main
#include "heap-preparation-host.c"
#undef main
static _Thread_local unsigned operation, mark_count;
static _Thread_local uint64_t first_fit_work, containing_work, prior_site;
static _Thread_local bool active;
static _Thread_local bool cache_ready;
static _Thread_local unsigned refills,drained,full_drains,walks,statistics;
void kpanic(const char *message) { fprintf(stderr,"%s\n",message);abort(); }
bool cpu_local_runtime_ready(void) { return cache_ready; }
bool cpu_local_current_slot(cpu_slot_t *slot)
{ assert(cache_ready && !irq_is_enabled());*slot=0;return true; }
irq_flags_t irq_save(void) { irq_flags_t saved=flags;flags=0;return saved; }
void irq_restore(irq_flags_t saved) { flags=saved; }
void irq_latency_heap_begin(uintptr_t lock,unsigned op,uint64_t pages)
{
    (void)pages;assert(lock==(uintptr_t)&g_heap_lock && held && !flags && !active);
    active=true;operation=op;mark_count=0;prior_site=0;
}
void irq_latency_heap_mark(uintptr_t lock,unsigned site,uint64_t work,uint64_t bytes)
{
    (void)bytes;
    if(!held)return; /* The inherited test directly calls a search helper. */
    assert(lock==(uintptr_t)&g_heap_lock && active && !flags && ++mark_count<=8);
    assert(site!=prior_site && site>=1 && site<=IRQ_HEAP_REFILL);
    if(site==IRQ_HEAP_REFILL){
        assert(prior_site==IRQ_HEAP_FIRST_FIT && work && !bytes);
        ++refills;
    }
    if(prior_site==IRQ_HEAP_REFILL)assert(site==IRQ_HEAP_METADATA);
    if(cache_ready && site==IRQ_HEAP_COALESCE){
        assert(operation==IRQ_HEAP_FREE && prior_site==IRQ_HEAP_POINTER);
        ++drained;
    }
    if(site==IRQ_HEAP_VALIDATE){assert(operation==IRQ_HEAP_INTEGRITY);++walks;}
    if(site==IRQ_HEAP_STATISTICS){assert(operation==IRQ_HEAP_STATS);++statistics;}
    prior_site=site;
    if(site==IRQ_HEAP_FIRST_FIT)first_fit_work=work;
    if(site==IRQ_HEAP_CONTAINMENT)containing_work=work;
}
void irq_latency_heap_end(uintptr_t lock)
{
    assert(lock==(uintptr_t)&g_heap_lock && active && held && !flags && mark_count);
    if(operation==IRQ_HEAP_FREE && mark_count==2*CACHE_BATCH)++full_drains;
    assert(operation>=1 && operation<=7);active=false;
}
int main(void)
{
    int result=inherited_heap_main();assert(!active);
    init_heap();void *p[128];
    for(unsigned i=0;i<128;++i){p[i]=kmalloc(64);assert(p[i]);assert(first_fit_work==i+1);}
    assert(heap_test_free(p[127]) && containing_work==128);
    for(unsigned i=0;i<127;++i)assert(heap_test_free(p[i]));
    assert(heap_validate_integrity());reset();
    init_heap();cache_ready=true;
    for(unsigned i=0;i<CACHE_WIDTH;++i){p[i]=kmalloc(32);assert(p[i]);}
    assert(refills==2);
    for(unsigned i=0;i<CACHE_WIDTH;++i)assert(heap_test_free(p[i]));
    heap_cache_drain();
    assert(drained==CACHE_WIDTH && full_drains==2 && !active && irq_is_enabled());
    walks=statistics=0;
    assert(heap_validate_integrity() && walks==1 && statistics==1);
    assert(!active && !held && !g_heap_used_bytes && irq_is_enabled());
    cache_ready=false;reset();
    puts("Heap actual-C operation checkpoints and node counts: PASS clocks=HOSTED");
    return result;
}

uint64_t irq_latency_host_read_tsc(void) { static _Thread_local uint64_t t;return ++t; }
irq_latency_heap_operation_token_t irq_latency_heap_operation_prepare(uintptr_t lock)
{ assert(lock==(uintptr_t)&g_heap_lock && active && held);return (irq_latency_heap_operation_token_t){.active=true}; }
void irq_latency_heap_operation_publish(const irq_latency_heap_operation_token_t *t,uint64_t a,uint64_t b,uint64_t bytes)
{ assert(t->active && a<b && (bytes==0 || bytes==32) && active && held); }
