#include "cmd_taskman.h"
#ifdef HOBBYOS_SELFTEST
#include "cmd_taskmantest.h"
#include "taskman_cost.h"
#include "../../core/input_router.h"
#endif
#include "taskman_view.h"
#include "cmd_killtest.h"
#include "cmd_reaptest.h"
#include "../../core/modal_session.h"
#include "../../core/modal_ui.h"
#ifdef HOBBYOS_INPUT_TIMING
#include "../../core/input_timing.h"
#endif
#include "../../core/task_metrics.h"
#include "../../core/task_format.h"
#include "../../core/spinlock.h"
#include "../../core/clock.h"
#include "../../drivers/timer.h"
#include "../../drivers/serial.h"
#include "../../memory/heap.h"
#include "../../libc/memory.h"
#include "../../libc/string.h"
#include "../../smp/smp_topology.h"

typedef struct {
    ConsoleCell *row_cells;
    char *text_scratch;
    char *left_scratch;
    char *right_scratch;
    uint32_t row_capacity;
    uint32_t text_capacity;
    taskman_table_schema_t schema;
    uint64_t allocations;
    uint64_t reallocations;
} taskman_visual_workspace_t;

typedef struct {
    uint32_t refresh_ms,cursor_x,cursor_y; uint8_t cursor_valid;
    taskman_layout_t layout; console_region_t previous_region;
    uint8_t previous_valid; taskman_model_t model; taskman_navigation_t nav;
    uint32_t auto_exit_target_full_frames; uint8_t auto_exit_reached,cleanup_recorded;
    uint64_t scroll_before,clipped_before;
    uint64_t full_frames,fallback_frames;
    uint64_t first_full_frame_ns,last_full_frame_ns,max_full_frame_gap_ns;
    uint64_t modal_scroll_delta,shell_exit_scroll_delta;
    uint64_t inputs,ignored,render_failures;
    taskman_visual_workspace_t *visual;
    uint32_t previous_task_rows;
    uint64_t present_calls,rows_examined,rows_changed,rows_unchanged;
    uint64_t cells_examined,cells_changed,cells_unchanged;
    uint64_t glyph_changes,style_changes;
    uint64_t first_frame_full_presents,cleanup_clears,geometry_clears;
    uint64_t stable_frame_full_clears,tail_rows_cleared_by_present;
    uint64_t schema_builds,schema_failures,separator_mismatches;
    uint64_t field_overflows,field_truncations,split_overlaps;
    uint64_t route_generation, next_sample_ms;
    uint32_t painted_first, painted_selection;
    bool painted;
#ifdef HOBBYOS_INPUT_TIMING
    input_event_t timed_selection;
#endif
} taskman_ui_context_t;

static task_usage_sampler_t g_taskman_sampler;
static taskman_stats_t g_taskman_stats;
static spinlock_t g_taskman_stats_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_TASKMAN_STATS);
static volatile uint32_t g_test_cap=TASKMAN_V1_MAX_ENTRIES;
static volatile uint8_t g_fail_next_allocation;
static volatile uint32_t g_test_cols,g_test_rows;
static volatile uint32_t g_test_auto_exit_after_full_frames;
static uint32_t taskman_real_cols(void){return console_get_max_cols();}
static uint32_t taskman_real_rows(void){return console_get_max_rows();}
static uint32_t taskman_console_cols(void){uint32_t v=__atomic_load_n(&g_test_cols,__ATOMIC_ACQUIRE);return v?v:taskman_real_cols();}
static uint32_t taskman_console_rows(void){uint32_t v=__atomic_load_n(&g_test_rows,__ATOMIC_ACQUIRE);return v?v:taskman_real_rows();}
#define console_get_max_cols taskman_console_cols
#define console_get_max_rows taskman_console_rows

static uint64_t monotonic_delta(uint64_t end,uint64_t begin)
{return end>=begin?end-begin:0;}
static const char *layout_mode_name(taskman_layout_mode_t mode)
{return mode==TASKMAN_LAYOUT_WIDE?"WIDE":mode==TASKMAN_LAYOUT_COMPACT?"COMPACT":mode==TASKMAN_LAYOUT_TOO_NARROW?"TOO_NARROW":"TOO_SHORT";}
static void record_full_frame(taskman_ui_context_t *c)
{uint64_t now=clock_monotonic_ns();if(!c->full_frames)c->first_full_frame_ns=now;else{uint64_t gap=monotonic_delta(now,c->last_full_frame_ns);if(gap>c->max_full_frame_gap_ns)c->max_full_frame_gap_ns=gap;}c->last_full_frame_ns=now;c->full_frames++;}

bool taskman_build_header(taskman_layout_mode_t mode,uint32_t name_width,char*out,uint32_t size)
{
 taskman_table_schema_t schema;taskman_view_diagnostics_t diag;
 uint32_t width=taskman_table_fixed_width(mode)+name_width;
 return taskman_table_schema_build(mode,width,&schema)&&
  taskman_view_build_header_text(&schema,out,size,&diag);
}

bool taskman_layout_compute(uint32_t cols,uint32_t rows,uint32_t x,uint32_t y,taskman_layout_t *o)
{
    if(!o)return false;
    memset(o,0,sizeof(*o));o->console_cols=cols;o->console_rows=rows;o->anchor_x=x;o->anchor_y=y;
    o->region_x=x;o->region_y=y;o->title_rows=1;o->column_header_rows=1;
    uint32_t compact_min=taskman_table_minimum_width(TASKMAN_LAYOUT_COMPACT);
    uint32_t wide_min=taskman_table_minimum_width(TASKMAN_LAYOUT_WIDE);
    o->minimum_cols=compact_min;
    if(x>=cols||cols-x<compact_min){o->mode=TASKMAN_LAYOUT_TOO_NARROW;o->summary_rows=2;o->footer_rows=4;o->minimum_rows=o->title_rows+o->summary_rows+o->column_header_rows+o->footer_rows+1;o->region_width=x<cols?cols-x:0;o->region_height=y<rows?rows-y:0;return true;}
    o->mode=cols-x>=wide_min?TASKMAN_LAYOUT_WIDE:TASKMAN_LAYOUT_COMPACT;
    o->summary_rows=2;
    /* On a short console use the secondary summary and selection rows. */
    o->footer_rows=y<rows && rows-y>=11 ? 6 : 4;
    uint32_t fixed=o->title_rows+o->summary_rows+o->column_header_rows+o->footer_rows;
    o->minimum_rows=fixed+1;
    if(y>=rows||rows-y<o->minimum_rows){o->mode=TASKMAN_LAYOUT_TOO_SHORT;o->region_width=cols-x;o->region_height=y<rows?rows-y:0;return true;}
    o->region_width=cols-x;o->region_height=rows-y;o->visible_task_rows=o->region_height-fixed;
    taskman_table_schema_t schema;
    if(!taskman_table_schema_build(o->mode,o->region_width,&schema))return false;
    o->name_width=schema.name_width;
    return true;
}

