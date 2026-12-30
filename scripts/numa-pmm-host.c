#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/memory/pmem.c"

/* Real PMM iterator and bitmaps; privileged boot setup is substituted.
 * Allocation bits are deliberately different from immutable reservation bits. */
physical_contract_t g_physical_contract;
static uint64_t ceiling;
uint64_t physical_allocation_ceiling(void) { return ceiling; }

int main(void)
{
    enum { FRAMES = 4099 };
    uint8_t reserved[(FRAMES+7)/8], allocated[(FRAMES+7)/8], before[(FRAMES+7)/8];
    ram_map_plan_t map = {.ready=true};
    g_physical_contract.direct_map=&map;
    g_total_frames=FRAMES;g_alloc_limit_frames=4097;g_min_alloc_frame=256;
    ceiling=g_alloc_limit_frames*PAGE_SIZE;
    g_reserved_bitmap=(Bitmap){reserved,sizeof(reserved),FRAMES};
    g_bitmap=(Bitmap){allocated,sizeof(allocated),FRAMES};
    unsigned checks=0;
    for(unsigned pattern=0;pattern<17;pattern++) {
        for(size_t i=0;i<sizeof(reserved);i++) {
            reserved[i]=(uint8_t)(pattern ? (i*31+pattern*17) : 0);
            allocated[i]=(uint8_t)~reserved[i];
        }
        memcpy(before,reserved,sizeof(reserved));
        uint64_t cursor=0,first=0,end=0,expected=256;
        for (;;) {
            while(expected<4097 && ((reserved[expected/8]>>(expected%8))&1))++expected;
            int result=pmm_topology_next(&cursor,&first,&end);
            if(expected==4097) { assert(result==0);break; }
            assert(result==1 && first==expected*PAGE_SIZE);
            while(expected<4097 && !((reserved[expected/8]>>(expected%8))&1))++expected;
            assert(end==expected*PAGE_SIZE && cursor==end);++checks;
            /* Client allocation or release cannot change topology. */
            memset(allocated,(int)checks,sizeof(allocated));
        }
        assert(!memcmp(before,reserved,sizeof(reserved)));
    }
    uint64_t cursor=1,first=123,end=456;
    assert(pmm_topology_next(&cursor,&first,&end)==-1 && first==123 && end==456 && cursor==1);
    cursor=0;map.ready=false;assert(pmm_topology_next(&cursor,&first,&end)==-1);
    map.ready=true;ceiling--;assert(pmm_topology_next(&cursor,&first,&end)==-1);ceiling++;
    g_alloc_limit_frames=FRAMES+1;assert(pmm_topology_next(&cursor,&first,&end)==-1);
    assert(pmm_topology_next(NULL,&first,&end)==-1);
    printf("PASS actual_pmm_topology checks=%u allocation_bits_independent=1 reservations_unchanged=1\n",checks+5);
    return 0;
}
