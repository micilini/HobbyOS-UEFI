#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/core/pvclock.h"

static pvclock_page_t shared;
static uint64_t counter;
static unsigned reads, action;

uint64_t irq_latency_host_read_tsc(void)
{
    ++reads;
    if (action == 1 || (action == 2 && reads == 1)) shared.version += 2;
    if (action == 3) shared.version |= 1;
    if (action == 4) { shared.version += 2; shared.ns_anchor += 1000; }
    if (action == 5) {
        shared.flags |= PVCLOCK_FLAG_STOPPED;
        if (reads > 1) shared.version += 2;
    }
    if (action == 6 && reads == 1) shared.flags |= 4;
    return counter;
}

static pvclock_page_t page(void)
{
    return (pvclock_page_t){.version=2,.tsc_anchor=100,.ns_anchor=1000,
        .multiplier=UINT32_C(0x80000000),.shift=1,.flags=PVCLOCK_FLAG_STABLE};
}

static pvclock_reference_t point(uint64_t ns)
{
    return (pvclock_reference_t){
        .before={.tsc=ns-100,.ns=ns-100,.version=2,.multiplier=0x80000000,
                 .shift=1,.flags=PVCLOCK_FLAG_STABLE},
        .after={.tsc=ns+100,.ns=ns+100,.version=2,.multiplier=0x80000000,
                .shift=1,.flags=PVCLOCK_FLAG_STABLE},
        .ticks=ns/10,.ns=ns,.period_fs=10000000,.mode=1,.valid=true};
}

