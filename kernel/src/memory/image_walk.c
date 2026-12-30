#include "image_walk.h"
#include "../libc/memory.h"

static bool inside(uint64_t address,uint64_t bytes,uint64_t first,uint64_t end)
{ return bytes && address>=first && address<end && bytes<=end-address; }
static bool path(uint64_t address,uint64_t span,uint64_t first,uint64_t end)
{ return first<end && address<=end-1 && (address>=first || first-address<span); }

static bool emit(const image_walk_inputs_t *in,image_walk_workspace_t *w,const image_leaf_run_t *leaf)
{
    image_leaf_run_t *p=&w->pending;
    if (p->bytes && p->address<=UINT64_MAX-p->bytes && p->address+p->bytes==leaf->address &&
        p->physical+p->bytes==leaf->physical && p->flags==leaf->flags && p->shift==leaf->shift &&
        p->writable==leaf->writable && p->nx==leaf->nx) { p->bytes+=leaf->bytes; return true; }
    if (p->bytes && in->consume && !in->consume(in->context,p)) return false;
    *p=*leaf; return true;
}

static bool reject(image_snapshot_diagnostic_t *d,image_snapshot_status_t status,
                   image_snapshot_stage_t stage,image_snapshot_reason_t reason)
{
    d->status=status;d->stage=stage;d->reason=reason;return false;
}

static bool owner_unchanged(const image_walk_inputs_t *in,image_walk_workspace_t *w,
                            unsigned slot,bool secondary,image_snapshot_diagnostic_t *d)
{
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    uint64_t after=__atomic_load_n(&in->stacks->owners[slot].sequence,__ATOMIC_RELAXED);
    if (secondary) {
        d->other_slot=slot;d->other_generation=w->owners[slot].generation;
        d->other_sequence_before=w->stack_sequences[slot];d->other_sequence_after=after;
    } else {
        d->slot=slot;
        /* During capture, retain the first raw generation even if readback
         * fails or observes a newer owner. Later stages use the captured view. */
        if (d->stage!=IMAGE_STAGE_OWNERS) d->generation=w->owners[slot].generation;
        d->sequence_before=w->stack_sequences[slot];d->sequence_after=after;
    }
    if (after==w->stack_sequences[slot]) return true;
    d->consistency=IMAGE_REASON_OWNER_CHANGED;
    return reject(d,IMAGE_SNAPSHOT_TRANSIENT,d->stage,IMAGE_REASON_OWNER_CHANGED);
}

static bool plan_owners(const image_walk_inputs_t *in,image_walk_workspace_t *w,
                        uint64_t *bytes,image_snapshot_diagnostic_t *d)
{
    *bytes=0;
    if (!in->stacks) return true;
    if (!in->stacks->owners) return reject(d,IMAGE_SNAPSHOT_INVALID,IMAGE_STAGE_INPUT,IMAGE_REASON_ARGUMENT);
    for (unsigned i=0;i<STACK_OWNER_COUNT;++i) {
        const stack_owner_record_t *record=&in->stacks->owners[i];
        d->stage=IMAGE_STAGE_OWNERS;d->slot=i;
        uint64_t before=__atomic_load_n(&record->sequence,__ATOMIC_ACQUIRE);
        w->stack_sequences[i]=before;d->sequence_before=before;d->sequence_after=before;
        d->generation=__atomic_load_n(&record->cells[STACK_META_GENERATION],__ATOMIC_RELAXED);
        if (before&1) {
            d->sequence_after=before;d->consistency=IMAGE_REASON_OWNER_ACTIVE;
            return reject(d,IMAGE_SNAPSHOT_TRANSIENT,IMAGE_STAGE_OWNERS,IMAGE_REASON_OWNER_ACTIVE);
        }
        bool valid=stack_owner_read(record,&w->owners[i]);
        if (!owner_unchanged(in,w,i,false,d)) return false;
        if (!valid) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_OWNERS,IMAGE_REASON_OWNER_INVALID);
    }
    d->stage=IMAGE_STAGE_PLAN;
    for (unsigned i=0;i<STACK_REGION_SLOTS;++i) {
        const stack_owner_view_t *v=&w->owners[i];
        if (v->state==STACK_FREE) continue;
        d->slot=i;d->generation=v->generation;
        if (v->slot!=i || !stack_backing_allowed(in->stacks,in->permissions,in->ram,v)) {
            if (!owner_unchanged(in,w,i,false,d)) return false;
            return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_PLAN,IMAGE_REASON_OWNER_INVALID);
        }
        if (v->state==STACK_PREPARED || v->state==STACK_ALLOCATED ||
            v->state==STACK_BOUND || v->state==STACK_LIVE) *bytes+=v->capacity;
        for (unsigned j=0;j<i;++j) {
            const stack_owner_view_t *previous=&w->owners[j];
            if (previous->state!=STACK_FREE && v->physical<previous->physical+previous->capacity &&
                previous->physical<v->physical+v->capacity) {
                d->other_slot=j;
                bool primary=owner_unchanged(in,w,i,false,d);
                bool secondary=owner_unchanged(in,w,j,true,d);
                if (!primary || !secondary) return false;
                return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_PLAN,IMAGE_REASON_OWNER_OVERLAP);
            }
        }
    }
    return true;
}

