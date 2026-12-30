#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/acpi/numa_plan.h"

/* Real planner, synthetic firmware bytes and mandatory boot inputs. The
 * expected node identities and address sets are stated independently below. */
static unsigned char srat[NUMA_TABLE_BYTES], slit[NUMA_TABLE_BYTES];
static size_t srat_size, slit_size;
static unsigned checks;
typedef struct {
    uint32_t apics[2048], cpus;
    numa_extent_t extents[16];
    unsigned extents_count, allocation_calls, fail_at, live;
    bool invalid_cursor, fail_after_allocation;
} fixture_t;
static fixture_t f;
static void w32(unsigned char *p, uint32_t v) { for (unsigned i=0;i<4;i++) p[i]=(unsigned char)(v>>(8*i)); }
static void w64(unsigned char *p, uint64_t v) { for (unsigned i=0;i<8;i++) p[i]=(unsigned char)(v>>(8*i)); }
static void seal(unsigned char *p, size_t bytes)
{
    w32(p+4,(uint32_t)bytes);p[9]=0;unsigned sum=0;
    for(size_t i=0;i<bytes;i++)sum+=p[i];
    p[9]=(unsigned char)(0u-sum);
}
static void cpu(uint32_t apic,uint32_t domain,bool x2,bool enabled)
{
    unsigned char *p=srat+srat_size;size_t bytes=x2?24:16;memset(p,0,bytes);
    p[0]=x2?2:0;p[1]=(unsigned char)bytes;
    if(x2){w32(p+4,domain);w32(p+8,apic);w32(p+12,enabled);}
    else{p[2]=(unsigned char)domain;p[3]=(unsigned char)apic;w32(p+4,enabled);p[9]=(unsigned char)(domain>>8);p[10]=(unsigned char)(domain>>16);p[11]=(unsigned char)(domain>>24);}
    srat_size+=bytes;
}
static void memory(uint64_t first,uint64_t bytes,uint32_t domain,bool enabled)
{
    unsigned char *p=srat+srat_size;memset(p,0,40);p[0]=1;p[1]=40;
    w32(p+2,domain);w64(p+8,first);w64(p+16,bytes);w32(p+28,enabled);srat_size+=40;
}
static void matrix(unsigned n)
{
    slit_size=44+(size_t)n*n;assert(slit_size<=sizeof(slit));memset(slit,0,slit_size);
    memcpy(slit,"SLIT",4);slit[8]=1;w64(slit+36,n);
    for(unsigned i=0;i<n;i++)for(unsigned j=0;j<n;j++)slit[44+i*n+j]=(i==j)?10:20;
}
static void reset(void)
{
    assert(!f.live);memset(&f,0,sizeof(f));memset(srat,0,sizeof(srat));
    f.cpus=2;f.apics[0]=7;f.apics[1]=4097;
    f.extents[0]=(numa_extent_t){0x100000,0x180000};
    f.extents[1]=(numa_extent_t){0x200000,0x300000};
    f.extents[2]=(numa_extent_t){0x800000,0x880000};f.extents_count=3;
    memcpy(srat,"SRAT",4);srat[8]=3;w32(srat+36,1);srat_size=48;
    cpu(7,42,false,true);cpu(4097,2,true,true);
    memory(0x100000,0x300000,42,true);memory(0x800000,0x200000,2,true);
    matrix(43);slit[44+2*43+42]=21;slit[44+42*43+2]=37;
    seal(srat,srat_size);seal(slit,slit_size);
}
static bool apic(void *ctx,uint32_t slot,uint32_t *out)
{ fixture_t *v=ctx;if(slot>=v->cpus)return false;*out=v->apics[slot];return true; }
static int next(void *ctx,uint64_t *cursor,numa_extent_t *out)
{
    fixture_t *v=ctx;
    if(v->fail_after_allocation && v->allocation_calls)return -1;
    if(*cursor>=v->extents_count)return 0;
    *out=v->extents[*cursor];if(!v->invalid_cursor)++*cursor;return 1;
}
static void *allocate(void *ctx,size_t bytes)
{
    fixture_t *v=ctx;if(++v->allocation_calls==v->fail_at)return NULL;
    assert(bytes && bytes<=NUMA_METADATA_BYTES);void *p=malloc(bytes);assert(p);++v->live;return p;
}
static void release(void *ctx,void *p) { fixture_t *v=ctx;assert(v->live && p);--v->live;free(p); }
static numa_inputs_t inputs(void)
{
    return (numa_inputs_t){.context=&f,.cpus=f.cpus,.ceiling=UINT64_C(0x200000000),
        .cpu_apic=apic,.extent_next=next,.allocate=allocate,.release=release,.budget=NUMA_METADATA_BYTES};
}
static numa_plan_t build(unsigned srat_count,unsigned slit_count)
{
    numa_inputs_t in=inputs();numa_plan_t p={0};
    assert(numa_plan_build(&p,&in,srat,srat_size,srat_count,slit,slit_size,slit_count));
    assert(p.peak_metadata_bytes<=in.budget);return p;
}
static void compatibility(const numa_plan_t *p,numa_reason_t reason)
{
    assert(p->source==NUMA_COMPATIBILITY && p->reason==reason && !p->storage && !f.live);
    assert(p->node_count==1 && p->range_count==f.extents_count);
    numa_node_t n;assert(numa_plan_node(p,0,&n));assert(n.domain==NUMA_NODE_NONE && n.cpus==f.cpus);
    uint64_t total=0;
    for(unsigned i=0;i<f.extents_count;i++) {
        numa_range_t r;assert(numa_plan_range(p,i,&r));
        assert(r.node==0 && r.first==f.extents[i].first && r.end==f.extents[i].end);total+=r.end-r.first;
    }
    assert(n.managed_bytes==total && p->managed_bytes==total);
    for(unsigned i=0;i<f.cpus;i++){uint32_t id,node;assert(numa_plan_cpu(p,i,&id,&node));assert(id==f.apics[i] && node==0);}
    uint8_t d=0;assert(numa_plan_distance(p,0,0,&d) && d==10);++checks;
}
static void expected_pair(const numa_plan_t *p)
{
    assert(p->source==NUMA_SRAT && p->reason==0 && p->node_count==2 && p->range_count==3);
    numa_node_t a,b;assert(numa_plan_node(p,0,&a) && numa_plan_node(p,1,&b));
    assert(a.domain==2 && a.cpus==1 && a.managed_bytes==0x80000);
    assert(b.domain==42 && b.cpus==1 && b.managed_bytes==0x180000);
    uint32_t id,n;assert(numa_plan_cpu(p,0,&id,&n) && id==7 && n==1);
    assert(numa_plan_cpu(p,1,&id,&n) && id==4097 && n==0);
    assert(numa_plan_address(p,0x100001,4095,&n) && n==1);
    n=99;assert(!numa_plan_address(p,0x17ffff,2,&n) && n==99);
    assert(!numa_plan_address(p,UINT64_MAX,2,&n));
    assert(!numa_plan_address(p,0x180000,1,&n));
    assert(!numa_plan_cpu(p,2,&id,&n));
    assert(!numa_plan_node(p,2,&a));++checks;
}
static void positive(void)
{
    reset();numa_plan_t p=build(1,1);expected_pair(&p);
    uint8_t d;assert(numa_plan_distance(&p,0,1,&d)&&d==21);
    assert(numa_plan_distance(&p,1,0,&d)&&d==37);
    assert(numa_plan_distance(&p,0,0,&d)&&d==10);
    assert(p.distance_source==NUMA_DISTANCE_SLIT);numa_plan_destroy(&p);assert(!f.live);
    reset();slit[44+2*43+42]=255;seal(slit,slit_size);p=build(1,1);
    assert(numa_plan_distance(&p,0,1,&d)&&d==255);numa_plan_destroy(&p);++checks;
    reset();p=build(1,0);expected_pair(&p);assert(p.distance_reason==NUMA_REASON_ABSENT);
    assert(numa_plan_distance(&p,1,0,&d)&&d==20);numa_plan_destroy(&p);
    reset();cpu(123,0xabcdefu,true,false);memory(UINT64_MAX,UINT64_MAX,99,false);
    srat[srat_size++]=99;srat[srat_size++]=2;seal(srat,srat_size);
    p=build(1,1);expected_pair(&p);numa_plan_destroy(&p);
}
static void refusals(void)
{
    numa_plan_t p;
    reset();p=build(0,1);compatibility(&p,NUMA_REASON_ABSENT);
    reset();p=build(2,1);compatibility(&p,NUMA_REASON_TABLE_COUNT);
    for(unsigned kind=0;kind<9;kind++) {
        reset();numa_reason_t reason=NUMA_REASON_ENTRY;
        if(kind==0){srat[9]^=1;reason=NUMA_REASON_CHECKSUM;}
        if(kind==1){srat[8]=0;seal(srat,srat_size);reason=NUMA_REASON_REVISION;}
        if(kind==2){srat[8]=4;seal(srat,srat_size);reason=NUMA_REASON_REVISION;}
        if(kind==3){srat[49]=0;seal(srat,srat_size);}
        if(kind==4){srat[49]=1;seal(srat,srat_size);}
        if(kind==5){srat[49]=15;seal(srat,srat_size);}
        if(kind==6){srat[36]=2;seal(srat,srat_size);reason=NUMA_REASON_HEADER;}
        if(kind==7){srat[0]='X';seal(srat,srat_size);reason=NUMA_REASON_HEADER;}
        if(kind==8){srat[56]=1;seal(srat,srat_size);}
        p=build(1,1);compatibility(&p,reason);
    }
    reset();cpu(7,2,true,true);seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_CPU_CONFLICT);
    reset();cpu(7,42,false,true);seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_CPU_CONFLICT);
    reset();memory(0x200000,0x400000,2,true);seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_MEMORY_CONFLICT);
    reset();memory(UINT64_MAX-4095,8192,2,true);seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_RANGE);
    reset();memory(0x400000,0,2,true);seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_RANGE);
    reset();w32(srat+64+12,0);seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_CPU_COVERAGE);
    reset();f.extents[2].end=0xb00000;p=build(1,1);compatibility(&p,NUMA_REASON_MEMORY_COVERAGE);
    reset();srat[srat_size++]=99;seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_ENTRY);
    for(unsigned failure=1;failure<=2;failure++) {
        reset();f.fail_at=failure;p=build(1,1);compatibility(&p,NUMA_REASON_ALLOCATION);
    }
    reset();numa_inputs_t in=inputs();in.budget=0;p=(numa_plan_t){0};
    assert(numa_plan_build(&p,&in,srat,srat_size,1,slit,slit_size,1));compatibility(&p,NUMA_REASON_BUDGET);
    reset();in=inputs();in.cpus=0;p=(numa_plan_t){0};assert(!numa_plan_build(&p,&in,srat,srat_size,1,slit,slit_size,1));++checks;
    reset();f.invalid_cursor=true;in=inputs();p=(numa_plan_t){0};assert(!numa_plan_build(&p,&in,srat,srat_size,1,slit,slit_size,1));++checks;
    reset();f.apics[1]=7;in=inputs();p=(numa_plan_t){0};assert(!numa_plan_build(&p,&in,srat,srat_size,1,slit,slit_size,1));++checks;
    reset();size_t original=srat_size;
    for(size_t available=0;available<original;available++) {
        in=inputs();p=(numa_plan_t){0};
        assert(numa_plan_build(&p,&in,srat,available,1,slit,slit_size,1));compatibility(&p,NUMA_REASON_HEADER);
    }
}
static void distance_refusals(void)
{
    for(unsigned i=0;i<7;i++) {
        reset();numa_reason_t reason=NUMA_REASON_DISTANCE;
        if(i==0)slit[44]=11;
        if(i==1)slit[45]=10;
        if(i==2)w64(slit+36,UINT64_MAX);
        if(i==3)slit[8]=2;
        if(i==4)matrix(2);
        if(i==5)slit_size--;
        if(i!=6)seal(slit,slit_size);else slit[9]^=1;
        if(i==2 || i==5)reason=NUMA_REASON_RANGE;
        if(i==3)reason=NUMA_REASON_REVISION;
        if(i==4)reason=NUMA_REASON_DOMAIN;
        if(i==6)reason=NUMA_REASON_CHECKSUM;
        numa_plan_t p=build(1,1);expected_pair(&p);
        assert(p.distance_source==NUMA_DISTANCE_DEFAULT && p.distance_reason==reason);
        numa_plan_destroy(&p);
    }
    reset();numa_plan_t p=build(1,2);expected_pair(&p);
    assert(p.distance_reason==NUMA_REASON_TABLE_COUNT);numa_plan_destroy(&p);
}
static void geometry(void)
{
    reset();srat_size=48;cpu(7,8,false,true);cpu(4097,99,true,true);
    memory(0,0x1000000,8,true);seal(srat,srat_size);
    numa_plan_t p=build(1,0);numa_node_t n;
    assert(p.source==NUMA_SRAT && p.node_count==2);
    assert(numa_plan_node(&p,1,&n) && n.domain==99 && n.cpus==1 && n.managed_bytes==0);
    numa_plan_destroy(&p);++checks;
    reset();srat_size=48;cpu(7,8,false,true);cpu(4097,8,true,true);
    memory(0,0x1000000,99,true);seal(srat,srat_size);p=build(1,0);
    assert(p.source==NUMA_SRAT && p.node_count==2);
    assert(numa_plan_node(&p,1,&n) && n.domain==99 && n.cpus==0 && n.managed_bytes==0x200000);
    numa_plan_destroy(&p);++checks;
    reset();f.cpus=1;f.apics[0]=7;srat_size=48;srat[8]=1;cpu(7,0x1234002a,false,true);
    memory(0,0x1000000,0x1234002a,true);seal(srat,srat_size);p=build(1,0);
    assert(p.source==NUMA_SRAT && p.node_count==1 && numa_plan_node(&p,0,&n) && n.domain==42);
    numa_plan_destroy(&p);++checks;
    reset();f.cpus=1;f.apics[0]=7;f.extents_count=1;f.extents[0]=(numa_extent_t){0x101000,0x103000};
    srat_size=48;cpu(7,0xffffffffu,false,true);memory(0x100001,0x3ffe,0xffffffffu,true);
    seal(srat,srat_size);p=build(1,0);
    assert(p.source==NUMA_SRAT && p.managed_bytes==8192 && p.nodes[0].domain==UINT32_MAX);
    numa_plan_destroy(&p);++checks;
    f.extents[0].first=0x100000;p=build(1,0);compatibility(&p,NUMA_REASON_MEMORY_COVERAGE);
    reset();f.cpus=2048;srat_size=48;
    for(unsigned i=0;i<f.cpus;i++){f.apics[i]=1000+8*i;cpu(f.apics[i],i%2,true,true);}
    memory(0x100000,0x300000,0,true);memory(0x800000,0x200000,1,true);seal(srat,srat_size);
    p=build(1,0);assert(p.source==NUMA_SRAT && p.node_count==2 && p.inputs.cpus==2048);
    assert(p.nodes[0].cpus==1024 && p.nodes[1].cpus==1024);numa_plan_destroy(&p);++checks;
    reset();f.extents[2]=(numa_extent_t){UINT64_C(0x100800000),UINT64_C(0x100880000)};
    srat_size=48;cpu(7,42,false,true);cpu(4097,2,true,true);
    memory(0x100000,0x300000,42,true);memory(UINT64_C(0x100800000),0x200000,2,true);seal(srat,srat_size);
    p=build(1,0);assert(p.source==NUMA_SRAT && p.ranges[2].first>UINT32_MAX);numa_plan_destroy(&p);++checks;
}
static void resources(void)
{
    reset();f.fail_after_allocation=true;numa_plan_t p={0};numa_inputs_t in=inputs();
    assert(!numa_plan_build(&p,&in,srat,srat_size,1,slit,slit_size,1));
    assert(!f.live && p.source==NUMA_UNREADY);++checks;
    reset();f.cpus=512;srat_size=48;
    for(unsigned i=0;i<f.cpus;i++){f.apics[i]=1000+8*i;cpu(f.apics[i],i,true,true);}
    memory(0x100000,0x300000,0,true);memory(0x800000,0x200000,511,true);
    seal(srat,srat_size);matrix(512);seal(slit,slit_size);
    in=inputs();in.budget=20000;p=(numa_plan_t){0};
    assert(numa_plan_build(&p,&in,srat,srat_size,1,slit,slit_size,1));
    assert(p.source==NUMA_SRAT && p.node_count==512 && p.distance_source==NUMA_DISTANCE_DEFAULT &&
           p.distance_reason==NUMA_REASON_BUDGET && p.peak_metadata_bytes<=20000);
    numa_plan_destroy(&p);++checks;
    reset();for(unsigned i=0;i<4093;i++){srat[srat_size++]=99;srat[srat_size++]=2;}
    seal(srat,srat_size);p=build(1,1);compatibility(&p,NUMA_REASON_BUDGET);
}
int main(void)
{
    positive();refusals();distance_refusals();geometry();resources();assert(!f.live);
    printf("PASS actual_numa_planner checks=%u max_logical_inputs=2048 no_hardware_execution=1\n",checks);
    return 0;
}