bool taskman_format_name(const char *name,uint32_t width,char *out,uint32_t size,bool *tr)
{
    return task_format_name(name,width,out,size,tr);
}

bool taskman_format_mem(uint64_t bytes,char *out,uint32_t size)
{
    return task_format_memory(bytes,out,size);
}

void taskman_sort_by_pid(task_snapshot_t *a,uint32_t n){task_snapshot_sort_by_pid(a,n);}

void taskman_summary_compute(const task_snapshot_t *a,uint32_t n,taskman_summary_t *o)
{if(!o)return;memset(o,0,sizeof(*o));o->total_captured=n;for(uint32_t i=0;i<n;i++){switch(a[i].state){case TASK_RUNNING:o->running++;break;case TASK_READY:o->ready++;break;case TASK_BLOCKED:o->blocked++;break;case TASK_SLEEPING:o->sleeping++;break;case TASK_ZOMBIE:o->zombies++;break;default:break;}if(a[i].is_idle)o->idle++;if(a[i].kill_pending)o->kill_pending++;if(a[i].flags&TASK_FLAG_KILL_PROTECTED)o->protected_tasks++;else if(a[i].flags&TASK_FLAG_KILLABLE)o->killable++;}}

void taskman_navigation_reconcile(taskman_navigation_t *v,const task_snapshot_t *a,uint32_t n,uint32_t rows)
{
    if (!v) return;
    if (!rows) rows=1;
    v->page_count=n ? 1+(n-1)/rows : 1;
    v->selection_changed=0;
    uint32_t found=UINT32_MAX;
    if (v->selected_id) {
        for (uint32_t i=0;i<n;i++)
            if (a[i].id==v->selected_id && a[i].lifecycle_generation==v->selected_generation) {
                found=i;
                break;
            }
        v->selection_changed=found==UINT32_MAX;
    }
    if (v->selection_changed || !n) v->affinity_page=v->affinity_pages=0;
    if (!n) {
        v->page_index=v->selected_index=0;
        v->selected_id=v->selected_generation=0;
    } else {
        if (found!=UINT32_MAX) v->selected_index=found;
#ifndef HOBBYOS_TASKMAN_NEGATIVE_NO_PAGE_CLAMP
        else if (v->selected_index>=n) {v->selected_index=n-1;v->clamps++;}
        if (v->page_index>=v->page_count) {v->page_index=v->page_count-1;v->clamps++;}
#endif
        if (v->selected_index<n) {
            /* Do not silently follow a recycled ID in the same ordinal slot. */
            if (v->selection_changed && n>1 && a[v->selected_index].id==v->selected_id)
                v->selected_index=v->selected_index+1<n ? v->selected_index+1 : v->selected_index-1;
            v->page_index=v->selected_index/rows;
            v->selected_id=a[v->selected_index].id;
            v->selected_generation=a[v->selected_index].lifecycle_generation;
        }
    }
    v->first_visible=v->page_index*rows;
    v->last_visible=n ? v->first_visible+rows-1 : 0;
    if (n && v->last_visible>=n) v->last_visible=n-1;
}

taskman_input_action_t taskman_navigation_input(taskman_navigation_t *v, input_event_t e,
                                                uint32_t n, uint32_t rows)
{
    if (!v) return TASKMAN_ACTION_NONE;
    if (e.type == INPUT_EVENT_CHAR) {
#ifdef HOBBYOS_TASKMAN_NEGATIVE_EXIT_ANY_KEY
        return TASKMAN_ACTION_EXIT;
#else
        return e.value == 27 ? TASKMAN_ACTION_EXIT : TASKMAN_ACTION_NONE;
#endif
    }
    /* A fallback screen can retain an older model without any visible rows. */
    if (e.type != INPUT_EVENT_SPECIAL || !n || !rows) return TASKMAN_ACTION_NONE;
    uint32_t old = v->selected_index, old_page = v->page_index;
    uint32_t target = old < n ? old : n - 1;
    switch (e.value) {
    case KEY_SPECIAL_LEFT:
    case KEY_SPECIAL_RIGHT:
        if (v->affinity_pages<2) return TASKMAN_ACTION_NONE;
        if (e.value==KEY_SPECIAL_LEFT && v->affinity_page) --v->affinity_page;
        if (e.value==KEY_SPECIAL_RIGHT && v->affinity_page+1<v->affinity_pages) ++v->affinity_page;
        return TASKMAN_ACTION_SELECTION;
    case KEY_SPECIAL_UP: if (target) --target; break;
    case KEY_SPECIAL_DOWN: if (target < n - 1) ++target; break;
    case KEY_SPECIAL_PAGE_UP: target = target < rows ? 0 : target - rows; break;
    case KEY_SPECIAL_PAGE_DOWN: target = rows < n - target ? target + rows : n - 1; break;
    case KEY_SPECIAL_HOME: target = 0; break;
    case KEY_SPECIAL_END: target = n - 1; break;
    default:
#ifdef HOBBYOS_TASKMAN_NEGATIVE_EXIT_ANY_KEY
        return TASKMAN_ACTION_EXIT;
#else
        return TASKMAN_ACTION_NONE;
#endif
    }
    /* Repeats at a boundary must keep the selected identity across refresh. */
    if (target != old) {
        v->selected_index = target;
        v->selected_id = 0;
        v->selected_generation=0;
        v->affinity_page=v->affinity_pages=0;
        ++v->selection_changes;
    }
    v->page_index = target / rows;
    if (old_page != v->page_index) {
        ++v->page_changes;
        return TASKMAN_ACTION_PAGE;
    }
    return TASKMAN_ACTION_SELECTION;
}

bool taskman_refresh_parse(const char *s,uint32_t *out){if(!s||!*s||!out)return false;uint64_t v=0;for(;*s;s++){if(*s<'0'||*s>'9')return false;v=v*10+(uint64_t)(*s-'0');if(v>UINT32_MAX)return false;}if(v<TASKMAN_MIN_REFRESH_MS||v>TASKMAN_MAX_REFRESH_MS)return false;*out=(uint32_t)v;return true;}

