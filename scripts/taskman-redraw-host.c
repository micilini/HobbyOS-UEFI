/* Drive two independent displays through the kernel renderer and console.
 * One always visits every row. The other retains only eligible table rows.
 * The glyph sink makes each ASCII code recoverable from its eight pixels. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/graphics/console.c"
#ifndef TASKMAN_SOURCE
#define TASKMAN_SOURCE "../kernel/src/shell/commands/cmd_taskman.c"
#endif
#include TASKMAN_SOURCE

enum { WIDTH=251, HEIGHT=125, TASKS=31 };
typedef struct {
    taskman_ui_context_t ui;
    task_snapshot_t tasks[TASKS];
    task_cpu_sample_t samples[TASKS];
    unsigned char workspace[TASKS*1024];
    uint32_t pixels[HEIGHT][WIDTH*8];
    uint32_t origin;
    uint64_t scrolls, writes;
} display_t;
static display_t screen[2], *sink;
static uint32_t checks, partial, failures;
static uint64_t saved_rows;
static unsigned allocated, freed, fail_at, refused;
static uint64_t time_ns=1000000000;
static task_affinity_t policy;
static Framebuffer fb={.Width=WIDTH*8+2*CONSOLE_PAD_X, .Height=HEIGHT+2*CONSOLE_PAD_Y};
static uint8_t glyph[256];
static Psf1_Header header={.magic={0x36,0x04},.charsize=1};
static Psf1_Font font={.psf_header=&header,.glyph_buffer=glyph};
volatile int g_panic_in_progress;

void *kmalloc(size_t bytes)
{
    if (allocated+1 == fail_at) return NULL;
    ++allocated;
    return malloc(bytes);
}
void kfree(void *ptr) { assert(ptr); ++freed; free(ptr); }
bool scheduler_snapshot_affinity(task_handle_t task, task_affinity_t *out)
{ assert(task.id==3 && task.lifecycle_generation==7); *out=policy; return true; }
const char *scheduler_task_state_to_string(task_state_t s)
{ assert(s==TASK_BLOCKED); return "BLOCKED"; }
const char *scheduler_task_kill_state_to_string(const task_snapshot_t *t)
{ assert(t); return "NO"; }
size_t scheduler_snapshot_workspace_bytes(uint32_t n) { return n*1024; }
task_snapshot_result_t scheduler_snapshot_buffered(task_snapshot_t *out, uint32_t cap,
    uint32_t offset, void *workspace, size_t bytes)
{
    assert(!offset && workspace && bytes>=cap*1024);
    if (refused) return (task_snapshot_result_t){.status=TASK_OBSERVE_EXHAUSTED};
    if (cap) for (unsigned i=0; i<3; ++i) out[i].runtime_ns_total+=100000;
    return (task_snapshot_result_t){.status=TASK_OBSERVE_OK,.attempts=1,.registry_generation=2,
        .sample_time_ns=time_ns,.written=cap ? 3 : 0,.total=3};
}

bool graphics_bind_framebuffer(Framebuffer *f,void *back) { return f == &fb && !back; }
bool graphics_framebuffer_is_bound(void) { return true; }
Framebuffer *graphics_framebuffer(void) { return &fb; }
void swap_buffers(void) {}
void put_pixel(uint32_t x,uint32_t y,uint32_t color)
{
    assert(x >= CONSOLE_PAD_X && x < WIDTH*8+CONSOLE_PAD_X);
    assert(y >= CONSOLE_PAD_Y && y < HEIGHT+CONSOLE_PAD_Y);
    sink->pixels[y-CONSOLE_PAD_Y][x-CONSOLE_PAD_X] = color;
    ++sink->writes;
}
void spinlock_init(spinlock_t *lock) { lock->word = 0; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{ assert(!lock->word); lock->word=SPINLOCK_HELD; return 512; }
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t f)
{ assert(lock->word==SPINLOCK_HELD && f==512); lock->word=0; }
void serial_write_all(const char *s) { (void)s; abort(); }
void serial_putc_all(char c) { (void)c; abort(); }
uint32_t smp_online_cpu_count(void) { return 4; }
uint64_t clock_monotonic_ns(void) { return time_ns; }
uint64_t scheduler_pending_release_bytes(void) { return 0; }
bool heap_task_usage(uint64_t id,uint64_t generation,HeapTaskUsage *out)
{ *out=(HeapTaskUsage){id,generation+id}; return true; }
bool heap_try_live_stats(HeapLiveStats *out) { *out=(HeapLiveStats){52,4096}; return true; }
bool pmm_try_live_stats(PmmLiveStats *out) { *out=(PmmLiveStats){0}; return true; }

static void prepare(unsigned side)
{
    display_t *screen_side = &screen[side];
    screen_side->origin = side*500;
    taskman_ui_context_t *ui = &screen_side->ui;
    ui->refresh_ms = 50;
    ui->model = (taskman_model_t){.tasks=screen_side->tasks,.samples=screen_side->samples,
        .capacity=TASKS,.count=TASKS,.total=TASKS,.frames=1,.sample_time_ns=time_ns,
        .workspace=screen_side->workspace,.workspace_bytes=sizeof(screen_side->workspace),
        .ram_valid=1,.heap_valid=1,.interval_ns=50000000};
    for (unsigned i=0; i<TASKS; ++i) {
        task_snapshot_t *t = &ui->model.tasks[i];
        *t = (task_snapshot_t){.id=i+3,.lifecycle_generation=i+7,.state=TASK_BLOCKED,
            .wait_active=1,.wait_kind=TASK_WAIT_SEMAPHORE,.allowed_count=4,.last_run_slot=i%4,
            .kernel_mem_est_bytes=17368,.last_run_end_ns=time_ns-5000000,.runtime_ns_total=i*1000000};
        snprintf(t->name,sizeof(t->name),"row-%02u",i);
        ui->model.samples[i]=(task_cpu_sample_t){.memory_valid=1,.delta_valid=1,
            .live_bytes=i*1000,.peak_bytes=i*1024,.delta_bytes=-(int64_t)i};
    }
    ui->model.tasks[0].affinity_restricted=1;
    ui->model.tasks[0].allowed_count=12;
    policy.restricted=true;
    for (unsigned i=0; i<12; ++i) assert(task_mask_add(&policy.allowed,i));
}

enum draw { FULL, ROWS_ONLY, SCROLL, SAMPLE, REFUSED };
static void compare(unsigned width, unsigned height, unsigned key, enum draw kind)
{
    ++checks;
    time_ns+=3000000;
    g_test_cols=width;
    g_test_rows=height;
    uint64_t visited[2];
    for (unsigned side=0; side<2; ++side) {
        sink=&screen[side];
        taskman_ui_context_t *ui=&sink->ui;
        g_view_start_line=sink->origin;
        g_region_stats.scroll_count=sink->scrolls;
        if (kind == SCROLL) {
            console_scroll();
            sink->origin=g_view_start_line;
            sink->scrolls=g_region_stats.scroll_count;
        }
        if (key) taskman_navigation_input(&ui->nav,input_event_special(key),
                                         ui->model.count,ui->layout.visible_task_rows);
        if (!side) ui->painted=false;
        taskman_ui_context_t before=*ui;
        console_region_stats_t io=g_region_stats;
        uint64_t pixels=sink->writes;
        task_cpu_sampler_reset(&g_taskman_sampler.cpu);
        refused = kind == REFUSED;
        console_begin_batch();
        assert(render(ui,kind==SAMPLE || kind==REFUSED));
        console_end_batch();
        assert(!g_console_batch && g_region_stats.rejected_regions==0 && !g_region_stats.clipped_writes);
        visited[side]=ui->rows_examined-before.rows_examined;
        assert(visited[side]==g_region_stats.present_rows-io.present_rows);
        assert(visited[side]==ui->present_calls-before.present_calls);
        assert(ui->cells_examined-before.cells_examined==visited[side]*width);
        assert(ui->cells_examined-before.cells_examined==g_region_stats.present_cells-io.present_cells);
        assert(ui->cells_changed-before.cells_changed==g_region_stats.changed_cells-io.changed_cells);
        assert(ui->cells_unchanged-before.cells_unchanged==g_region_stats.unchanged_cells-io.unchanged_cells);
        assert(ui->glyph_changes-before.glyph_changes==g_region_stats.glyph_changes-io.glyph_changes);
        assert(ui->style_changes-before.style_changes==g_region_stats.style_changes-io.style_changes);
        assert(ui->rows_changed+ui->rows_unchanged==ui->rows_examined);
        assert(ui->cells_changed+ui->cells_unchanged==ui->cells_examined);
        uint64_t clear=(g_region_stats.clears-io.clears)*
                       before.previous_region.width*before.previous_region.height;
        assert(sink->writes-pixels==8*(clear+ui->cells_changed-before.cells_changed));
        assert(ui->full_frames==before.full_frames+(kind==SAMPLE));
        if (kind != SAMPLE) assert(ui->model.sample_time_ns == before.model.sample_time_ns);
    }
    assert(!memcmp(screen[0].pixels,screen[1].pixels,sizeof(screen[0].pixels)));
    assert(!memcmp(&g_history[screen[0].origin],&g_history[screen[1].origin],
                   HEIGHT*sizeof(g_history[0])));
    assert(screen[0].writes==screen[1].writes);
    assert(visited[0]==height);
    taskman_ui_context_t *ui=&screen[1].ui;
    if (kind == ROWS_ONLY) {
        if (visited[1]>=height) fprintf(stderr,"frame %u width=%u height=%u key=%u visible=%u\n",
                                      checks,width,height,key,ui->layout.visible_task_rows);
        assert(visited[1]<height);
        assert(visited[1]<=height-ui->layout.visible_task_rows+2);
        ++partial;
    } else assert(visited[1]==height);
    saved_rows+=visited[0]-visited[1];
}

static void refuse_workspace(void)
{
    for (unsigned side=0; side<2; ++side) {
        taskman_ui_context_t *ui=&screen[side].ui;
        visual_workspace_release(ui);
        fail_at=allocated+1;
        assert(!render(ui,false) && !ui->painted);
        ++failures;
        fail_at=0;
    }
}

int main(void)
{
    for (unsigned i=0; i<256; ++i) glyph[i]=(i==' ' ? 0 : i);
    BootInfo boot={.framebuffer=&fb,.font=&font};
    console_init(&boot);
    prepare(0); prepare(1);
    compare(WIDTH,HEIGHT,0,FULL);
    unsigned warmup=allocated;
    for (unsigned i=0;i<100;i++)
        compare(WIDTH,HEIGHT,i%2 ? KEY_SPECIAL_UP : KEY_SPECIAL_DOWN,ROWS_ONLY);
    assert(allocated==warmup);
    compare(WIDTH,HEIGHT,KEY_SPECIAL_RIGHT,ROWS_ONLY);
    compare(WIDTH,HEIGHT,KEY_SPECIAL_LEFT,ROWS_ONLY);
    compare(118,18,KEY_SPECIAL_DOWN,FULL);
    compare(118,18,KEY_SPECIAL_DOWN,ROWS_ONLY);
    compare(130,18,KEY_SPECIAL_DOWN,FULL);
    compare(118,18,KEY_SPECIAL_UP,FULL);
    compare(118,18,KEY_SPECIAL_PAGE_DOWN,FULL);
    compare(118,18,KEY_SPECIAL_END,FULL);
    compare(118,18,KEY_SPECIAL_UP,ROWS_ONLY);
    compare(118,18,KEY_SPECIAL_HOME,FULL);
    compare(71,18,KEY_SPECIAL_DOWN,FULL);
    compare(71,18,KEY_SPECIAL_UP,ROWS_ONLY);
    compare(71,18,KEY_SPECIAL_RIGHT,ROWS_ONLY);
    compare(71,10,KEY_SPECIAL_DOWN,FULL);
    compare(71,10,KEY_SPECIAL_UP,FULL); /* Both of the two visible rows changed. */
    compare(71,10,KEY_SPECIAL_RIGHT,ROWS_ONLY);
    compare(70,10,0,FULL);
    compare(71,8,0,FULL);
    compare(71,18,0,FULL);
    refuse_workspace();
    compare(71,18,KEY_SPECIAL_DOWN,FULL);
    compare(71,18,KEY_SPECIAL_UP,ROWS_ONLY);
    compare(71,18,0,REFUSED);
    compare(71,18,0,SAMPLE);
    compare(71,18,KEY_SPECIAL_DOWN,ROWS_ONLY);
    compare(71,18,KEY_SPECIAL_UP,SCROLL);
    for (unsigned side=0;side<2;++side) {
        sink=&screen[side];
        assert(sink->ui.tail_rows_cleared_by_present);
        visual_workspace_release(&sink->ui);
    }
    assert(allocated==freed);
    printf("PASS frames=%u incremental=%u failures=%u saved_rows=%llu cells_per_frame=%u pixels_per_frame=%u\n",
           checks,partial,failures,(unsigned long long)saved_rows,HEIGHT*WIDTH,HEIGHT*WIDTH*8);
    return 0;
}