static bool walk(const image_walk_inputs_t *in,image_walk_workspace_t *w,image_walk_result_t *out,
                 uint64_t frame,unsigned level,uint64_t base,bool write,bool nx,image_snapshot_diagnostic_t *d)
{
    d->stage=IMAGE_STAGE_TABLE;d->physical=frame;d->address=base;d->level=level;
    if (!frame || (frame&4095)) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_TABLE,IMAGE_REASON_TABLE_ADDRESS);
    if (++w->visits>IMAGE_WALK_TABLES*2u) return reject(d,IMAGE_SNAPSHOT_CAPACITY,IMAGE_STAGE_TABLE,IMAGE_REASON_TABLE_LIMIT);
    unsigned at=0;
    while (at<w->count && w->frames[at]!=frame) ++at;
    if (at==w->count) {
        if (w->count==IMAGE_WALK_TABLES) return reject(d,IMAGE_SNAPSHOT_CAPACITY,IMAGE_STAGE_TABLE,IMAGE_REASON_TABLE_LIMIT);
        w->frames[at]=frame;w->levels[at]=level;++w->count;
    } else if (w->levels[at]!=level || w->active[at]) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_TABLE,IMAGE_REASON_TABLE_CYCLE);
    const PageTable *table=in->table(in->context,frame,level);
    if (!table) {
        /* The runtime registry may acquire a retained SELFTEST scratch table. */
        d->epoch_sensitive=true;
        return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_TABLE,IMAGE_REASON_TABLE_MISSING);
    }
    w->active[at]=1;
    for (unsigned i=0;i<512;++i) {
        uint64_t raw=__atomic_load_n(&table->entries[i],__ATOMIC_RELAXED);
        d->flags=raw;d->level=level;d->physical=frame;
        if (level==4 && i<256 && raw) {
            d->address=(uint64_t)i<<39;
            return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_TABLE,IMAGE_REASON_ROOT);
        }
        if (!raw) continue;
        uint64_t va=base|((uint64_t)i<<(12+9*(level-1)));
        if (level==4 && i>=256) va|=UINT64_C(0xffff000000000000);
        d->address=va;
        paging_entry_view_t entry;
        if (!paging_entry_decode(&in->ram->features,level,raw,&entry) || entry.user) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_TABLE,IMAGE_REASON_ENTRY);
        bool effective_write=write && entry.writable,effective_nx=nx || entry.nx;
        if (!entry.leaf) {
            uint64_t span=UINT64_C(1)<<(12+9*(level-1));
            bool allowed=path(va,span,RAM_DIRECT_BASE,RAM_DIRECT_END) ||
                path(va,span,in->permissions->linked_first,in->permissions->linked_end) ||
                path(va,span,DEVICE_WINDOW_BASE,DEVICE_WINDOW_BASE+DEVICE_WINDOW_BYTES) ||
                path(va,span,STACK_REGION_BASE,STACK_REGION_END);
            for (unsigned k=0;k<2;++k) allowed|=path(va,span,in->scratch[k].first,in->scratch[k].end);
            if (!allowed || entry.pat_slot) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_TABLE,IMAGE_REASON_PATH);
            if (!walk(in,w,out,entry.physical,level-1,va,effective_write,effective_nx,d)) return false;
            continue;
        }
        d->stage=IMAGE_STAGE_LEAF;d->physical=entry.physical;
        bool direct=inside(va,entry.bytes,RAM_DIRECT_BASE,RAM_DIRECT_END);
        bool image=inside(va,entry.bytes,in->permissions->linked_first,in->permissions->linked_end);
        if (direct || image) {
            if (entry.pat_slot || !image_permissions_check_leaf(in->permissions,va,entry.physical,
                entry.bytes,effective_write,effective_nx,in->ram->features.nx)) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_LEAF,IMAGE_REASON_PERMISSIONS);
            if (direct) {
                const ram_interval_t *r=ram_map_interval(in->ram,entry.physical);
                if (!r || entry.bytes>r->end-entry.physical ||
                    (12+9*(level-1))!=image_permissions_leaf_shift(in->permissions,in->ram,r,entry.physical)) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_LEAF,IMAGE_REASON_PERMISSIONS);
                out->direct_bytes+=entry.bytes;
            } else out->image_bytes+=entry.bytes;
        } else if (inside(va,entry.bytes,STACK_REGION_BASE,STACK_REGION_END)) {
            unsigned slot=(unsigned)((va-STACK_REGION_BASE)/STACK_SLOT_BYTES);
            d->slot=slot;
            /* No legal transaction writes a guard or relaxes stack rights. */
            if (!in->stacks || entry.pat_slot || entry.bytes!=4096 || !effective_write ||
                effective_nx!=in->ram->features.nx || (va-STACK_REGION_BASE)%STACK_SLOT_BYTES<STACK_GUARD_BYTES)
                return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_LEAF,IMAGE_REASON_PERMISSIONS);
            const stack_owner_view_t *v=&w->owners[slot];uint64_t expected;
            d->generation=v->generation;
            if (v->slot!=slot || !stack_backing_allowed(in->stacks,in->permissions,in->ram,v) ||
                !stack_owner_payload(v,va,entry.bytes,&expected) || expected!=entry.physical) {
                if (!owner_unchanged(in,w,slot,false,d)) return false;
                d->epoch_sensitive=true;
                return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_LEAF,IMAGE_REASON_STACK_MAPPING);
            }
            out->stack_bytes+=entry.bytes;
        } else {
            bool managed=inside(va,entry.bytes,DEVICE_WINDOW_BASE,DEVICE_WINDOW_BASE+DEVICE_WINDOW_BYTES);
            bool scratch=false;
            for (unsigned k=0;k<2;++k) scratch|=inside(va,entry.bytes,in->scratch[k].first,in->scratch[k].end);
            if ((!managed && !scratch) || level!=1 ||
                image_permissions_overlaps(in->permissions,entry.physical,entry.bytes) ||
                effective_nx!=in->ram->features.nx || (scratch && (!effective_write || entry.pat_slot)) ||
                (managed && !effective_write && entry.pat_slot)) return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_LEAF,IMAGE_REASON_PERMISSIONS);
            if (managed) out->managed_bytes+=entry.bytes; else out->scratch_bytes+=entry.bytes;
        }
        bool executable=!effective_nx;
        ++out->leaves;out->bytes+=entry.bytes;
        if (effective_write) out->writable_bytes+=entry.bytes;
        if (executable) out->executable_bytes+=entry.bytes;
        if (effective_write && executable) out->rwx_bytes+=entry.bytes;
        image_leaf_run_t leaf={va,entry.physical,entry.bytes,raw & ~(PAGE_ADDR_MASK|PAGE_ACCESSED|PAGE_DIRTY),
            12+9*(level-1),effective_write,effective_nx};
        /* Huge-leaf PAT lives inside the address mask and is retained explicitly. */
        if (level>1) leaf.flags|=raw & UINT64_C(0x1000);
        if (!emit(in,w,&leaf)) return reject(d,IMAGE_SNAPSHOT_CALLBACK,IMAGE_STAGE_LEAF,IMAGE_REASON_CALLBACK);
    }
    w->active[at]=0;return true;
}