void taskman_model_release(taskman_model_t *m){if(!m)return;if(m->tasks)kfree(m->tasks);if(m->samples)kfree(m->samples);if(m->workspace)kfree(m->workspace);memset(m,0,sizeof(*m));}
static void *model_alloc(uint64_t bytes){if(__atomic_exchange_n(&g_fail_next_allocation,0,__ATOMIC_ACQ_REL))return NULL;if(bytes>SIZE_MAX)return NULL;return kmalloc((size_t)bytes);}
static bool model_grow(taskman_model_t *m,uint32_t need,uint32_t limit)
{uint32_t cap=m->capacity?m->capacity:TASKMAN_INITIAL_CAPACITY;
#ifdef HOBBYOS_TASKMAN_NEGATIVE_FIXED_128
limit=128;
#endif
if(!limit||limit>TASKMAN_V1_MAX_ENTRIES)limit=TASKMAN_V1_MAX_ENTRIES;
while(cap<need&&cap<limit){if(cap>limit/2){cap=limit;break;}cap*=2;}if(cap>limit)cap=limit;if(cap<=m->capacity)return need<=m->capacity;task_snapshot_t *t=model_alloc((uint64_t)cap*sizeof(*t));task_cpu_sample_t *s=t?model_alloc((uint64_t)cap*sizeof(*s)):NULL;if(!t||!s){if(t)kfree(t);if(s)kfree(s);m->allocation_failed=1;return false;}if(m->tasks&&m->count){memcpy(t,m->tasks,m->count*sizeof(*t));memcpy(s,m->samples,m->count*sizeof(*s));}if(m->tasks)kfree(m->tasks);if(m->samples)kfree(m->samples);m->tasks=t;m->samples=s;m->capacity=cap;m->reallocations++;return true;}
uint32_t taskman_rows_requested(uint32_t count,uint32_t visible){
#ifdef HOBBYOS_TASKMAN_NEGATIVE_RENDER_ALL_ROWS
return count;
#else
return count<visible?count:visible;
#endif
}
bool taskman_model_capture_from_source(taskman_model_t *m,taskman_snapshot_source_fn source,
                                       void *ctx,uint32_t max_entries)
{
    if (!m || !source) return false;
    m->allocation_failed=0;
    m->capture_stale=m->frames!=0;
    m->capture_changed=0;
    uint32_t prior_cap=__atomic_load_n(&g_test_cap,__ATOMIC_ACQUIRE);
    uint32_t effective=max_entries && max_entries<prior_cap?max_entries:prior_cap;
    bool captured=false;
    for (uint32_t retry=0;retry<4;retry++) {
        task_snapshot_result_t probe=source(NULL,0,0,ctx);
        if (probe.status!=TASK_OBSERVE_OK) break;
        uint32_t want=probe.total>effective?effective:probe.total;
        bool grown=model_grow(m,want,effective);
        if (!grown && !m->capacity) return false;
        task_snapshot_result_t page=source(m->tasks,m->capacity,0,ctx);
        /* A refused producer preserves its output. Retain the previous model;
         * never interpret refusal as an empty successful frame. */
        if (page.status!=TASK_OBSERVE_OK) break;
        m->capture_changed |= retry || probe.attempts>1 || page.attempts>1 ||
            probe.first_status!=TASK_OBSERVE_OK || page.first_status!=TASK_OBSERVE_OK ||
            probe.registry_generation!=page.registry_generation || probe.total!=page.total;
        m->count=page.written;m->total=page.total;
        m->registry_generation=page.registry_generation;m->sample_time_ns=page.sample_time_ns;
        m->truncated=!grown || page.truncated || page.total>m->capacity;
        captured=true;
        if (!grown || !m->truncated || m->capacity>=effective) break;
        ++m->snapshot_retries;
    }
    if (!captured) return false;
    m->capture_stale=0;
    taskman_sort_by_pid(m->tasks,m->count);++m->sort_passes;++m->frames;
#ifdef HOBBYOS_TASKMAN_NEGATIVE_FIXED_128
    m->truncated=0;
#endif
    return true;
}
static task_snapshot_result_t scheduler_source(task_snapshot_t *out,uint32_t cap,uint32_t off,void *ctx)
{
    taskman_model_t *m=ctx;
    size_t bytes=scheduler_snapshot_workspace_bytes(cap);
    if (bytes>m->workspace_bytes) {
        void *next=model_alloc(bytes);
        if (!next) {
            m->allocation_failed=1;
            return (task_snapshot_result_t){.status=TASK_OBSERVE_CAPACITY};
        }
        if (m->workspace) kfree(m->workspace);
        m->workspace=next;
        m->workspace_bytes=bytes;
    }
    return scheduler_snapshot_buffered(out,cap,off,m->workspace,m->workspace_bytes);
}

static bool model_capture(taskman_model_t *m)
{
    return taskman_model_capture_from_source(m,scheduler_source,m,TASKMAN_V1_MAX_ENTRIES);
}

bool taskman_format_row(const taskman_layout_t*l,const task_snapshot_t*t,
 const task_cpu_sample_t*s,bool selected,char*out,uint32_t cap,
 taskman_row_diagnostics_t*d)
{if(!l||!t||!out||!cap)return false;taskman_table_schema_t schema;
 taskman_view_diagnostics_t vd;if(!taskman_table_schema_build(l->mode,l->region_width,&schema)||
 !taskman_view_build_row_text(&schema,t,s,selected,out,cap,&vd))return false;
 if(d){memset(d,0,sizeof(*d));d->length=vd.length;d->field_truncations=vd.field_truncations;
 d->name_truncated=vd.name_truncated;d->anomalous_cpu_marked=s&&s->valid&&s->anomalous&&strchr(out,'!');
 d->mandatory_columns_present=vd.mandatory_columns_present;}return true;}

static bool region_equal(const console_region_t *a,const console_region_t *b)
{return a->x==b->x&&a->y==b->y&&a->width==b->width&&a->height==b->height;}

static void visual_workspace_release(taskman_ui_context_t *c)
{if(!c||!c->visual)return;taskman_visual_workspace_t*w=c->visual;
 if(w->row_cells)kfree(w->row_cells);
 if(w->text_scratch)kfree(w->text_scratch);
 if(w->left_scratch)kfree(w->left_scratch);
 if(w->right_scratch)kfree(w->right_scratch);
 kfree(w);c->visual=NULL;irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);
 g_taskman_stats.visual_workspace_frees++;
 if(g_taskman_stats.visual_workspace_live)g_taskman_stats.visual_workspace_live--;
 spin_unlock_irqrestore(&g_taskman_stats_lock,f);}

static bool visual_workspace_ensure(taskman_ui_context_t *c)
{if(c->visual)return true;taskman_visual_workspace_t*w=kmalloc(sizeof(*w));
 if(w)memset(w,0,sizeof(*w));
 uint32_t text_cap=CONSOLE_MAX_COLS_STORAGE+1u;
 if(w){w->row_cells=kmalloc(CONSOLE_MAX_COLS_STORAGE*sizeof(*w->row_cells));
  w->text_scratch=kmalloc(2u*text_cap);w->left_scratch=kmalloc(text_cap);
  w->right_scratch=kmalloc(text_cap);}
 if(!w||!w->row_cells||!w->text_scratch||!w->left_scratch||!w->right_scratch){
  if(w){if(w->row_cells)kfree(w->row_cells);
   if(w->text_scratch)kfree(w->text_scratch);
   if(w->left_scratch)kfree(w->left_scratch);
   if(w->right_scratch)kfree(w->right_scratch);
   kfree(w);}
  irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);g_taskman_stats.visual_workspace_failures++;
  spin_unlock_irqrestore(&g_taskman_stats_lock,f);return false;}
 w->row_capacity=CONSOLE_MAX_COLS_STORAGE;w->text_capacity=2u*text_cap;w->allocations=1;
 c->visual=w;irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);
 g_taskman_stats.visual_workspace_allocations++;g_taskman_stats.visual_workspace_live++;
 spin_unlock_irqrestore(&g_taskman_stats_lock,f);return true;}

