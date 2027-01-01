#include "task_observation_cut.h"

static int compare(task_handle_t a, task_handle_t b)
{
    if (a.id != b.id) return a.id < b.id ? -1 : 1;
    if (a.lifecycle_generation != b.lifecycle_generation)
        return a.lifecycle_generation < b.lifecycle_generation ? -1 : 1;
    return 0;
}

static task_observation_saved_t *find(task_observation_cut_t *cut, task_handle_t handle)
{
    uint32_t low=0, high=cut->count;
    while (low<high) {
        uint32_t middle=low+(high-low)/2u;
        int order=compare(handle,cut->members[middle].handle);
        if (!order) return &cut->saved[cut->members[middle].index];
        if (order<0) high=middle;
        else low=middle+1u;
    }
    return NULL;
}

/* The registration order is normally increasing. On unordered input,
 * sort the private index in place before the cut is published. */
static void member_sift(task_observation_member_t *members, uint32_t count, uint32_t root)
{
    task_observation_member_t moving=members[root];
    while (root<count/2u) {
        uint32_t child=root*2u+1u;
        if (child+1u<count && compare(members[child].handle,members[child+1u].handle)<0)
            ++child;
        if (compare(moving.handle,members[child].handle)>=0) break;
        members[root]=members[child];
        root=child;
    }
    members[root]=moving;
}

task_observation_status_t task_observation_cut_prepare(task_observation_cut_t *cut,
    const task_registry_reference_t *references, uint32_t count, uint64_t *out)
{
    if (!cut || !out || !count || !references) return TASK_OBSERVE_INVALID;
    if (count>TASK_OBSERVATION_CAPACITY) return TASK_OBSERVE_CAPACITY;
    uint32_t empty=0;
    if (!__atomic_compare_exchange_n(&cut->busy,&empty,1,false,
            __ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST)) return TASK_OBSERVE_BUSY;
    task_observation_status_t status=TASK_OBSERVE_OK;
    if (__atomic_load_n(&cut->users,__ATOMIC_SEQ_CST)) status=TASK_OBSERVE_BUSY;
    else if (__atomic_load_n(&cut->active,__ATOMIC_SEQ_CST) || cut->sequence==UINT64_MAX)
        status=TASK_OBSERVE_INVALID;
    if (status!=TASK_OBSERVE_OK) {
        __atomic_store_n(&cut->busy,0,__ATOMIC_SEQ_CST);return status;
    }
    cut->count=count;
    bool ordered=true;
    for (uint32_t i=0;i<count;++i) {
        task_handle_t handle=references[i].handle;
        if (!references[i].task || !handle.id || !handle.lifecycle_generation) {
            status=TASK_OBSERVE_INVALID;break;
        }
        if (i && compare(cut->members[i-1u].handle,handle)>=0) ordered=false;
        cut->members[i]=(task_observation_member_t){handle,i};
        cut->saved[i].ready=0;
    }
    if (!ordered && status==TASK_OBSERVE_OK) {
        for (uint32_t i=count/2u;i;--i) member_sift(cut->members,count,i-1u);
        for (uint32_t end=count;end>1u;--end) {
            task_observation_member_t last=cut->members[end-1u];
            cut->members[end-1u]=cut->members[0];
            cut->members[0]=last;
            member_sift(cut->members,end-1u,0);
        }
        for (uint32_t i=1;i<count;++i)
            if (!compare(cut->members[i-1u].handle,cut->members[i].handle)) {
                status=TASK_OBSERVE_INVALID;break;
            }
    }
    if (status!=TASK_OBSERVE_OK) {
        __atomic_store_n(&cut->busy,0,__ATOMIC_SEQ_CST);return status;
    }
    cut->sample_ns=0;
    *out=++cut->sequence;
    return TASK_OBSERVE_OK;
}

task_observation_status_t task_observation_cut_activate(task_observation_cut_t *cut,
    uint64_t sequence, uint64_t sample)
{
    if (!cut || !sequence || !__atomic_load_n(&cut->busy,__ATOMIC_SEQ_CST) ||
        cut->sequence!=sequence || __atomic_load_n(&cut->active,__ATOMIC_SEQ_CST))
        return TASK_OBSERVE_INVALID;
    if (!sample || sample==UINT64_MAX) return TASK_OBSERVE_CLOCK;
    cut->sample_ns=sample;
    __atomic_store_n(&cut->active,sequence,__ATOMIC_SEQ_CST);
    return TASK_OBSERVE_OK;
}

task_observation_status_t task_observation_cut_preserve(task_observation_cut_t *cut,
    task_handle_t handle, task_observation_fill_t fill, void *context)
{
    if (!cut || !fill) return TASK_OBSERVE_INVALID;
    uint64_t sequence=__atomic_load_n(&cut->active,__ATOMIC_SEQ_CST);
    if (!sequence) return TASK_OBSERVE_OK;
#ifdef HOBBYOS_OBSERVATION_CUT_HOST_TEST
    task_observation_cut_test_admission();
#endif
    uint32_t users=__atomic_fetch_add(&cut->users,1,__ATOMIC_SEQ_CST);
    task_observation_status_t result=TASK_OBSERVE_OK;
    if (users>=HOBBYOS_MAX_CPUS) result=TASK_OBSERVE_INVALID;
    else if (sequence==__atomic_load_n(&cut->active,__ATOMIC_SEQ_CST)) {
        task_observation_saved_t *saved=find(cut,handle);
        if (saved && !saved->ready) {
            saved->status=fill(&saved->row,context);
            saved->row.revision=sequence;
            saved->ready=1;
        }
    }
    __atomic_fetch_sub(&cut->users,1,__ATOMIC_SEQ_CST);
    return result;
}

task_observation_status_t task_observation_cut_read(task_observation_cut_t *cut,
    uint64_t sequence, task_handle_t handle, task_observation_row_t *out)
{
    if (!cut || !out || !sequence ||
        sequence!=__atomic_load_n(&cut->active,__ATOMIC_SEQ_CST)) return TASK_OBSERVE_INVALID;
    task_observation_saved_t *saved=find(cut,handle);
    if (!saved || !saved->ready || saved->row.revision!=sequence) return TASK_OBSERVE_INVALID;
    if (saved->status==TASK_OBSERVE_OK) *out=saved->row;
    return saved->status;
}

task_observation_status_t task_observation_cut_finish(task_observation_cut_t *cut,
    uint64_t sequence)
{
    if (!cut || !sequence || !__atomic_load_n(&cut->busy,__ATOMIC_SEQ_CST) ||
        cut->sequence!=sequence) return TASK_OBSERVE_INVALID;
    __atomic_store_n(&cut->active,0,__ATOMIC_SEQ_CST);
    /* A late admission may still increment users, but its epoch recheck must
     * fail. An admitted old user prevents the next prepare from reusing rows.
     * No wait, allocation or task pointer lifetime depends on that progress. */
    __atomic_store_n(&cut->busy,0,__ATOMIC_SEQ_CST);
    return TASK_OBSERVE_OK;
}
