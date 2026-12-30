/* Build with -ffunction-sections -Wl,--gc-sections to isolate the boot observer. */
#include <assert.h>
#include <stdio.h>
#include "../kernel/src/graphics/splash.c"

static Framebuffer video;
static unsigned suspended, messages;
volatile int g_panic_in_progress;
Framebuffer *graphics_framebuffer(void) { return &video; }
void console_set_render_suspended(uint8_t state) { suspended = state; }
void serial_write_all(const char *text) { assert(text && *text); ++messages; }

int main(void)
{
    static uint32_t pixels[500 * 400];
    uint32_t x, y;
    assert(!boot_spinner_position(55, 1080, &x, &y));
    assert(!boot_spinner_position(800, 100, &x, &y));
    assert(boot_spinner_position(1920, 1080, &x, &y) && x == 932 && y == 872);
    video = (Framebuffer){pixels, sizeof(pixels)-1, 480, 400, 500};
    boot_activity_begin();
    assert(!activity.drawing && !messages);
    video.BufferSize++;
    for (unsigned i=0; i<500*400; ++i) pixels[i]=0xabcde;
    boot_activity_begin();
    assert(activity.drawing && messages==1 && suspended);
    assert(boot_spinner_position(video.Width, video.Height, &x, &y));
    for (unsigned i=0; i<BOOT_SPINNER_STEPS; ++i) {
        boot_activity_at(i*20);
        assert(activity.phase == i);
        unsigned white=0;
        for (unsigned row=0; row<400; ++row) {
            for (unsigned col=0; col<500; ++col) {
                uint32_t value=pixels[row*500+col];
                if (row-y>=BOOT_SPINNER_SIZE || col-x>=BOOT_SPINNER_SIZE)
                    assert(value==0xabcde);
                else {
                    assert(value==(value&255u)*0x010101u);
                    white+=value==0xffffff;
                }
            }
        }
        assert(white>10 && white<60);
    }
    boot_activity_at(940);
    assert(activity.frames==48);
    boot_activity_at(1940);
    assert(activity.frames==49 && activity.max_gap_ms[0]==1000);
    boot_activity_release(1960);
    boot_activity_at(1980);
    assert(activity.max_gap_ms[1]==20);
    activity_draw(true);
    for (unsigned row=y; row<y+BOOT_SPINNER_SIZE; ++row)
        for (unsigned col=x; col<x+BOOT_SPINNER_SIZE; ++col) assert(!pixels[row*500+col]);
    timer_clockevent_snapshot_t e={.active=1,.period_us=1000,.total_ticks=2354};
    assert(!splash_clockevent_cadence_degraded(21130,17815,&e));
    assert(splash_clockevent_cadence_degraded(21130,0,&e));
    assert(splash_clockevent_cadence_degraded(27815,17815,&e));
    e.total_ticks=2500;
    assert(!splash_clockevent_cadence_degraded(27815,17815,&e));
    e.period_us=500;
    assert(splash_clockevent_cadence_degraded(27815,17815,&e));
    puts("PASS 48 phases, exact tile, erase, rate, delayed release and guards");
    return 0;
}