static void cells_empty(taskman_visual_workspace_t*w,uint32_t width)
{const taskman_view_palette_t*p=taskman_view_palette();for(uint32_t i=0;i<width;i++){
 w->row_cells[i].c=' ';w->row_cells[i].fg=p->row_text;w->row_cells[i].bg=p->background;}}

static void text_line(char*out,uint32_t width,const char*text)
{memset(out,' ',width);uint32_t n=0;while(text&&text[n]&&n<width){char v=text[n];
 out[n]=(v=='\n'||v=='\r'||v=='\t')?' ':v;n++;}out[width]=0;}

static bool present_row(taskman_ui_context_t*c,const console_region_t*r,uint32_t row,
 bool tail)
{console_region_present_result_t result;if(!console_region_present_row(r,row,
 c->visual->row_cells,r->width,(ConsoleCell){' ',CONSOLE_COLOR_WHITE,
 CONSOLE_COLOR_HOBBYOS_BLUE},&result))return false;
 c->present_calls++;c->rows_examined++;
 if(result.row_dirty)c->rows_changed++;else c->rows_unchanged++;
 c->cells_examined+=result.cells_examined;c->cells_changed+=result.cells_changed;
 c->cells_unchanged+=result.cells_unchanged;c->glyph_changes+=result.glyph_changes;
 c->style_changes+=result.style_changes;
 if(tail&&result.cells_changed)c->tail_rows_cleared_by_present++;
 return true;}

static void account_view_diag(taskman_ui_context_t*c,
 const taskman_view_diagnostics_t*d)
{c->separator_mismatches+=d->separator_mismatches;c->field_overflows+=d->field_overflows;
 c->field_truncations+=d->field_truncations;c->split_overlaps+=d->split_overlaps;}

/* Only a selected, restricted multi-CPU task needs a second lookup. Its
 * creation mask is immutable. Never borrow a mask across an ID change. */
static bool selected_affinity(const task_snapshot_t *t, taskman_navigation_t *nav,
                              uint32_t width, char *out, size_t size)
{
    nav->affinity_pages=1;
    if (!t->allowed_count) return false;
    if (!t->affinity_restricted) {
        ksnprintf(out,size,"all 0-%u",(unsigned)t->allowed_count-1u);
        return true;
    }
    if (t->allowed_count==1) {
        ksnprintf(out,size,"%u",(unsigned)t->first_allowed_cpu);
        return true;
    }
    task_affinity_t mask;
    task_handle_t handle={t->id,t->lifecycle_generation};
    if (!scheduler_snapshot_affinity(handle,&mask) || !mask.restricted) return false;
    uint32_t per=width>=118 ? 8u : 2u;
    uint32_t pages=1+(t->allowed_count-1)/per;
    if (nav->affinity_page>=pages) nav->affinity_page=0;
    uint32_t start=nav->affinity_page*per, count=0;
    size_t used=0;
    for (uint32_t cpu=0;cpu<HOBBYOS_MAX_CPUS;++cpu) {
        if (!task_mask_has(&mask.allowed,cpu)) continue;
        if (!count && cpu!=t->first_allowed_cpu) return false;
        if (count>=start && count<start+per) {
            int n=ksnprintf(out+used,size-used,"%s%u",used ? "," : "",cpu);
            if (n<0 || (size_t)n>=size-used) return false;
            used+=(size_t)n;
        }
        ++count;
    }
    if (count!=t->allowed_count) return false;
    nav->affinity_pages=pages;
    if (pages>1)
        ksnprintf(out+used,size-used," %u/%u <>",nav->affinity_page+1,pages);
    return true;
}

static void age_text(char *out,size_t size,uint64_t later,uint64_t earlier,const char *unit)
{
    if (!earlier || later<earlier) ksnprintf(out,size,"unknown");
    else ksnprintf(out,size,"%llums %s",(unsigned long long)((later-earlier)/1000000u),unit);
}

#define DETAIL_CAP 160u
static void selected_details(const taskman_model_t *m,taskman_navigation_t *nav,
                             uint64_t now,uint32_t width,char lines[2][DETAIL_CAP])
{
    if (nav->selected_index>=m->count) {
        ksnprintf(lines[0],DETAIL_CAP,"No task selected");
        ksnprintf(lines[1],DETAIL_CAP,"%s",m->capture_stale ? "STALE" :
                  (m->capture_changed || nav->selection_changed) ? "CHANGED" : "");
        return;
    }
    const task_snapshot_t *t=&m->tasks[nav->selected_index];
    char cpu[12]="-", last[12]="-", allowed[64], progress[32], age[32];
    bool active=t->is_current || t->on_cpu;
    if (active) ksnprintf(cpu,sizeof(cpu),"%u",t->current_cpu_slot);
    if (t->last_run_end_ns && t->last_run_slot!=TASK_CPU_SLOT_NONE)
        ksnprintf(last,sizeof(last),"%u",t->last_run_slot);
    bool known=selected_affinity(t,nav,width,allowed,sizeof(allowed));
    ksnprintf(lines[0],DETAIL_CAP,"CPU %s | Last %s | Allowed %s | Wait %s",
              cpu,last,known ? allowed : "unknown",task_format_wait_reason(t));
    if (active) ksnprintf(progress,sizeof(progress),"active");
    else if (!t->last_run_end_ns) ksnprintf(progress,sizeof(progress),"never");
    else age_text(progress,sizeof(progress),m->sample_time_ns,t->last_run_end_ns,"ago");
    age_text(age,sizeof(age),now,m->sample_time_ns,"old");
    const char *flag=m->capture_stale ? " | STALE" :
        (!known || m->capture_changed || nav->selection_changed) ? " | CHANGED" : "";
    int n=ksnprintf(lines[1],DETAIL_CAP,"Last run %s | Sample %s | Gen %llu%s",
                    progress,age,(unsigned long long)t->lifecycle_generation,flag);
    if (n<0 || (uint32_t)n>width)
        ksnprintf(lines[1],DETAIL_CAP,"Run %s | Sample %s%s",progress,age,flag);
}

static void sample_memory_and_cpu(taskman_model_t *m)
{
    m->interval_ns = g_taskman_sampler.cpu.initialized ?
        monotonic_delta(m->sample_time_ns, g_taskman_sampler.cpu.sample_time_ns) : 0;
    m->ram_valid = pmm_try_live_stats(&m->ram);
    m->heap_valid = heap_try_live_stats(&m->heap);
    m->pending_bytes = scheduler_pending_release_bytes();
    m->memory_partial = 0;
    if ((g_taskman_sampler.cpu.initialized && !m->interval_ns) ||
        !task_usage_sample(&g_taskman_sampler, m->tasks, m->count, m->sample_time_ns,
                           m->samples, m->capacity, heap_task_usage)) {
        memset(m->samples, 0, m->count * sizeof(*m->samples));
        m->memory_partial = 1;
        return;
    }
    for (uint32_t i=0; i<m->count; ++i)
        if (!m->samples[i].memory_valid) m->memory_partial = 1;
}

