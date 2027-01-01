#include "task_metrics.h"
#include "../libc/memory.h"
#include "../libc/string.h"
#include "../drivers/serial.h"
static task_metrics_stats_t g_stats;
static volatile uint8_t g_ui_telemetry; static task_cpu_sampler_t g_selftest_sampler;
void task_metrics_ui_telemetry_set(bool enabled){__atomic_store_n(&g_ui_telemetry,enabled?1:0,__ATOMIC_RELEASE);}
bool task_metrics_ui_telemetry_enabled(void){return __atomic_load_n(&g_ui_telemetry,__ATOMIC_ACQUIRE)!=0;}
/* A task ID may be reused. Compare both full-width fields without
 * subtracting unsigned values or reserving an ID as a search sentinel. */
static int baseline_compare(const task_cpu_baseline_entry_t *a,
                            const task_cpu_baseline_entry_t *b)
{
    if (a->id != b->id)
        return a->id < b->id ? -1 : 1;
    if (a->lifecycle_generation == b->lifecycle_generation)
        return 0;
    return a->lifecycle_generation < b->lifecycle_generation ? -1 : 1;
}

static const task_cpu_baseline_entry_t *
baseline_find(const task_cpu_sampler_t *s, const task_cpu_baseline_entry_t *key)
{
    uint32_t lo = 0, hi = s->count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int order = baseline_compare(&s->entries[mid], key);
        if (!order)
            return &s->entries[mid];
        if (order < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NULL;
}

/* All queries on the old baseline are complete. Reuse its storage for
 * bottom-up merges, at most 12 passes for 4096 references. Ordered
 * scheduler snapshots take only the final copy. */
static void baseline_commit(task_cpu_sampler_t *s, uint32_t count, bool sorted)
{
    task_cpu_baseline_entry_t *src = s->scratch, *dst = s->entries;
    for (uint32_t width = 1; !sorted && width < count; width *= 2) {
        for (uint32_t first = 0; first < count; first += 2 * width) {
            uint32_t mid = first + width, end = mid + width;
            if (mid > count)
                mid = count;
            if (end > count)
                end = count;
            uint32_t left = first, right = mid;
            for (uint32_t i = first; i < end; ++i) {
                if (right == end ||
                    (left < mid && baseline_compare(&src[left], &src[right]) <= 0))
                    dst[i] = src[left++];
                else
                    dst[i] = src[right++];
            }
        }
        task_cpu_baseline_entry_t *tmp = src;
        src = dst;
        dst = tmp;
    }
    if (src != s->entries)
        memcpy(s->entries, src, count * sizeof(*src));
    s->count = count;
}

bool task_metrics_muldiv_u64(uint64_t v,uint64_t m,uint64_t d,uint64_t*out){
 if(!out||!d)return false;
 uint64_t w=v/d,r=v%d;if(w&&m>UINT64_MAX/w)return false;uint64_t result=w*m,q=0,rem=0;
 for(int bit=63;bit>=0;bit--){if(q>UINT64_MAX/2)return false;q*=2;if(rem>=d-rem){rem-=d-rem;if(q==UINT64_MAX)return false;q++;}else rem+=rem;if((m>>bit)&1ULL){if(rem>=d-r){rem-=d-r;if(q==UINT64_MAX)return false;q++;}else rem+=r;}}
 if(UINT64_MAX-result<q)return false;
 *out=result+q;return true;
}
void task_metrics_stats_snapshot(task_metrics_stats_t*out){if(!out)return;out->runtime_regressions=__atomic_load_n(&g_stats.runtime_regressions,__ATOMIC_RELAXED);out->over_100_samples=__atomic_load_n(&g_stats.over_100_samples,__ATOMIC_RELAXED);out->dropped_baselines=__atomic_load_n(&g_stats.dropped_baselines,__ATOMIC_RELAXED);}
void task_cpu_sampler_reset(task_cpu_sampler_t*s){if(s)memset(s,0,sizeof(*s));}
static bool sample_cpu(task_cpu_sampler_t *s, const task_snapshot_t *snap,
                       uint32_t n, uint64_t now, task_cpu_sample_t *out,
                       uint32_t cap, task_metrics_stats_t *stats,
                       task_usage_reader_t read_usage, uint64_t *previous)
{
    if (!s || !snap || !out || cap < n || !now || s->count > TASK_CPU_BASELINE_MAX)
        return false;

    uint64_t wall = s->initialized && now > s->sample_time_ns ?
                    now - s->sample_time_ns : 0;
    uint32_t kept = 0, regressions = 0, over = 0;
    bool sorted = true;
    for (uint32_t i = 0; i < n; ++i) {
        const task_snapshot_t *task = &snap[i];
        task_cpu_sample_t *sample = &out[i];
        memset(sample, 0, sizeof(*sample));
        if (task->id == TASK_ID_INVALID || !task->lifecycle_generation)
            continue;

        task_cpu_baseline_entry_t key = {
            .id = task->id,
            .lifecycle_generation = task->lifecycle_generation,
            .runtime_ns = task->runtime_ns_total
        };
        const task_cpu_baseline_entry_t *old =
            s->initialized ? baseline_find(s, &key) : NULL;
        /* A refused observation invalidates the next delta. A real zero
         * remains a valid baseline. Idle work has only shared storage. */
        if (read_usage) {
            HeapTaskUsage usage = {0};
            if ((task->is_idle || read_usage(key.id, key.lifecycle_generation, &usage)) &&
                usage.live_bytes <= usage.peak_bytes && usage.peak_bytes <= INT64_MAX) {
                sample->memory_valid = 1;
                sample->live_bytes = usage.live_bytes;
                sample->peak_bytes = usage.peak_bytes;
                uint64_t prior = old ? previous[old - s->entries] : UINT64_MAX;
                if (prior != UINT64_MAX && wall) {
                    sample->delta_bytes = (int64_t)usage.live_bytes - (int64_t)prior;
                    sample->delta_valid = 1;
                }
            }
        }
        if (task->state == TASK_ZOMBIE) {
            sample->valid = 1;
        } else if (old) {
            sample->valid = 1;
            if (!wall || key.runtime_ns < old->runtime_ns) {
                sample->anomalous = 1;
                ++regressions;
            } else {
                uint64_t value;
                if (!task_metrics_muldiv_u64(key.runtime_ns - old->runtime_ns,
                                             1000, wall, &value) || value > UINT32_MAX)
                    value = UINT32_MAX;
                sample->cpu_x10 = (uint32_t)value;
                if (sample->cpu_x10 > 1000) {
                    sample->anomalous = 1;
                    ++over;
                }
            }
        }

        if (kept < TASK_CPU_BASELINE_MAX) {
            if (sorted && kept && baseline_compare(&s->scratch[kept - 1], &key) > 0)
                sorted = false;
            s->scratch[kept++] = key;
        }
    }

    baseline_commit(s, kept, sorted);
    if (read_usage) {
        /* The normal producer is ordered. Preserve identity for shuffled
         * input without a second sort or an allocation per frame. */
        uint32_t j = 0;
        for (uint32_t i = 0; i < n && j < kept; ++i) {
            if (!snap[i].id || !snap[i].lifecycle_generation) continue;
            task_cpu_baseline_entry_t key = {snap[i].id, snap[i].lifecycle_generation, 0};
            const task_cpu_baseline_entry_t *entry =
                sorted ? &s->entries[j] : baseline_find(s, &key);
            if (entry)
                previous[entry - s->entries] = out[i].memory_valid ? out[i].live_bytes : UINT64_MAX;
            ++j;
        }
    }
    s->sample_time_ns = now;
    s->initialized = 1;
    s->anomalies += (uint64_t)regressions + over;
    s->dropped_baselines += n - kept;
    if (regressions)
        __atomic_add_fetch(&stats->runtime_regressions, regressions, __ATOMIC_RELAXED);
    if (over)
        __atomic_add_fetch(&stats->over_100_samples, over, __ATOMIC_RELAXED);
    if (n != kept)
        __atomic_add_fetch(&stats->dropped_baselines, n - kept, __ATOMIC_RELAXED);
    return true;
}

bool task_cpu_sampler_sample(task_cpu_sampler_t *s, const task_snapshot_t *snap,
                             uint32_t n, uint64_t now, task_cpu_sample_t *out,
                             uint32_t cap)
{
    return sample_cpu(s, snap, n, now, out, cap, &g_stats, NULL, NULL);
}

bool task_usage_sample(task_usage_sampler_t *s, const task_snapshot_t *snap,
                       uint32_t n, uint64_t now, task_cpu_sample_t *out,
                       uint32_t cap, task_usage_reader_t read_usage)
{
    return s && read_usage && sample_cpu(&s->cpu, snap, n, now, out, cap, &g_stats,
                                         read_usage, s->previous_live);
}

static uint32_t dec(char*out,uint32_t p,uint32_t z,uint64_t v,uint32_t min){char r[24];uint32_t n=0;do{r[n++]=(char)('0'+v%10);v/=10;}while(v&&n<sizeof(r));while(n<min)r[n++]='0';if(p+n>=z)return UINT32_MAX;while(n)out[p++]=r[--n];return p;}
bool task_metrics_format_runtime(uint64_t ns,char*out,uint32_t z){if(!out||!z)return false;uint64_t ms=ns/1000000ULL,h=ms/3600000ULL,m=(ms/60000ULL)%60,s=(ms/1000ULL)%60,x=ms%1000;uint32_t p=0;if(h){p=dec(out,p,z,h,2);if(p==UINT32_MAX||p+1>=z)goto fail;out[p++]=':';}p=dec(out,p,z,m,2);if(p==UINT32_MAX||p+1>=z)goto fail;out[p++]=':';p=dec(out,p,z,s,2);if(p==UINT32_MAX||p+1>=z)goto fail;out[p++]='.';p=dec(out,p,z,x,3);if(p==UINT32_MAX||p>=z)goto fail;out[p]=0;return true;fail:out[0]=0;return false;}
bool task_metrics_sampler_selftest(void)
{
    /* A shell invocation must not overwrite statistics from live samplers. */
    task_metrics_stats_t stats = {0};
    task_cpu_sampler_t *s = &g_selftest_sampler;
    task_cpu_sample_t o[2];
    task_snapshot_t t[2] = {
        {.id = 0x100000001ULL, .lifecycle_generation = 1, .state = TASK_RUNNING},
        {.id = 0x200000002ULL, .lifecycle_generation = 2, .state = TASK_RUNNING}
    };
    task_cpu_sampler_reset(s);
    bool ok = sample_cpu(s, t, 1, 1000, o, 1, &stats, NULL, NULL) && !o[0].valid;
    ok = ok && sample_cpu(s, t, 1, 2000, o, 1, &stats, NULL, NULL) &&
         o[0].valid && o[0].cpu_x10 == 0;
    t[0].runtime_ns_total = 500;
    ok = ok && sample_cpu(s, t, 1, 3000, o, 1, &stats, NULL, NULL) &&
         o[0].valid && o[0].cpu_x10 == 500;
    t[0].runtime_ns_total = 1500;
    ok = ok && sample_cpu(s, t, 1, 4000, o, 1, &stats, NULL, NULL) &&
         o[0].valid && o[0].cpu_x10 == 1000;
    t[0].runtime_ns_total = 3000;
    ok = ok && sample_cpu(s, t, 1, 5000, o, 1, &stats, NULL, NULL) && o[0].anomalous;
    t[0].runtime_ns_total = 1;
    ok = ok && sample_cpu(s, t, 1, 6000, o, 1, &stats, NULL, NULL) && o[0].anomalous;
    t[0].state = TASK_ZOMBIE;
    ok = ok && sample_cpu(s, t, 1, 7000, o, 1, &stats, NULL, NULL) &&
         o[0].valid && o[0].cpu_x10 == 0;
    t[0].state = TASK_RUNNING;
    ok = ok && sample_cpu(s, t, 2, 8000, o, 2, &stats, NULL, NULL) && !o[1].valid;
    ok = ok && sample_cpu(s, &t[1], 1, 9000, o, 1, &stats, NULL, NULL) && s->count == 1;
    ok = ok && !sample_cpu(s, t, 2, 10000, o, 1, &stats, NULL, NULL) &&
         !sample_cpu(NULL, t, 1, 10000, o, 1, &stats, NULL, NULL);
    t[1].lifecycle_generation += 1ULL << 32;
    t[1].runtime_ns_total = 123;
    ok = ok && sample_cpu(s, &t[1], 1, 10000, o, 1, &stats, NULL, NULL) &&
         !o[0].valid && !o[0].anomalous && s->anomalies == 2 &&
         stats.runtime_regressions == 1 && stats.over_100_samples == 1;
    uint64_t f = 0;
    ok = ok && task_metrics_muldiv_u64(UINT64_MAX - 1, 1000, UINT64_MAX, &f) && f == 999;
    serial_write_all(ok ? "[ACCOUNT][SELFTEST] SAMPLER_GUARDS_OK\n" :
                          "[ACCOUNT][SELFTEST] SAMPLER_GUARDS_FAIL\n");
    return ok;
}
bool task_metrics_format_selftest(void){char b[40];bool ok=task_metrics_format_runtime(0,b,sizeof(b))&&!strcmp(b,"00:00.000");ok=ok&&task_metrics_format_runtime(1234000000ULL,b,sizeof(b))&&!strcmp(b,"00:01.234");ok=ok&&task_metrics_format_runtime(65001000000ULL,b,sizeof(b))&&!strcmp(b,"01:05.001");ok=ok&&task_metrics_format_runtime(10921009000000ULL,b,sizeof(b))&&!strcmp(b,"03:02:01.009");ok=ok&&task_metrics_format_runtime(360000000000000ULL,b,sizeof(b))&&!strcmp(b,"100:00:00.000");ok=ok&&task_metrics_format_runtime(UINT64_MAX,b,sizeof(b))&&!task_metrics_format_runtime(0,b,4)&&!task_metrics_format_runtime(0,0,sizeof(b))&&!task_metrics_format_runtime(0,b,0);serial_write_all(ok?"[ACCOUNT][SELFTEST] FORMAT_GUARDS_OK\n":"[ACCOUNT][SELFTEST] FORMAT_GUARDS_FAIL\n");return ok;}
bool task_metrics_long_selftest(void){uint64_t o=0;bool ok=task_metrics_muldiv_u64(0,1000,1,&o)&&o==0;ok=ok&&task_metrics_muldiv_u64(1,1000,3,&o)&&o==333&&task_metrics_muldiv_u64(UINT64_MAX-1,1000,UINT64_MAX,&o)&&o==999;ok=ok&&task_metrics_muldiv_u64(UINT64_MAX,1,UINT64_MAX,&o)&&o==1&&!task_metrics_muldiv_u64(UINT64_MAX,UINT64_MAX,1,&o)&&!task_metrics_muldiv_u64(1,1,0,&o);
#ifdef HOBBYOS_ACCOUNT_NEGATIVE_UNSAFE_MULDIV
uint64_t unsafe=((UINT64_MAX-1)*1000ULL)/UINT64_MAX;if(unsafe!=999)serial_write_all("[ACCOUNT][NEGATIVE] UNSAFE_MULDIV_DETECTED\n");else ok=false;
#endif
serial_write_all(ok?"[ACCOUNT][LONG] PASS\n":"[ACCOUNT][LONG] FAIL\n");return ok;}