image_snapshot_status_t image_walk_observe(const image_walk_inputs_t *in,uint64_t root,
    image_walk_workspace_t *w,image_walk_result_t *out,image_snapshot_diagnostic_t *d)
{
    if (!d) return IMAGE_SNAPSHOT_INVALID;
    *d=(image_snapshot_diagnostic_t){.root=root,.slot=UINT32_MAX,.other_slot=UINT32_MAX};
    if (!in || !in->ram || !in->ram->ready || !in->permissions || !in->permissions->ready ||
        !in->table || !w || !out) {
        reject(d,IMAGE_SNAPSHOT_INVALID,IMAGE_STAGE_INPUT,IMAGE_REASON_ARGUMENT);return d->status;
    }
    memset(w,0,sizeof(*w));
    image_walk_result_t result={.root=root,.nx=in->ram->features.nx};
    uint64_t stack_bytes;
    if (!plan_owners(in,w,&stack_bytes,d)) return d->status;
    if (in->stacks && in->owner_consume) for (unsigned i=0;i<STACK_OWNER_COUNT;++i)
        if (w->owners[i].state!=STACK_FREE && !in->owner_consume(in->context,&w->owners[i])) {
            d->slot=i;reject(d,IMAGE_SNAPSHOT_CALLBACK,IMAGE_STAGE_OWNERS,IMAGE_REASON_CALLBACK);return d->status;
        }
    d->slot=d->other_slot=UINT32_MAX;d->generation=d->sequence_before=d->sequence_after=0;
    if (!walk(in,w,&result,root,4,0,true,false,d)) return d->status;
    if (result.direct_bytes!=in->ram->bytes ||
        result.image_bytes!=image_permissions_linked_bytes(in->permissions) || (result.nx && result.rwx_bytes)) {
        reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_COVERAGE,IMAGE_REASON_COVERAGE);return d->status;
    }
    if (w->pending.bytes && in->consume && !in->consume(in->context,&w->pending)) {
        reject(d,IMAGE_SNAPSHOT_CALLBACK,IMAGE_STAGE_FINAL,IMAGE_REASON_CALLBACK);return d->status;
    }
    d->stage=IMAGE_STAGE_FINAL;
    if (in->stacks) for (unsigned i=0;i<STACK_OWNER_COUNT;++i)
        if (!owner_unchanged(in,w,i,false,d)) return d->status;
    if (result.stack_bytes!=stack_bytes) {
        d->slot=UINT32_MAX;d->generation=d->sequence_before=d->sequence_after=0;
        d->epoch_sensitive=true;
        reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_COVERAGE,IMAGE_REASON_COVERAGE);return d->status;
    }
    result.tables=w->count;result.complete=true;*out=result;
    d->status=IMAGE_SNAPSHOT_OK;d->reason=IMAGE_REASON_NONE;return d->status;
}