static bool render(taskman_ui_context_t *c, bool sample)
{
    /* Reuse only a completely presented table. A failed or fallback frame
     * makes the next attempt visit every visible row, including the tail. */
    bool retained = !sample && c->painted;
    c->painted = false;
    taskman_layout_t l;
    if (!taskman_layout_compute(console_get_max_cols(), console_get_max_rows(),
                                c->cursor_x, c->cursor_y, &l)) return false;
    console_region_t r={l.region_x,l.region_y,l.region_width,l.region_height};
    if(!r.width||!r.height||r.width>CONSOLE_MAX_COLS_STORAGE)return false;
    if(!visual_workspace_ensure(c))return false;
    retained = retained && c->previous_valid && region_equal(&c->previous_region, &r) &&
        c->layout.mode == l.mode && c->layout.visible_task_rows == l.visible_task_rows &&
        c->scroll_before == console_scroll_count() && !console_is_render_suspended();
#ifdef HOBBYOS_TASKMAN_NEGATIVE_CLEAR_EVERY_FRAME
    retained = false;
    if(c->previous_valid){if(!console_region_clear(&c->previous_region,
       CONSOLE_COLOR_HOBBYOS_BLUE))return false;c->stable_frame_full_clears++;}
#else
    bool geometry_changed=c->previous_valid&&!region_equal(&c->previous_region,&r);
    if(geometry_changed){
       if(!console_region_clear(&c->previous_region,CONSOLE_COLOR_HOBBYOS_BLUE))return false;
       c->geometry_clears++;
    }
#endif
    c->layout=l;c->previous_region=r;c->previous_valid=1;
    char*line=c->visual->text_scratch;
    taskman_view_diagnostics_t diag;
    if(l.mode==TASKMAN_LAYOUT_TOO_NARROW||l.mode==TASKMAN_LAYOUT_TOO_SHORT){
        text_line(line,r.width,"HobbyOS TASKMAN V2");
        if(!taskman_view_text_cells(line,r.width,TASKMAN_VIEW_TEXT_TITLE,r.width,
          c->visual->row_cells,c->visual->row_capacity)||!present_row(c,&r,0,false))return false;
        for(uint32_t row=1;row<r.height;row++){
            if(row==1)text_line(line,r.width,l.mode==TASKMAN_LAYOUT_TOO_NARROW?
              "Console too narrow: need cols >= 71 | ESC exits":
              "Console too short | ESC exits");else text_line(line,r.width,"");
            if(!taskman_view_text_cells(line,r.width,row==1?TASKMAN_VIEW_TEXT_FALLBACK:
              TASKMAN_VIEW_TEXT_EMPTY,r.width,c->visual->row_cells,c->visual->row_capacity)||
              !present_row(c,&r,row,false))return false;
        }
        c->previous_task_rows=0;c->fallback_frames++;return true;
    }
    c->schema_builds++;
    if(!taskman_table_schema_build(l.mode,r.width,&c->visual->schema)){
        c->schema_failures++;return false;
    }
#ifdef HOBBYOS_SELFTEST
    if (sample) taskman_cost_collect(true);
#endif
    bool fresh=sample && model_capture(&c->model);
    if (sample && !fresh && !c->model.capture_stale) {
        text_line(line,r.width,"HobbyOS TASKMAN V2 | Sample unavailable | Retrying | ESC exits");
        if (taskman_view_text_cells(line,r.width,TASKMAN_VIEW_TEXT_FALLBACK,r.width,
                                   c->visual->row_cells,c->visual->row_capacity))
            present_row(c,&r,0,false);
        return false;
    }
    if (fresh) sample_memory_and_cpu(&c->model);
    else if (sample) for (uint32_t i=0; i<c->model.count; ++i)
        c->model.samples[i].valid = c->model.samples[i].delta_valid = 0;
    for(uint32_t i=0;fresh && i<c->model.count;i++)if(c->model.tasks[i].state==TASK_ZOMBIE)
        reaptest_zombie_mem_observe_taskman(c->model.tasks[i].id,
                                            c->model.tasks[i].kernel_mem_est_bytes);
    for(uint32_t i=0;fresh && i<c->model.count;i++)task_view_trace_emit("TASKMAN",
        &c->model.tasks[i],&c->model.samples[i]);
#ifdef HOBBYOS_SELFTEST
    taskman_cost_collect(false);
    if (fresh) taskmantest_live_select(&c->nav);
#endif
    taskman_navigation_reconcile(&c->nav,c->model.tasks,c->model.count,
                                 l.visible_task_rows);
    uint64_t page_bad=c->nav.page_index>=c->nav.page_count;
    uint64_t selection_bad=c->model.count&&c->nav.selected_index>=c->model.count;
    uint64_t duplicates=0;for(uint32_t i=1;i<c->model.count;i++)
        if(c->model.tasks[i-1].id==c->model.tasks[i].id)duplicates++;
    uint64_t hidden=c->model.count<c->model.total&&!c->model.truncated;
    if(page_bad||selection_bad||duplicates||hidden){irq_flags_t sf=spin_lock_irqsave(&g_taskman_stats_lock);
      g_taskman_stats.page_range_violations+=page_bad;g_taskman_stats.selection_range_violations+=selection_bad;
      g_taskman_stats.duplicate_row_ids+=duplicates;g_taskman_stats.hidden_truncations+=hidden;
      spin_unlock_irqrestore(&g_taskman_stats_lock,sf);}

    if(!taskman_view_build_title_text(&l,c->refresh_ms,&c->nav,line,
       CONSOLE_MAX_COLS_STORAGE+1u,c->visual->left_scratch,
       CONSOLE_MAX_COLS_STORAGE+1u,c->visual->right_scratch,
       CONSOLE_MAX_COLS_STORAGE+1u,&diag))return false;
    account_view_diag(c,&diag);
    if(!taskman_view_text_cells(line,r.width,TASKMAN_VIEW_TEXT_TITLE,
       diag.split_right_offset,c->visual->row_cells,c->visual->row_capacity)||
       !present_row(c,&r,0,false))return false;

    taskman_summary_t sum;taskman_summary_compute(c->model.tasks,c->model.count,&sum);
    char(*formatted)[CONSOLE_MAX_COLS_STORAGE+1u]=(void*)c->visual->text_scratch;
    uint8_t format_truncated=0;uint32_t summary_count=taskman_format_summary_lines(&l,
      &sum,&c->model,c->refresh_ms,c->model.sample_time_ns,&c->nav,formatted,2,&format_truncated);
    if(summary_count!=2u||format_truncated){irq_flags_t sf=spin_lock_irqsave(&g_taskman_stats_lock);
      g_taskman_stats.summary_format_failures++;g_taskman_stats.builder_truncations+=format_truncated;
      spin_unlock_irqrestore(&g_taskman_stats_lock,sf);return false;}
    bool short_view=l.footer_rows==4;
    for(uint32_t i=0;i<(short_view?1u:2u);i++){if(!taskman_view_text_cells(formatted[i],r.width,
      TASKMAN_VIEW_TEXT_SUMMARY,r.width,c->visual->row_cells,c->visual->row_capacity)||
      !present_row(c,&r,1u+i,false))return false;}

    uint32_t header_row=l.title_rows+l.summary_rows;
    if(!taskman_view_build_header(&c->visual->schema,c->visual->row_cells,
       c->visual->row_capacity,&diag))return false;
    account_view_diag(c,&diag);
    if(!present_row(c,&r,header_row,false))return false;
    uint32_t remaining=c->model.count>c->nav.first_visible?
                       c->model.count-c->nav.first_visible:0;
    uint32_t requested=taskman_rows_requested(remaining,l.visible_task_rows);
    if(requested>l.visible_task_rows)return false;
    retained = retained && c->painted_first == c->nav.first_visible &&
               requested == c->previous_task_rows;
    for(uint32_t shown=0;shown<l.visible_task_rows;shown++){
        /* The title, summaries, header and all detail lines are always
         * presented. In a retained page only two task rows can change. */
        uint32_t index = c->nav.first_visible + shown;
        if (retained && index != c->painted_selection && index != c->nav.selected_index)
            continue;
        bool tail=shown>=requested&&shown<c->previous_task_rows;
        if(shown<requested){uint32_t i=c->nav.first_visible+shown;
          if(!taskman_view_build_row(&c->visual->schema,&c->model.tasks[i],
            &c->model.samples[i],i==c->nav.selected_index,c->visual->row_cells,
            c->visual->row_capacity,&diag)){irq_flags_t sf=spin_lock_irqsave(&g_taskman_stats_lock);
            g_taskman_stats.row_overflows++;spin_unlock_irqrestore(&g_taskman_stats_lock,sf);return false;}
          account_view_diag(c,&diag);
        }else cells_empty(c->visual,r.width);
        if(!present_row(c,&r,header_row+1u+shown,tail))return false;
    }
    c->previous_task_rows=requested;

    char details[2][DETAIL_CAP];
    selected_details(&c->model,&c->nav,clock_monotonic_ns(),r.width,details);
    uint32_t footer_row=r.height-l.footer_rows;
    if (!taskman_memory_lines(&c->model, c->nav.selected_index, r.width, formatted))
        return false;
    for (unsigned i=0; i<2; ++i) {
        uint32_t row=short_view ? (i ? r.height-2 : 2) : footer_row+i;
        if (!taskman_view_text_cells(formatted[i],r.width,TASKMAN_VIEW_TEXT_SUMMARY,
            r.width,c->visual->row_cells,c->visual->row_capacity) ||
            !present_row(c,&r,row,false)) return false;
    }
    if (!short_view) footer_row+=2;
    for (uint32_t i=0;i<2u;i++) {
        text_line(line,r.width,details[i]);
        if (!taskman_view_text_cells(line,r.width,TASKMAN_VIEW_TEXT_SUMMARY,r.width,
            c->visual->row_cells,c->visual->row_capacity) ||
            !present_row(c,&r,footer_row+i,false)) return false;
    }
    uint32_t footer_count=taskman_format_footer_lines(&l,&c->model,&c->nav,
      formatted,2,&format_truncated);
    if(footer_count!=2u||format_truncated){irq_flags_t sf=spin_lock_irqsave(&g_taskman_stats_lock);
      g_taskman_stats.footer_format_failures++;g_taskman_stats.builder_truncations+=format_truncated;
      spin_unlock_irqrestore(&g_taskman_stats_lock,sf);return false;}
    footer_row+=2u;
    for(uint32_t i=short_view?1u:0u;i<2u;i++){if(!taskman_view_text_cells(formatted[i],r.width,
      TASKMAN_VIEW_TEXT_FOOTER,r.width,c->visual->row_cells,c->visual->row_capacity)||
      !present_row(c,&r,footer_row+i,false))return false;}
    c->painted_first = c->nav.first_visible;
    c->painted_selection = c->nav.selected_index;
    c->painted = !console_is_render_suspended();
    if (!fresh) return true; /* Retained rows do not count as a new observation. */
    if(!c->full_frames)c->first_frame_full_presents++;
    record_full_frame(c);return true;
}

