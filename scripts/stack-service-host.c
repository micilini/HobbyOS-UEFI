/* Hosted request-state executions for the native raw-audit decoder. */
#define HOBBYOS_SELFTEST 1
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/smp/cpu_request.h"
#include "../kernel/src/smp/smp_topology.h"
#include "../kernel/src/smp/smp_boot.h"
static cpu_request_storage_t request;
static cpu_request_audit_t audit[2];
/* Explicit schema-1 projection for the unchanged historical decoder. The
 * actual current structures are retained separately. This fixture has two
 * CPUs; no high slot, current guest layout or physical execution is claimed. */
static void put(unsigned char *out,size_t at,uint64_t value,unsigned bytes)
{for(unsigned i=0;i<bytes;++i)out[at+i]=(unsigned char)(value>>(8*i));}
static bool execute(void *context,const cpu_request_spec_t *spec,cpu_request_sample_t *sample)
{
    (void)context;sample->cr3=spec->root;return true;
}
static void save(const char *directory,const char *name,const void *data,size_t size)
{
    char path[4096];assert(snprintf(path,sizeof(path),"%s/%s.bin",directory,name)>0);
    FILE *file=fopen(path,"wb");assert(file);assert(fwrite(data,1,size,file)==size);assert(fclose(file)==0);
}
int main(int argc,char **argv)
{
    assert(argc==2);
    uint64_t root=0x123000,completed=2;uint32_t count=2,panic=0;bool overflow=false;
    SmpCpuInfo cpus[HOBBYOS_MAX_CPUS]={0};
    for (unsigned cpu=0;cpu<2;++cpu) {
        cpus[cpu].slot=cpu;cpus[cpu].apic_id=cpu+8;cpus[cpu].state=CPU_STATE_ONLINE;
    }
    cpu_request_spec_t spec={.root=root,.targets=3,.operation=CPU_REQUEST_INVALIDATE,
        .interval={0xffffe00000801000,0xffffe00000804000,4,TLB_PAGES},.apic={8,9}};
    for (unsigned index=0;index<2;++index) {
        assert(cpu_request_admit(&request));assert(cpu_request_publish(&request,&spec)==CPU_REQUEST_OK);
        const cpu_request_spec_t *s=&request.spec;
        audit[index].spec=(cpu_request_audit_spec_t){s->generation,s->root,s->interval,
            (uint32_t)s->target_set.words[0],count,spec.apic,s->operation};
        audit[index].mapping=true;
        assert(cpu_request_handle(&request,0,8,execute,NULL));
        assert(cpu_request_handle(&request,1,9,execute,NULL));
        cpu_request_collect(&request,&audit[index].result);
        audit[index].result.sent=2;audit[index].result.notifications=1;audit[index].result.elapsed_ns=100;
        audit[index].result.timing_schema=CPU_REQUEST_TIMING_SCHEMA;
        assert(cpu_request_complete(&audit[index].result));
        assert(audit[index].result.target_count==count && audit[index].result.ack_count==count);
        assert(cpu_request_retire(&request,true));
    }
    save(argv[1],"current_request",&request,sizeof(request));save(argv[1],"current_audit",audit,sizeof(audit));
    save(argv[1],"current_apics",spec.apic,count*sizeof(spec.apic[0]));
    unsigned char legacy_request[6608]={0},legacy_audit[2][256]={{0}};
    put(legacy_request,440,request.active,8);put(legacy_request,6592,request.next_generation,8);
    put(legacy_request,6600,request.owner,4);put(legacy_request,6604,request.quarantined,1);
    for(unsigned i=0;i<2;++i){
        unsigned char *b=legacy_audit[i];const cpu_request_audit_spec_t *s=&audit[i].spec;
        const cpu_request_result_t *r=&audit[i].result;
        put(b,0,s->generation,8);put(b,8,s->root,8);
        put(b,16,s->interval.first,8);put(b,24,s->interval.last,8);
        put(b,32,s->interval.pages,8);put(b,40,s->interval.strategy,4);put(b,48,s->targets,4);
        for(unsigned cpu=0;cpu<count;++cpu)put(b,52+4*cpu,s->apic[cpu],4);
        put(b,180,s->operation,4);put(b,184,r->status,4);put(b,188,r->requested,4);
        put(b,192,r->acknowledged,4);put(b,196,r->missing,4);put(b,200,r->failed,4);
        put(b,204,r->sent,4);put(b,208,r->send_failed,4);put(b,212,r->admission_spins,4);
        put(b,216,r->notifications,4);put(b,224,r->generation,8);
        put(b,232,r->elapsed_ns,8);put(b,240,r->timing_schema,8);put(b,248,audit[i].mapping,1);
    }
    save(argv[1],"g_request",legacy_request,sizeof(legacy_request));save(argv[1],"g_audit",legacy_audit,sizeof(legacy_audit));
    save(argv[1],"g_kernel_root_physical",&root,sizeof(root));save(argv[1],"g_request_root",&root,sizeof(root));
    save(argv[1],"g_audit_admitted",&completed,sizeof(completed));save(argv[1],"g_audit_completed",&completed,sizeof(completed));
    save(argv[1],"g_audit_overflow",&overflow,sizeof(overflow));save(argv[1],"g_panic_in_progress",&panic,sizeof(panic));
    save(argv[1],"g_cpu_count",&count,sizeof(count));save(argv[1],"g_cpus",cpus,sizeof(cpus));
    puts("STACK_SERVICE_HOST actual_publish_handle_collect_retire=PASS hardware_execution=NONE");
    return 0;
}
