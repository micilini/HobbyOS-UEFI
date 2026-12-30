/* Actual C16 exporter. CPU responses/IRQ/UART are explicit hosted seams;
 * the real request service is covered separately by capacity-host/runtime. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#define IO_H
static uint8_t inb(uint16_t p) { assert(p==0x402); return 0xe9; }
static void outb(uint16_t p, uint8_t c);
#ifndef TLB_CAPACITY_SOURCE
#define TLB_CAPACITY_SOURCE "../kernel/src/memory/tlb_fixture.c"
#endif
#include TLB_CAPACITY_SOURCE
static char trace[1024*1024];
static size_t used;
uint32_t g_cpu_count;
uint64_t paging_kernel_root_physical(void) { return 0x1000; }
bool cpu_request_timing_format(char *out,size_t size,uint64_t generation,uint64_t root,
                              uint32_t target,const cpu_request_timing_t *timing)
{ (void)out;(void)size;(void)generation;(void)root;(void)target;(void)timing;assert(!"legacy timing path");return false; }
static void outb(uint16_t p, uint8_t c)
{ assert(p==0x402 && used+1<sizeof(trace)); trace[used++]=(char)c; trace[used]=0; }
int kvsnprintf(char *out,size_t n,const char *fmt,va_list ap)
{ return vsnprintf(out,n,fmt,ap); }
int ksnprintf(char *out,size_t n,const char *fmt,...)
{ va_list ap;va_start(ap,fmt);int r=vsnprintf(out,n,fmt,ap);va_end(ap);return r; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock) { assert(lock==&g_trace_lock);return 512; }
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t f) { assert(lock==&g_trace_lock && f==512); }
void serial_write_all(const char *s) { (void)s;assert(!"unexpected UART"); }
uint32_t tasktest_transport_crc32(const char *text,uint32_t bytes)
{
    uint32_t crc=UINT32_MAX;
    for(uint32_t i=0;i<bytes;++i) {
        crc^=(unsigned char)text[i];
        for(unsigned b=0;b<8;++b)crc=(crc>>1)^(0xedb88320u&-(crc&1));
    }
    return ~crc;
}
static void reset(void) { used=0;trace[0]=0;g_trace_records=g_trace_bytes=g_proof_port_bytes=0;g_trace_digest=TLB_TRACE_FNV_OFFSET; }
static void check_members(const fixture_operation_t *op)
{
    const char *next=strchr(trace,'\n');assert(next);++next;
    unsigned seen=0;
    while (*next) {
        unsigned long long value,root;
        unsigned loads,success;
        int offset=0;
        assert(sscanf(next,"[TLB][CAPSET] generation=7 value=0x%llx root=0x%llx loads=%u success=%u members=%n",
                      &value,&root,&loads,&success,&offset)==4 && offset);
        next+=offset;
        unsigned count=0;
        for (;;) {
            unsigned slot,apic;
            assert(sscanf(next,"%u:%u%n",&slot,&apic,&offset)==2);
            assert(seen<g_cpu_count && ++count<=16);
            const cpu_request_sample_t *s=&op->cpus[seen++];
            assert(slot==s->slot && apic==s->apic);
            assert(value==s->value && root==s->cr3 && loads==s->loads && success==s->success);
            next+=offset;
            if (*next!=',') break;
            ++next;
        }
        assert(!strncmp(next," crc=",5));
        next=strchr(next,'\n');assert(next);++next;
    }
    assert(seen==g_cpu_count);
    assert(used==g_trace_bytes && used==g_proof_port_bytes);
    uint64_t digest=TLB_TRACE_FNV_OFFSET;
    for (size_t i=0;i<used;++i) digest=(digest^(unsigned char)trace[i])*TLB_TRACE_FNV_PRIME;
    assert(digest==g_trace_digest);
}
int main(int argc,char **argv)
{
    assert(argc==2);g_cpu_count=(uint32_t)strtoul(argv[1],NULL,10);
    assert(g_cpu_count && g_cpu_count<=HOBBYOS_MAX_CPUS);
    g_capacity_profile=true;g_invocation=1;
    fixture_operation_t *op=&g_windows[0].operations[0];
    uint32_t low=g_cpu_count>=32?UINT32_MAX:((1u<<g_cpu_count)-1);
    op->result=(cpu_request_result_t){.generation=7,.target_count=g_cpu_count,.ack_count=g_cpu_count,
        .requested=low,.acknowledged=low,.notifications=g_cpu_count-1,.elapsed_ns=100};
    for(unsigned i=0;i<g_cpu_count;++i)
        op->cpus[i]=(cpu_request_sample_t){.slot=i,.apic=i*3+7,.value=0x1234,.cr3=0x1000,.loads=65,.success=true};
    tlb_interval_t interval={.first=TLB_FIXTURE_BASE,.last=TLB_FIXTURE_BASE+64*4096u,.pages=65,.strategy=TLB_CONTEXT};
    reset();assert(emit_operation(0,0,0,&interval));
    check_members(op);
    assert(g_trace_records==1+(g_cpu_count+15)/16);
    fwrite(trace,1,used,stdout);
    if (g_cpu_count>16) {
        cpu_request_sample_t original=op->cpus[7];
        for (unsigned change=0;change<5;++change) {
            if (change==0) op->cpus[7].value=UINT64_MAX;
            if (change==1) op->cpus[7].cr3=UINT64_MAX;
            if (change==2) op->cpus[7].loads=UINT32_MAX;
            if (change==3) op->cpus[7].success=false;
            if (change==4) op->cpus[7].apic=UINT32_MAX;
            reset();assert(emit_operation(0,0,0,&interval));check_members(op);
            op->cpus[7]=original;
        }
    }
    op->result.ack_count--;reset();assert(!emit_operation(0,0,0,&interval));op->result.ack_count++;
    op->result.missing_count=1;reset();assert(!emit_operation(0,0,0,&interval));op->result.missing_count=0;
    op->result.failed_count=1;reset();assert(!emit_operation(0,0,0,&interval));op->result.failed_count=0;
    op->result.send_failure_count=1;reset();assert(!emit_operation(0,0,0,&interval));op->result.send_failure_count=0;
    op->result.status=CPU_REQUEST_TIMEOUT;reset();assert(!emit_operation(0,0,0,&interval));op->result.status=CPU_REQUEST_OK;
    op->result.target_count=op->result.ack_count=g_cpu_count-1;reset();assert(!emit_operation(0,0,0,&interval));
    fprintf(stderr,"TLB_CAPACITY_HOST PASS cpus=%u negative_counts=6 privileged=SUBSTITUTED\n",g_cpu_count);
    return 0;
}