static taskman_input_action_t process_input(taskman_ui_context_t *c,modal_session_token_t token)
{
    input_event_t e;
#ifdef HOBBYOS_INPUT_TIMING
    c->timed_selection = (input_event_t){0};
#endif
    /* Present each navigation action before consuming another one. Bound
     * ignored traffic too so it cannot starve sampling or cancellation. */
    for (unsigned i = 0; i < 16 && modal_session_try_pop(token, &e) == MODAL_INPUT_OK; ++i) {
        c->inputs++;
#if defined(HOBBYOS_INPUT_COST_ENABLED) || defined(HOBBYOS_INPUT_TIMING)
        uint32_t previous = c->nav.selected_index;
#endif
        taskman_input_action_t action = taskman_navigation_input(
            &c->nav, e, c->model.count, c->layout.visible_task_rows);
        if (action == TASKMAN_ACTION_EXIT) {
#ifdef HOBBYOS_INPUT_TIMING
            if (e.type == INPUT_EVENT_CHAR && e.value == 27) input_timing_finish();
#endif
            return action;
        }
#ifdef HOBBYOS_INPUT_TIMING
        if (previous != c->nav.selected_index) c->timed_selection = e;
#endif
#ifdef HOBBYOS_INPUT_COST_ENABLED
        if (previous != c->nav.selected_index && e.type == INPUT_EVENT_SPECIAL &&
            (e.value == KEY_SPECIAL_UP || e.value == KEY_SPECIAL_DOWN))
            taskman_cost_selection(e);
#endif
        if (action != TASKMAN_ACTION_NONE) return action;
        c->ignored++;
    }
    return TASKMAN_ACTION_NONE;
}

/* Keep an absolute sampling grid. A selection redraw uses the previous
 * observation and leaves both the grid and the CPU/heap baselines intact. */
static bool sample_due(uint64_t now, uint32_t period, uint64_t *next)
{
    if (now < *next) return false;
    uint64_t remaining = period - (*next ? (now - *next) % period : 0);
    *next = now + remaining;
    return true;
}