bool image_walk_main(const image_walk_inputs_t *in,uint64_t root,image_walk_workspace_t *w,image_walk_result_t *out)
{
    image_snapshot_diagnostic_t diagnostic;
    return image_walk_observe(in,root,w,out,&diagnostic)==IMAGE_SNAPSHOT_OK;
}

image_snapshot_status_t image_snapshot_bounded(image_walk_result_t *out,image_snapshot_report_t *report,
    image_snapshot_attempt_t attempt,image_snapshot_progress_t progress,void *context)
{
    if (!report) return IMAGE_SNAPSHOT_INVALID;
    *report=(image_snapshot_report_t){.status=IMAGE_SNAPSHOT_INVALID};
    if (!out || !attempt || !progress) return report->status;
    for (unsigned i=0;i<IMAGE_SNAPSHOT_ATTEMPTS;++i) {
        image_walk_result_t candidate={0};
        image_snapshot_status_t status=attempt(context,&candidate,&report->last);
        report->attempts=i+1;report->status=status;
        if (status==IMAGE_SNAPSHOT_OK) {
            if (!candidate.complete) {
                reject(&report->last,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_FINAL,IMAGE_REASON_COVERAGE);
                report->status=IMAGE_SNAPSHOT_VIOLATION;
            } else {*out=candidate;return status;}
        }
        if (report->first.reason==IMAGE_REASON_NONE) report->first=report->last;
        if (report->status!=IMAGE_SNAPSHOT_TRANSIENT) return report->status;
        if (i+1==IMAGE_SNAPSHOT_ATTEMPTS) {
            report->status=IMAGE_SNAPSHOT_EXHAUSTED;return report->status;
        }
        if (!progress(context)) return report->status;
    }
    return report->status;
}