static void reference_classification(void)
{
    /* Raw CPU-local endpoints from the retained export-time panic capture. */
    const pvclock_reference_t previous={
        .before={.tsc=400773744447,.ns=153470226818,.version=10,.multiplier=3289650196,
                 .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .after={.tsc=400773946475,.ns=153470304188,.version=10,.multiplier=3289650196,
                .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .ticks=15260256146,.ns=152602561460,.period_fs=10000000,.mode=1,.valid=true};
    const pvclock_reference_t current={
        .before={.tsc=403387664729,.ns=154471268593,.version=10,.multiplier=3289650196,
                 .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .after={.tsc=403416690783,.ns=154482384575,.version=10,.multiplier=3289650196,
                .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .ticks=15361467006,.ns=153614670060,.period_fs=10000000,.mode=1,.valid=true};
    assert(!pvclock_reference_drift(&previous,&current));
    assert(pvclock_reference_classify(&previous,&current)==PVCLOCK_REFERENCE_UNCERTAIN);
    pvclock_reference_t a=point(1000000),b=point(1001000000);
    assert(pvclock_reference_drift(&a,&b));
    assert(pvclock_reference_classify(&a,&b)==PVCLOCK_REFERENCE_ACCEPTED);
    for (unsigned mutation=0;mutation<11;++mutation) {
        pvclock_reference_t bad=b;
        if(mutation==0)bad.valid=false;
        if(mutation==1)bad.period_fs+=1;
        if(mutation==2)bad.mode=2;
        if(mutation==3)bad.before.multiplier=bad.after.multiplier=1;
        if(mutation==4)bad.before.shift=bad.after.shift=-1;
        if(mutation==5)bad.before.ns=a.after.ns;
        if(mutation==6)bad.before.tsc=a.after.tsc;
        if(mutation==7)bad.ticks=a.ticks;
        if(mutation==8)bad.ns=a.ns;
        if(mutation==9)bad.after.flags=3;
        if(mutation==10)bad.before.version=3;
        assert(pvclock_reference_classify(&a,&bad)==PVCLOCK_REFERENCE_INVALID);
    }
    for (int direction=-1;direction<=1;direction+=2) {
        pvclock_reference_t bad=b;
        bad.before.ns+=direction*INT64_C(20000000);
        bad.after.ns+=direction*INT64_C(20000000);
        assert(pvclock_reference_classify(&a,&bad)==PVCLOCK_REFERENCE_MISMATCH);
    }
    b.after.ns+=20000000;b.after.tsc+=20000000;
    assert(pvclock_reference_classify(&a,&b)==PVCLOCK_REFERENCE_UNCERTAIN);
    assert(!pvclock_reference_drift(&a,&b));
    assert(pvclock_reference_classify(NULL,&b)==PVCLOCK_REFERENCE_INVALID);
    assert(pvclock_reference_classify(&a,NULL)==PVCLOCK_REFERENCE_INVALID);
}

int main(void)
{
    reference_classification();
    uint32_t bits=PVCLOCK_FEATURE_SYSTEM_TIME|PVCLOCK_FEATURE_STABLE;
    assert(pvclock_features(0x40000001,0x4b4d564b,0x564b4d56,0x4d,bits));
    assert(!pvclock_features(0x40000000,0x4b4d564b,0x564b4d56,0x4d,bits));
    assert(!pvclock_features(0x40000001,0x4b4d564a,0x564b4d56,0x4d,bits));
    assert(!pvclock_features(0x40000001,0x4b4d564b,0x564b4d56,0x4d,8));
    assert(!pvclock_features(0x40000001,0x4b4d564b,0x564b4d56,0x4d,1<<24));
    pvclock_page_t p=page();uint64_t ns=99;
    assert(pvclock_interpolate(&p,12345,&ns)==PVCLOCK_OK && ns==13245);
    p.shift=-1;
    assert(pvclock_interpolate(&p,12345,&ns)==PVCLOCK_OK && ns==4061);
    p.shift=0;p.multiplier=0x55555555;
    assert(pvclock_interpolate(&p,1000100,&ns)==PVCLOCK_OK && ns==334333);
    p.multiplier=UINT32_MAX;
    assert(pvclock_interpolate(&p,UINT64_C(4294967396),&ns)==PVCLOCK_OK && ns==UINT64_C(4294968295));
    p=page();p.shift=63;
    assert(pvclock_interpolate(&p,101,&ns)==PVCLOCK_OK && ns==UINT64_C(4611686018427388904));
    ns=99;assert(pvclock_interpolate(&p,102,&ns)==PVCLOCK_OVERFLOW && ns==99);
    for (int shift=-128;shift<=127;++shift) {
        p=page();p.shift=(int8_t)shift;ns=99;
        pvclock_status_t s=pvclock_interpolate(&p,100,&ns);
        if (shift<=-64 || shift>=64) assert(s==PVCLOCK_INVALID && ns==99);
        else assert(s==PVCLOCK_OK && ns==1000);
    }
    for (unsigned mutation=0;mutation<9;++mutation) {
        p=page();uint64_t t=200;ns=99;
        if(mutation==0)p.version=0;
        if(mutation==1)p.version=3;
        if(mutation==2)p.multiplier=0;
        if(mutation==3)p.flags=0;
        if(mutation==4)p.flags=5;
        if(mutation==5)p.flags=3;
        if(mutation==6)t=99;
        if(mutation==7)p.ns_anchor=UINT64_MAX;
        if(mutation==8)p.shift=64;
        assert(pvclock_interpolate(&p,t,&ns)!=PVCLOCK_OK && ns==99);
    }
    assert(!pvclock_apply_offset(UINT64_MAX,1,&ns));
    assert(!pvclock_apply_offset(0,-1,&ns));
    assert(pvclock_apply_offset(UINT64_C(1)<<63,INT64_MIN,&ns) && ns==0);
    assert(!pvclock_apply_offset((UINT64_C(1)<<63)-1,INT64_MIN,&ns));
    assert(pvclock_apply_offset(1234,-234,&ns) && ns==1000);
    assert(pvclock_apply_offset(1000,234,&ns) && ns==1234);

    for (action=0;action<=4;++action) {
        shared=page();counter=1000;reads=0;
        pvclock_sample_t s;memset(&s,0xa5,sizeof(s));pvclock_sample_t before=s;
        pvclock_status_t status=pvclock_snapshot(&shared,&s);
        if(action==0 || action==2) {
            assert(status==PVCLOCK_OK && s.ns==1900 && s.tsc==1000);
            assert(reads==(action==2?2u:1u) && s.retries==reads-1);
        } else {
            assert(status==PVCLOCK_BUSY && !memcmp(&s,&before,sizeof(s)));
            assert(reads==(action==3?1u:PVCLOCK_SNAPSHOT_ATTEMPTS));
        }
    }
    shared=page();shared.version=3;reads=0;
    pvclock_sample_t s={0};assert(pvclock_snapshot(&shared,&s)==PVCLOCK_BUSY && !reads);
    shared=page();shared.flags=3;action=0;reads=0;
    assert(pvclock_snapshot(&shared,&s)==PVCLOCK_OK && reads==2 &&
           shared.flags==PVCLOCK_FLAG_STABLE && s.flags==PVCLOCK_FLAG_STABLE && s.stopped && s.ns==1900);
    shared=page();shared.flags=3;action=5;reads=0;
    memset(&s,0xa5,sizeof(s));pvclock_sample_t retained=s;
    assert(pvclock_snapshot(&shared,&s)==PVCLOCK_BUSY && reads==PVCLOCK_SNAPSHOT_ATTEMPTS &&
           !memcmp(&s,&retained,sizeof(s)));
    shared=page();shared.flags=3;action=6;reads=0;
    assert(pvclock_snapshot(&shared,&s)==PVCLOCK_INVALID && shared.flags==5 && reads==2 &&
           !memcmp(&s,&retained,sizeof(s)));

    pvclock_reference_t a=point(1000000),b=point(21000000);
    int64_t lo=9,hi=9;
    assert(pvclock_reference_bounds(&a,&lo,&hi) && lo==-110 && hi==110);
    assert(pvclock_reference_rate(&a,&b));
    assert(pvclock_reference_resume(&a,&b));
    pvclock_reference_t resumed=b;
    resumed.before.ns+=300000;resumed.after.ns+=300000;
    assert(!pvclock_reference_resume(&a,&resumed));
    resumed=b;resumed.before.multiplier=resumed.after.multiplier=1;
    assert(!pvclock_reference_resume(&a,&resumed));
    resumed=b;resumed.before.flags=3;
    assert(!pvclock_reference_resume(&a,&resumed));
    assert(!pvclock_reference_resume(&b,&a));
    /* Exact endpoint values from the retained four-CPU pause failure. */
    pvclock_reference_t captured_before={
        .before={.tsc=14636820168,.ns=5083412324,.version=28,.multiplier=3289650196,
                 .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .after={.tsc=14636970562,.ns=5083469919,.version=28,.multiplier=3289650196,
                .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .ticks=430379988,.ns=4303799880,.period_fs=10000000,.mode=1,.valid=true};
    pvclock_reference_t captured_after={
        .before={.tsc=14790055084,.ns=5096162679,.version=30,.multiplier=3289650196,
                 .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .after={.tsc=14790251830,.ns=5096238026,.version=30,.multiplier=3289650196,
                .shift=-1,.flags=PVCLOCK_FLAG_STABLE},
        .ticks=431629507,.ns=4316295070,.period_fs=10000000,.mode=1,.valid=true};
    assert(!pvclock_reference_drift(&captured_before,&captured_after));
    assert(pvclock_reference_resume(&captured_before,&captured_after));
    pvclock_reference_t impossible=captured_after;
    impossible.before.ns+=100000000;impossible.after.ns+=100000000;
    assert(!pvclock_reference_resume(&captured_before,&impossible));
    impossible=captured_after;impossible.ns+=100000000;impossible.ticks+=10000000;
    assert(!pvclock_reference_resume(&captured_before,&impossible));
    assert(pvclock_reference_offset_at(&a,2000000,&lo,&hi) && lo==-10110 && hi==10110);
    assert(!pvclock_reference_offset_at(&a,0,&lo,&hi));
    pvclock_reference_t later=point(1001000000);
    assert(pvclock_reference_drift(&a,&later) && !pvclock_reference_rate(&a,&later));
    pvclock_reference_t delayed=later;
    delayed.after.ns+=124594;delayed.after.tsc+=124594;
    assert(pvclock_reference_drift(&a,&delayed));
    delayed.after.ns+=20000000;delayed.after.tsc+=20000000;
    assert(!pvclock_reference_drift(&a,&delayed));
    later.ns+=50000;later.ticks+=5000;
    assert(pvclock_reference_drift(&a,&later));
    later.ns+=20000000;later.ticks+=2000000;
    assert(!pvclock_reference_drift(&a,&later));
    for(unsigned mutation=0;mutation<19;++mutation) {
        pvclock_reference_t bad=b;
        if(mutation==0)bad.valid=false;
        if(mutation==1)bad.period_fs=0;
        if(mutation==2)bad.mode=0;
        if(mutation==3)bad.retries=5;
        if(mutation==4)bad.before.flags=3;
        if(mutation==5)bad.after.version=3;
        if(mutation==6)bad.before.ns=bad.after.ns;
        if(mutation==7)bad.before.tsc=bad.after.tsc;
        if(mutation==8)bad.after.ns+=100001;
        if(mutation==9)bad.before.multiplier=0;
        if(mutation==10)bad.after.shift=2;
        if(mutation==11)bad.before.retries=4;
        if(mutation==12)bad.after.retries=4;
        if(mutation==13)bad.ns=UINT64_MAX;
        if(mutation==14)bad.ticks=a.ticks;
        if(mutation==15)bad.ns=a.ns+1000;
        if(mutation==16){bad.before.ns+=300000;bad.after.ns+=300000;}
        if(mutation==17){bad.before.ns-=300000;bad.after.ns-=300000;}
        if(mutation==18){bad.mode=2;bad.retries=1;}
        assert(!pvclock_reference_rate(&a,&bad));
    }
    puts("KVM pvclock actual ABI/arithmetic/snapshot: PASS bounded_retry=4 independent_vectors=CHECKED");
}