static int ui_entry(modal_session_token_t token, void *arg)
{
    taskman_ui_context_t *c = arg;
    if (!c) return 1;
    c->route_generation = token.route_generation;
    task_handle_t owner = {token.owner_task_id, token.owner_lifecycle_generation};
    console_get_cursor(&c->cursor_x, &c->cursor_y);
    c->cursor_valid = 1;
    c->scroll_before = console_scroll_count();
    console_region_stats_t before;
    console_region_stats_snapshot(&before);
    c->clipped_before = before.clipped_writes;
    task_cpu_sampler_reset(&g_taskman_sampler.cpu);
    for (;;) {
        task_cancel_point();
#ifdef HOBBYOS_SELFTEST
        taskman_cost_begin_frame();
#endif
        taskman_input_action_t action = process_input(c, token);
        if (action == TASKMAN_ACTION_EXIT) break;
        bool sample = sample_due(clock_monotonic_ms(), c->refresh_ms, &c->next_sample_ms);
        if (sample || action != TASKMAN_ACTION_NONE) {
#ifdef HOBBYOS_INPUT_TIMING
            if (c->timed_selection.type == INPUT_EVENT_SPECIAL)
                input_timing_begin_draw(c->timed_selection);
#endif
            console_begin_batch();
            bool rendered = render(c, sample);
            if (!rendered) c->render_failures++;
            console_end_batch();
#ifdef HOBBYOS_INPUT_TIMING
            if (rendered && c->timed_selection.type == INPUT_EVENT_SPECIAL)
                input_timing_present(c->timed_selection);
#endif
#ifdef HOBBYOS_SELFTEST
            if (!taskman_cost_end_frame(&c->model, rendered, c->full_frames, c->next_sample_ms))
                break;
            if (sample && taskmantest_live_frame(&c->model, &c->nav, c->full_frames, rendered))
                break;
#endif
            if (rendered && c->auto_exit_target_full_frames &&
                c->full_frames >= c->auto_exit_target_full_frames) {
                c->auto_exit_reached = 1;
                break;
            }
        }
        task_wait_result_t wait = input_router_modal_wait_until(
            owner, token.route_generation, c->next_sample_ms);
        if (wait == TASK_WAIT_RESULT_CANCELLED) task_cancel_point();
        if (wait == TASK_WAIT_RESULT_CANCELLED || wait == TASK_WAIT_RESULT_ERROR) {
            ++c->render_failures;
            return 1;
        }
    }
    return 0;
}

static void auto_exit_sentinel(const taskman_ui_context_t *c,bool pass)
{
    /* Other CPUs may retire stacks while this summary is in flight. */
    char line[384];
    int n=ksnprintf(line,sizeof(line),
        "[TASKMAN][AUTO_EXIT] %s target=%u full_frames=%llu fallback_frames=%llu"
        " mode=%s pages=%u captured=%u render_failures=%llu modal_scroll=%llu"
        " shell_exit_scroll=%llu max_gap_ms=%llu\n",
        pass ? "PASS" : "FAIL",c->auto_exit_target_full_frames,
        (unsigned long long)c->full_frames,(unsigned long long)c->fallback_frames,
        layout_mode_name(c->layout.mode),c->nav.page_count,c->model.count,
        (unsigned long long)c->render_failures,(unsigned long long)c->modal_scroll_delta,
        (unsigned long long)c->shell_exit_scroll_delta,c->max_full_frame_gap_ns/1000000ULL);
    serial_write_all(n>0 && (size_t)n<sizeof(line) ? line :
                     "[TASKMAN][AUTO_EXIT] FAIL reason=format\n");
}

static void ui_cleanup(void *arg,int result,bool completed)
{(void)result;(void)completed;taskman_ui_context_t*c=arg;if(!c)return;
 input_router_modal_disarm(c->route_generation);
 c->cleanup_recorded=1;uint32_t stale=0;if(c->previous_valid){
  if(console_region_clear(&c->previous_region,CONSOLE_COLOR_HOBBYOS_BLUE))
   c->cleanup_clears++;
  else c->render_failures++;
  console_region_count_nonblank(&c->previous_region,&stale);}
 uint64_t modal_scroll_end=console_scroll_count();
 c->modal_scroll_delta=monotonic_delta(modal_scroll_end,c->scroll_before);
 if(c->cursor_valid){console_set_cursor(c->cursor_x,c->cursor_y);console_write("TASKMAN exited.\n");}
 c->shell_exit_scroll_delta=monotonic_delta(console_scroll_count(),modal_scroll_end);
 console_region_stats_t rs;console_region_stats_snapshot(&rs);
 uint64_t session_clipped=monotonic_delta(rs.clipped_writes,c->clipped_before);
 bool armed=c->auto_exit_target_full_frames!=0;
 bool shortfall=armed&&(!c->auto_exit_reached||c->full_frames<c->auto_exit_target_full_frames);
 bool auto_pass=armed&&c->auto_exit_reached&&c->full_frames>=c->auto_exit_target_full_frames&&
  !c->fallback_frames&&!c->render_failures&&!c->modal_scroll_delta&&
  !c->stable_frame_full_clears&&!c->separator_mismatches&&!c->field_overflows&&
  !c->split_overlaps&&(c->layout.mode==TASKMAN_LAYOUT_WIDE||
  c->layout.mode==TASKMAN_LAYOUT_COMPACT)&&c->nav.page_count>=1&&c->model.count>0;
 irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);
#define ADD_STAT(field) g_taskman_stats.field+=c->field
 g_taskman_stats.sessions++;g_taskman_stats.frames+=c->full_frames;
 g_taskman_stats.full_frames+=c->full_frames;g_taskman_stats.fallback_frames+=c->fallback_frames;
 g_taskman_stats.auto_exit_sessions+=armed;g_taskman_stats.auto_exit_shortfalls+=shortfall;
 if(c->max_full_frame_gap_ns>g_taskman_stats.max_full_frame_gap_ns)
  g_taskman_stats.max_full_frame_gap_ns=c->max_full_frame_gap_ns;
 g_taskman_stats.inputs+=c->inputs;g_taskman_stats.ignored_inputs+=c->ignored;
 g_taskman_stats.render_failures+=c->render_failures;g_taskman_stats.page_changes+=c->nav.page_changes;
 g_taskman_stats.selection_changes+=c->nav.selection_changes;g_taskman_stats.clamps+=c->nav.clamps;
 g_taskman_stats.model_reallocations+=c->model.reallocations;
 g_taskman_stats.scroll_delta+=c->modal_scroll_delta;g_taskman_stats.last_session_scroll_delta=c->modal_scroll_delta;
 g_taskman_stats.shell_exit_scroll_delta+=c->shell_exit_scroll_delta;
 g_taskman_stats.last_session_shell_exit_scroll_delta=c->shell_exit_scroll_delta;
 g_taskman_stats.last_session_full_frames=c->full_frames;
 g_taskman_stats.last_session_fallback_frames=c->fallback_frames;
 g_taskman_stats.last_session_clipped_writes=session_clipped;
 g_taskman_stats.total_clipped_writes+=session_clipped;g_taskman_stats.stale_cells+=stale;
 g_taskman_stats.model_allocation_failures+=c->model.allocation_failed;
 g_taskman_stats.region_writes=rs.writes;g_taskman_stats.region_clears=rs.clears;
 ADD_STAT(present_calls);ADD_STAT(rows_examined);ADD_STAT(rows_changed);ADD_STAT(rows_unchanged);
 ADD_STAT(cells_examined);ADD_STAT(cells_changed);ADD_STAT(cells_unchanged);
 ADD_STAT(glyph_changes);ADD_STAT(style_changes);ADD_STAT(first_frame_full_presents);
 ADD_STAT(cleanup_clears);g_taskman_stats.geometry_invalidation_clears+=c->geometry_clears;
 ADD_STAT(stable_frame_full_clears);ADD_STAT(tail_rows_cleared_by_present);
 ADD_STAT(schema_builds);ADD_STAT(schema_failures);ADD_STAT(separator_mismatches);
 ADD_STAT(field_overflows);ADD_STAT(field_truncations);ADD_STAT(split_overlaps);
 g_taskman_stats.last_session_present_calls=c->present_calls;
 g_taskman_stats.last_session_rows_examined=c->rows_examined;
 g_taskman_stats.last_session_rows_changed=c->rows_changed;
 g_taskman_stats.last_session_rows_unchanged=c->rows_unchanged;
 g_taskman_stats.last_session_cells_examined=c->cells_examined;
 g_taskman_stats.last_session_cells_changed=c->cells_changed;
 g_taskman_stats.last_session_cells_unchanged=c->cells_unchanged;
 g_taskman_stats.last_session_glyph_changes=c->glyph_changes;
 g_taskman_stats.last_session_style_changes=c->style_changes;
 g_taskman_stats.last_session_first_frame_full_presents=c->first_frame_full_presents;
 g_taskman_stats.last_session_cleanup_clears=c->cleanup_clears;
 g_taskman_stats.last_session_geometry_clears=c->geometry_clears;
 g_taskman_stats.last_session_stable_frame_full_clears=c->stable_frame_full_clears;
 g_taskman_stats.last_session_tail_rows_cleared_by_present=c->tail_rows_cleared_by_present;
 g_taskman_stats.last_session_separator_mismatches=c->separator_mismatches;
 g_taskman_stats.last_session_field_overflows=c->field_overflows;
 g_taskman_stats.last_session_split_overlaps=c->split_overlaps;
 g_taskman_stats.last_captured=c->model.count;g_taskman_stats.last_total=c->model.total;
 g_taskman_stats.last_pages=c->nav.page_count;g_taskman_stats.last_visible_rows=c->layout.visible_task_rows;
 g_taskman_stats.last_selected_id=c->nav.selected_id;
 g_taskman_stats.last_layout_mode=c->layout.mode;g_taskman_stats.last_truncated=c->model.truncated;
