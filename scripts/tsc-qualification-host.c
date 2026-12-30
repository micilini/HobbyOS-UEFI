/* Independent hosted integer oracle for the actual freestanding arithmetic. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/core/tsc_qualification.h"

static uint64_t state = UINT64_C(0x15480400170abced);
static uint64_t random_word(void)
{
    state ^= state << 13; state ^= state >> 7; state ^= state << 17; return state;
}

static void arithmetic(void)
{
    for (unsigned i=0;i<100000;++i) {
        uint64_t a=random_word(),b=random_word(),d=random_word()|1;
        for (unsigned ceiling=0;ceiling<2;++ceiling) {
            uint64_t value=123;
            __uint128_t product=(__uint128_t)a*b;
            __uint128_t expected=product/d+(ceiling && product%d!=0);
            bool valid=tsc_muldiv(a,b,d,ceiling,&value);
            assert(valid==(expected<=UINT64_MAX));
            assert(valid ? value==(uint64_t)expected : value==123);
        }
    }
    uint64_t value=17;
    assert(!tsc_muldiv(1,2,0,false,&value) && value==17);
    assert(!tsc_muldiv(1,2,1,false,NULL));
    assert(!tsc_muldiv(UINT64_MAX,UINT64_MAX,UINT64_MAX-1,true,&value) && value==17);
    for (uint64_t f=TSC_MIN_HZ;f<TSC_MAX_HZ;f=f*13/7+1) {
        tsc_conversion_t c;
        assert(tsc_conversion_prepare(f,17,1000,&c));
        for(unsigned i=0;i<4096;++i) {
            uint64_t counter=random_word();
            if(counter<17)counter=17;
            __uint128_t expected=((__uint128_t)(counter-17)*c.multiplier>>32)+1000;
            value=123;
            bool valid=tsc_convert(&c,counter,&value);
            assert(valid==(expected<UINT64_MAX));
            assert(valid ? value==(uint64_t)expected : value==123);
        }
    }
    tsc_conversion_t c,unchanged;
    memset(&c,0xa7,sizeof(c));unchanged=c;
    assert(!tsc_conversion_prepare(0,1,1,&c) && !memcmp(&c,&unchanged,sizeof(c)));
    assert(!tsc_conversion_prepare(TSC_MAX_HZ+1,1,1,&c));
    assert(tsc_conversion_prepare(3000000000ULL,1000,2000,&c));
    assert(tsc_convert(&c,1001,&value) && value==2000);
    value=99;assert(!tsc_convert(&c,999,&value) && value==99);
    c.origin_ns=UINT64_MAX-1;assert(!tsc_convert(&c,100000,&value) && value==99);
}

static tsc_reference_t point(uint64_t ns)
{
    return (tsc_reference_t){.before=ns*3-3,.after=ns*3+3,
        .ns=ns,.ticks=ns/10,.period_fs=10000000,.mode=1,.valid=1};
}

static void frequency(void)
{
    uint64_t lo=71,hi=72;
    assert(tsc_announced_rate(2,250,24000000,&lo,&hi) && lo==3000000000ULL && hi==lo);
    assert(!tsc_announced_rate(0,250,24000000,&lo,&hi));
    assert(!tsc_announced_rate(2,0,24000000,&lo,&hi));
    assert(!tsc_announced_rate(2,250,0,&lo,&hi));
    assert(!tsc_announced_rate(1,UINT32_MAX,UINT32_MAX,&lo,&hi));
    assert(lo==3000000000ULL && hi==lo);
    tsc_reference_t a=point(1000000),b=point(21000000);
    assert(tsc_frequency_interval(&a,&b,&lo,&hi));
    assert(lo==((b.before-a.after)*1000000000ULL)/(20000000+20));
    assert(hi==((b.after-a.before)*1000000000ULL+20000000-20-1)/(20000000-20));
    assert(tsc_rate_contains(lo,hi,3000000000ULL));
    assert(tsc_reference_classify(&a,&b,3000000000ULL)==TSC_REFERENCE_ACCEPTED);
    assert(tsc_reference_classify(&a,&b,3100000000ULL)==TSC_REFERENCE_MISMATCH);
    b.after+=1000000;
    assert(tsc_reference_classify(&a,&b,3000000000ULL)==TSC_REFERENCE_UNCERTAIN);
    b=point(21000000);b.ns=a.ns;
    assert(tsc_reference_classify(&a,&b,3000000000ULL)==TSC_REFERENCE_INVALID);
    b=point(21000000);b.ticks=a.ticks;
    assert(!tsc_frequency_interval(&a,&b,&lo,&hi));
    b=point(21000000);b.mode=2;
    assert(!tsc_frequency_interval(&a,&b,&lo,&hi));
    b=point(21000000);b.period_fs++;
    assert(!tsc_frequency_interval(&a,&b,&lo,&hi));
    b=point(21000000);b.valid=0;
    assert(!tsc_reference_valid(&b,3000000000ULL));
    assert(!tsc_rate_contains(3000000000ULL,3009000000ULL,3000000000ULL));
}

static void candidate_centers(void)
{
    for(unsigned i=0;i<100000;++i) {
        uint64_t center=TSC_MIN_HZ+random_word()%(TSC_MAX_HZ-TSC_MIN_HZ+1);
        uint64_t span=center/200+1;
        uint64_t a=center-random_word()%span,b=center+random_word()%span;
        if(a<TSC_MIN_HZ)a=TSC_MIN_HZ;
        if(b>TSC_MAX_HZ)b=TSC_MAX_HZ;
        uint64_t lo=71,hi=72;
        bool valid=tsc_rate_candidate_interval(a,b,&lo,&hi);
        uint64_t expected_lo=(uint64_t)(((__uint128_t)b*1000000+1000999)/1001000);
        uint64_t expected_hi=(uint64_t)((__uint128_t)a*1000000/999000);
        if(expected_lo<TSC_MIN_HZ)expected_lo=TSC_MIN_HZ;
        if(expected_hi>TSC_MAX_HZ)expected_hi=TSC_MAX_HZ;
        assert(valid==(expected_lo<=expected_hi));
        if(!valid){assert(lo==71 && hi==72);continue;}
        assert(lo==expected_lo && hi==expected_hi);
        assert(tsc_rate_contains(a,b,lo) && tsc_rate_contains(a,b,hi));
        if(lo>TSC_MIN_HZ)assert(!tsc_rate_contains(a,b,lo-1));
        if(hi<TSC_MAX_HZ)assert(!tsc_rate_contains(a,b,hi+1));
    }
    uint64_t lo=71,hi=72;
    assert(!tsc_rate_candidate_interval(TSC_MIN_HZ-1,TSC_MIN_HZ,&lo,&hi));
    assert(!tsc_rate_candidate_interval(TSC_MAX_HZ,TSC_MAX_HZ+1,&lo,&hi));
    assert(!tsc_rate_candidate_interval(TSC_MIN_HZ+1,TSC_MIN_HZ,&lo,&hi));
    assert(!tsc_rate_candidate_interval(TSC_MIN_HZ,TSC_MIN_HZ,NULL,&hi));
    assert(!tsc_rate_candidate_interval(TSC_MIN_HZ,TSC_MIN_HZ,&lo,NULL));
    assert(lo==71 && hi==72);
    assert(!tsc_rate_candidate_interval(2000000000ULL,3000000000ULL,&lo,&hi));
    assert(lo==71 && hi==72);
}

static void offsets(void)
{
    for(int64_t shift=-1000;shift<=1000;++shift) {
        tsc_exchange_t x={.bsp_send=100000,.bsp_receive=100100,
            .ap_receive=(uint64_t)(100010+shift),.ap_send=(uint64_t)(100090+shift),
            .generation=1,.ack=1,.slot=7,.apic=43};
        int64_t lo=123,hi=456;
        assert(tsc_exchange_bounds(&x,1,7,43,100100,&lo,&hi));
        assert(lo<=shift && hi>=shift && lo==shift-11 && hi==shift+11);
        assert(tsc_pair_qualified(lo,hi,3000000000ULL));
        assert(!tsc_exchange_bounds(&x,2,7,43,100100,&lo,&hi));
        assert(!tsc_exchange_bounds(&x,1,8,43,100100,&lo,&hi));
        assert(!tsc_exchange_bounds(&x,1,7,44,100100,&lo,&hi));
        assert(!tsc_exchange_bounds(&x,1,7,43,100099,&lo,&hi));
        x.ack=0;assert(!tsc_exchange_bounds(&x,1,7,43,100100,&lo,&hi));
        x.ack=1;x.ap_send=x.ap_receive-1;
        assert(!tsc_exchange_bounds(&x,1,7,43,100100,&lo,&hi));
    }
    assert(!tsc_pair_qualified(-160000,1,3000000000ULL));
    assert(!tsc_pair_qualified(-1,160000,3000000000ULL));
    assert(!tsc_pair_qualified(1,-1,3000000000ULL));
    int64_t value=3;
    assert(tsc_signed_difference(1,8,&value) && value==-7);
    assert(!tsc_signed_difference(0,UINT64_MAX,&value) && value==-7);
    assert(!tsc_signed_difference(UINT64_MAX,0,&value) && value==-7);
}

int main(void)
{
    arithmetic();frequency();candidate_centers();offsets();
    puts("TSC_QUALIFICATION PASS muldiv=200000 independent_division=1 conversion=checked offsets=2001 privilege=none");
    return 0;
}