#undef ADD_STAT
 spin_unlock_irqrestore(&g_taskman_stats_lock,f);
 if(armed)auto_exit_sentinel(c,auto_pass);
 taskman_model_release(&c->model);
 visual_workspace_release(c);f=spin_lock_irqsave(&g_taskman_stats_lock);
 g_taskman_stats.model_live=0;spin_unlock_irqrestore(&g_taskman_stats_lock,f);}

void taskman_stats_snapshot(taskman_stats_t *o){if(!o)return;irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);*o=g_taskman_stats;spin_unlock_irqrestore(&g_taskman_stats_lock,f);}
void taskman_test_set_cap(uint32_t cap){__atomic_store_n(&g_test_cap,cap?cap:TASKMAN_V1_MAX_ENTRIES,__ATOMIC_RELEASE);}
void taskman_test_fail_next_allocation(void){__atomic_store_n(&g_fail_next_allocation,1,__ATOMIC_RELEASE);}
bool taskman_test_set_geometry(uint32_t cols,uint32_t rows){uint32_t rc=taskman_real_cols(),rr=taskman_real_rows();if(!cols||!rows||cols>rc||rows>rr)return false;__atomic_store_n(&g_test_cols,cols,__ATOMIC_RELEASE);__atomic_store_n(&g_test_rows,rows,__ATOMIC_RELEASE);return true;}
void taskman_test_clear_geometry(void){__atomic_store_n(&g_test_cols,0,__ATOMIC_RELEASE);__atomic_store_n(&g_test_rows,0,__ATOMIC_RELEASE);}
void taskman_test_reset_controls(void){taskman_test_set_cap(TASKMAN_V1_MAX_ENTRIES);taskman_test_clear_geometry();__atomic_store_n(&g_fail_next_allocation,0,__ATOMIC_RELEASE);__atomic_store_n(&g_test_auto_exit_after_full_frames,0,__ATOMIC_RELEASE);}
uint32_t taskman_test_auto_exit_pending(void){return __atomic_load_n(&g_test_auto_exit_after_full_frames,__ATOMIC_ACQUIRE);}
bool taskman_test_controls_default(void){return __atomic_load_n(&g_test_cap,__ATOMIC_ACQUIRE)==TASKMAN_V1_MAX_ENTRIES&&!__atomic_load_n(&g_test_cols,__ATOMIC_ACQUIRE)&&!__atomic_load_n(&g_test_rows,__ATOMIC_ACQUIRE)&&!__atomic_load_n(&g_fail_next_allocation,__ATOMIC_ACQUIRE)&&!taskman_test_auto_exit_pending();}
bool taskman_test_arm_auto_exit_full_frames(uint32_t frames)
{if(!frames||frames>100000||modal_session_is_active())return false;irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);bool idle=!g_taskman_stats.model_live;spin_unlock_irqrestore(&g_taskman_stats_lock,f);if(!idle)return false;uint32_t expected=0;return __atomic_compare_exchange_n(&g_test_auto_exit_after_full_frames,&expected,frames,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);}
bool taskman_test_stats_reset(void)
{if(modal_session_is_active()||!taskman_test_controls_default())return false;irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);if(g_taskman_stats.model_live){spin_unlock_irqrestore(&g_taskman_stats_lock,f);return false;}memset(&g_taskman_stats,0,sizeof(g_taskman_stats));spin_unlock_irqrestore(&g_taskman_stats_lock,f);return true;}
int cmd_taskman(int argc,char **argv){uint32_t refresh=TASKMAN_DEFAULT_REFRESH_MS;if(argc>2){console_write("Usage: taskman [refresh_ms]\n");serial_write_all("Usage: taskman [refresh_ms]\n");return 1;}if(argc==2&&!taskman_refresh_parse(argv[1],&refresh)){console_write("taskman: refresh_ms must be 50..2000\n");serial_write_all("taskman: refresh_ms must be 50..2000\n");return 1;}taskman_ui_context_t c;memset(&c,0,sizeof(c));c.refresh_ms=refresh;c.auto_exit_target_full_frames=__atomic_exchange_n(&g_test_auto_exit_after_full_frames,0,__ATOMIC_ACQ_REL);irq_flags_t f=spin_lock_irqsave(&g_taskman_stats_lock);g_taskman_stats.model_live=1;spin_unlock_irqrestore(&g_taskman_stats_lock,f);modal_ui_run_result_t r;modal_ui_run_status_t s=modal_ui_run_sync("taskman-ui",ui_entry,ui_cleanup,&c,&r);if(s!=MODAL_UI_RUN_OK){taskman_model_release(&c.model);visual_workspace_release(&c);f=spin_lock_irqsave(&g_taskman_stats_lock);g_taskman_stats.model_live=0;if(c.auto_exit_target_full_frames&&!c.cleanup_recorded){g_taskman_stats.auto_exit_sessions++;g_taskman_stats.auto_exit_shortfalls++;}spin_unlock_irqrestore(&g_taskman_stats_lock,f);console_write("taskman: modal UI failed\n");return 1;}return 0;}
