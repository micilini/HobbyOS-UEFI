/* Real shell, console, modal event handling and task navigation. The host
 * provides a glyph sink, a deterministic modal source and inert commands. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/graphics/graphics.h"
#ifndef SHELL_SOURCE
#define SHELL_SOURCE "../kernel/src/shell/shell.c"
#endif
#ifndef TASKMAN_SOURCE
#define TASKMAN_SOURCE "../kernel/src/shell/commands/cmd_taskman.c"
#endif
#include SHELL_SOURCE
#include TASKMAN_SOURCE
#undef console_get_max_cols
#undef console_get_max_rows

_Static_assert(sizeof(input_event_t) == 16, "test the full routed event");
enum { COLS = 40, ROWS = 10, FIRST_ID = 400, TOTAL = 257 };
static Framebuffer fb = {.Width = COLS * 8 + 2 * CONSOLE_PAD_X,
                         .Height = ROWS + 2 * CONSOLE_PAD_Y};
static uint32_t pixels[ROWS][COLS * 8];
static uint8_t glyph[256];
static Psf1_Header header = {.magic = {0x36,0x04}, .charsize = 1};
static Psf1_Font font = {.psf_header = &header, .glyph_buffer = glyph};
static uint64_t origin;
static unsigned commands, pressed, repeats, lines, frames, source;
volatile int g_panic_in_progress;

bool graphics_bind_framebuffer(Framebuffer *f, void *back) { return f == &fb && !back; }
bool graphics_framebuffer_is_bound(void) { return true; }
Framebuffer *graphics_framebuffer(void) { return &fb; }
void swap_buffers(void) {}
void put_pixel(uint32_t x, uint32_t y, uint32_t color)
{
    assert(x >= CONSOLE_PAD_X && x < COLS * 8 + CONSOLE_PAD_X);
    assert(y >= CONSOLE_PAD_Y && y < ROWS + CONSOLE_PAD_Y);
    pixels[y-CONSOLE_PAD_Y][x-CONSOLE_PAD_X] = color;
}

void spinlock_init(spinlock_t *lock) { lock->word = 0; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(!lock->word);
    lock->word = SPINLOCK_HELD;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(lock->word == SPINLOCK_HELD && flags == 512);
    lock->word = 0;
}

static int handler(int argc, char **argv)
{
    assert(argc == 1 && argv[0] && !g_shell_active && !g_shell_lock.word);
    char prior[sizeof(g_buffer)];
    memcpy(prior, g_buffer, sizeof(prior));
    int pos = g_pos;
    shell_receive_special(KEY_SPECIAL_HOME);
    shell_receive_special(KEY_SPECIAL_PAGE_UP);
    assert(g_pos == pos && !memcmp(prior, g_buffer, sizeof(prior)));
    ++commands;
    return 0;
}

const ShellCommand *shell_registry_find(const char *name)
{
    static const ShellCommand command = {.name = "fixture", .handler = handler};
    assert(name && *name);
    return &command;
}

static input_event_t key(unsigned keycode, bool repeated)
{
    input_event_t e = input_event_special(keycode);
    e.source = source;
    e.controller = source == INPUT_SOURCE_USB ? 3 : 0;
    e.slot = source == INPUT_SOURCE_USB ? 63 : 0;
    e.generation = source == INPUT_SOURCE_USB ? UINT64_C(0x100000002) : 1;
    e.repeated = repeated;
    ++pressed;
    repeats += repeated;
    return e;
}

static void navigate(unsigned keycode, bool repeated)
{
    assert(shell_consume_routed_event(key(keycode, repeated), true));
}

static void type(const char *text)
{
    while (*text)
        assert(shell_consume_routed_event(input_event_char(*text++), true));
}

static void remember_origin(void)
{
    uint32_t x, y;
    console_get_cursor(&x, &y);
    assert(x == strlen(PROMPT) && y == ROWS - 1);
    origin = (console_scroll_count() + y) * COLS + x;
}

static void start(void)
{
    for (unsigned i = 0; i < sizeof(glyph); ++i) glyph[i] = i;
    BootInfo boot = {.framebuffer = &fb, .font = &font};
    console_init(&boot);
    assert(console_get_max_cols() == COLS && console_get_max_rows() == ROWS);
    console_set_cursor(0, ROWS-1);
    shell_init();
    remember_origin();
}

static void enter(const char *text)
{
    unsigned before = commands;
    type(text);
    type("\n");
    assert(commands == before + (text[0] != 0));
    remember_origin();
}

/* Read the pixels emitted by console.c. A one-byte PSF glyph spells its
 * ASCII code in binary. The cursor swaps its background and foreground. */
static void check_line(const char *text, int pos, int nav)
{
    assert(g_len == (int)strlen(text) && !strcmp(g_buffer, text));
    assert(g_pos == pos && g_hist_nav == nav);
    assert(g_cursor_visible && g_shell_active);
    uint32_t x, y;
    console_get_cursor(&x, &y);
    uint64_t start_cell = origin - console_scroll_count() * COLS;
    assert(start_cell + pos == (uint64_t)y * COLS + x);
    for (int i = 0; i <= g_len; ++i) {
        if (i == g_len && i != pos) break;
        unsigned cell = (unsigned)start_cell + i;
        assert(cell < ROWS * COLS);
        uint8_t code = 0;
        for (unsigned bit = 0; bit < 8; ++bit) {
            uint32_t color = pixels[cell / COLS][(cell % COLS) * 8 + bit];
            uint32_t ink = i == pos ? CONSOLE_COLOR_BLACK : CONSOLE_COLOR_WHITE;
            assert(color == ink || color == (i == pos ? CONSOLE_COLOR_WHITE : CONSOLE_COLOR_HOBBYOS_BLUE));
            code = (code << 1) | (color == ink);
        }
        assert(code == (i == g_len ? ' ' : text[i]));
    }
    ++lines;
}

static void editing(void)
{
    start();
    navigate(KEY_SPECIAL_PAGE_DOWN, false);
    navigate(KEY_SPECIAL_PAGE_UP, true);
    check_line("", 0, -1);
    type("bc");
    navigate(KEY_SPECIAL_HOME, false);
    check_line("bc", 0, -1);
    navigate(KEY_SPECIAL_HOME, true);
    type("a");
    check_line("abc", 1, -1);
    navigate(KEY_SPECIAL_END, false);
    check_line("abc", 3, -1);
    navigate(KEY_SPECIAL_END, true);
    type("d");
    navigate(KEY_SPECIAL_LEFT, false);
    navigate(KEY_SPECIAL_LEFT, true);
    type("\b");
    check_line("acd", 1, -1);
    navigate(KEY_SPECIAL_RIGHT, false);
    check_line("acd", 2, -1);
    assert(!commands);
}

static void history(void)
{
    start();
    enter("");
    for (int i = 0; i < 41; ++i) {
        char line[12];
        snprintf(line, sizeof(line), "cmd%02d", i);
        enter(line);
    }
    int head = g_hist_head;
    enter("cmd40");
    assert(g_hist_count == 32 && g_hist_head == head && commands == 42);
    type("draft");
    navigate(KEY_SPECIAL_LEFT, false);
    navigate(KEY_SPECIAL_LEFT, true);
    check_line("draft", 3, -1);
    const char *pages[] = {"cmd33", "cmd25", "cmd17", "cmd09"};
    for (unsigned i = 0; i < 4; ++i) {
        navigate(KEY_SPECIAL_PAGE_UP, i != 0);
        check_line(pages[i], 5, 7 + i * 8);
    }
    navigate(KEY_SPECIAL_PAGE_UP, true);
    check_line("cmd09", 5, 31);
    navigate(KEY_SPECIAL_HOME, false);
    check_line("cmd09", 0, 31);
    for (int i = 2; i >= 0; --i) {
        navigate(KEY_SPECIAL_PAGE_DOWN, i != 2);
        check_line(pages[i], 5, 7 + i * 8);
    }
    navigate(KEY_SPECIAL_PAGE_DOWN, true);
    check_line("draft", 3, -1);
    navigate(KEY_SPECIAL_PAGE_DOWN, true);
    check_line("draft", 3, -1);
    navigate(KEY_SPECIAL_UP, false);
    check_line("cmd40", 5, 0);
    navigate(KEY_SPECIAL_PAGE_UP, false);
    check_line("cmd32", 5, 8);
    navigate(KEY_SPECIAL_PAGE_DOWN, false);
    check_line("cmd40", 5, 0);
    navigate(KEY_SPECIAL_DOWN, false);
    check_line("draft", 3, -1);
    navigate(KEY_SPECIAL_UP, false);
    navigate(KEY_SPECIAL_HOME, false);
    type("q");
    check_line("qcmd40", 1, -1);
    navigate(KEY_SPECIAL_PAGE_UP, false);
    navigate(KEY_SPECIAL_PAGE_DOWN, false);
    check_line("qcmd40", 1, -1);
    assert(commands == 42);
}

static void wrapped(void)
{
    start();
    char long_line[SHELL_CMD_BUFFER_SIZE];
    for (unsigned i = 0; i < sizeof(long_line)-1; ++i) long_line[i] = 'a' + i % 26;
    long_line[sizeof(long_line)-1] = 0;
    enter(long_line);
    enter("short");
    type("draft");
    navigate(KEY_SPECIAL_LEFT, false);
    navigate(KEY_SPECIAL_PAGE_UP, false);
    check_line(long_line, 255, 1);
    uint64_t scrolls = console_scroll_count();
    navigate(KEY_SPECIAL_HOME, false);
    check_line(long_line, 0, 1);
    navigate(KEY_SPECIAL_END, false);
    check_line(long_line, 255, 1);
    navigate(KEY_SPECIAL_DOWN, false);
    check_line("short", 5, 0);
    navigate(KEY_SPECIAL_PAGE_DOWN, false);
    check_line("draft", 4, -1);
    navigate(KEY_SPECIAL_PAGE_UP, false);
    navigate(KEY_SPECIAL_END, false);
    type("x");
    check_line(long_line, 255, -1);
    navigate(KEY_SPECIAL_HOME, false);
    type("\b");
    check_line(long_line, 0, -1);
    assert(console_scroll_count() == scrolls && commands == 2);
}

static void shell_modes(void)
{
    start();
    enter("one");
    type("draft");
    navigate(KEY_SPECIAL_UP, false);
    shell_pause_input_for_modal_ui();
    const uint8_t keys[] = {KEY_SPECIAL_HOME, KEY_SPECIAL_END, KEY_SPECIAL_PAGE_UP, KEY_SPECIAL_PAGE_DOWN};
    for (unsigned i = 0; i < sizeof(keys); ++i) {
        assert(!shell_consume_routed_event(key(keys[i], true), true));
        shell_receive_special(keys[i]);
        assert(g_hist_nav == 0 && g_pos == 3 && !strcmp(g_buffer, "one"));
    }
    assert(shell_modal_pause_drop_count() == 4);
    shell_resume_input_from_modal_ui();
    assert(shell_consume_routed_event(key(KEY_SPECIAL_HOME, false), false));
    assert(shell_consume_routed_event((input_event_t){.type=255, .value=KEY_SPECIAL_PAGE_DOWN}, true));
    assert(shell_consume_routed_event(input_event_char((char)KEY_SPECIAL_PAGE_DOWN), true));
    navigate(0, true);
    navigate(255, false);
    check_line("one", 3, 0);
    navigate(KEY_SPECIAL_PAGE_DOWN, false);
    check_line("draft", 5, -1);
}

static const modal_session_token_t token = {31, 9, 7, 1};
static input_event_t queue[16];
static unsigned queued, consumed;
static bool modal_open;
static task_snapshot_t tasks[TOTAL];
static taskman_ui_context_t taskman;

modal_input_result_t modal_session_try_pop(modal_session_token_t t, input_event_t *out)
{
    if (memcmp(&token, &t, sizeof(t))) return MODAL_INPUT_INVALID_TOKEN;
    if (!modal_open) return MODAL_INPUT_SESSION_CLOSED;
    if (consumed == queued) return MODAL_INPUT_EMPTY;
    *out = queue[consumed++];
    return MODAL_INPUT_OK;
}

static void schedule_event(input_event_t e)
{
    if (consumed == queued) queued = consumed = 0;
    assert(queued < sizeof(queue)/sizeof(*queue));
    queue[queued++] = e;
}

static void reconcile(unsigned index)
{
    taskman_navigation_t *v = &taskman.nav;
    unsigned n = taskman.model.count, rows = taskman.layout.visible_task_rows;
    assert(n && rows);
    taskman_navigation_reconcile(v, tasks, n, rows);
    assert(v->selected_index == index && v->selected_id == tasks[index].id);
    assert(v->page_count == 1 + (n - 1) / rows && v->page_index == index / rows);
    assert(v->first_visible == (index / rows) * rows);
    unsigned end = v->first_visible + rows;
    assert(v->last_visible == (end > n ? n : end) - 1);
    ++frames;
}

static void taskman_open(unsigned width, unsigned rows)
{
    memset(&taskman, 0, sizeof(taskman));
    for (unsigned i = 0; i < TOTAL; ++i) tasks[i].id = FIRST_ID + i;
    assert(taskman_layout_compute(width, rows + 10, 0, 0, &taskman.layout));
    assert(taskman.layout.visible_task_rows == rows);
    taskman.model.count = TOTAL;
    taskman.model.tasks = tasks;
    modal_open = true;
    reconcile(0);
}

static void task_key(unsigned code, bool repeated, unsigned index)
{
    taskman_navigation_t before = taskman.nav;
    unsigned rows = taskman.layout.visible_task_rows;
    schedule_event(key(code, repeated));
    taskman_input_action_t action = process_input(&taskman, token);
    bool page = before.page_index != index / rows;
    assert(action == (page ? TASKMAN_ACTION_PAGE : TASKMAN_ACTION_SELECTION));
    assert(taskman.nav.page_changes == before.page_changes + page);
    assert(taskman.nav.selection_changes == before.selection_changes + (before.selected_index != index));
    if (before.selected_index == index)
        assert(taskman.nav.selected_id == before.selected_id);
    reconcile(index);
}

static void taskman_pages(void)
{
    unsigned widths[] = {90, 160, 120};
    unsigned rows[] = {20, 1, 17};
    for (unsigned i = 0; i < 3; ++i) {
        unsigned r = rows[i];
        taskman_open(widths[i], r);
        assert(taskman.layout.mode == (i ? TASKMAN_LAYOUT_WIDE : TASKMAN_LAYOUT_COMPACT));
        task_key(KEY_SPECIAL_PAGE_DOWN, false, r);
        task_key(KEY_SPECIAL_PAGE_DOWN, true, 2*r);
        task_key(KEY_SPECIAL_DOWN, false, 2*r + 1);
        task_key(KEY_SPECIAL_PAGE_UP, false, r + 1);
        task_key(KEY_SPECIAL_PAGE_UP, true, 1);
        task_key(KEY_SPECIAL_HOME, false, 0);
        task_key(KEY_SPECIAL_HOME, true, 0);
        task_key(KEY_SPECIAL_PAGE_UP, true, 0);
        task_key(KEY_SPECIAL_END, false, 256);
        task_key(KEY_SPECIAL_END, true, 256);
        task_key(KEY_SPECIAL_PAGE_DOWN, true, 256);
        task_key(KEY_SPECIAL_PAGE_UP, false, 256 - r);
        task_key(KEY_SPECIAL_UP, true, 255 - r);
        task_key(KEY_SPECIAL_PAGE_DOWN, false, 255);
        task_key(KEY_SPECIAL_PAGE_DOWN, true, 256);
        taskman.model.count = 2;
        reconcile(1);
        assert(taskman.nav.clamps);
        taskman.model.count = 1;
        reconcile(0);
        task_key(KEY_SPECIAL_END, true, 0);
        assert(taskman.inputs == 16 && !taskman.ignored);
    }
}

static void taskman_modes(void)
{
    taskman_open(90, 3);
    schedule_event(key(KEY_SPECIAL_END, false));
    modal_open = false;
    assert(process_input(&taskman, token) == TASKMAN_ACTION_NONE && !consumed);
    modal_open = true;
    assert(process_input(&taskman, MODAL_SESSION_TOKEN_INVALID) == TASKMAN_ACTION_NONE && !consumed);
    assert(process_input(&taskman, token) == TASKMAN_ACTION_PAGE && consumed == 1);
    reconcile(256);
    taskman_navigation_t before = taskman.nav;
    schedule_event(input_event_char('q'));
    schedule_event(input_event_char('\n'));
    schedule_event(input_event_char((char)KEY_SPECIAL_HOME));
    schedule_event(key(KEY_SPECIAL_LEFT, true));
    schedule_event(key(27, false));
    schedule_event((input_event_t){.type=99, .value=KEY_SPECIAL_HOME});
    assert(process_input(&taskman, token) == TASKMAN_ACTION_NONE && taskman.ignored == 6);
    assert(!memcmp(&before, &taskman.nav, sizeof(before)));
    /* Simulate a resize after a successful frame. Data is still present
     * but there are no task rows that could display the requested move. */
    assert(taskman_layout_compute(60, 20, 0, 0, &taskman.layout));
    assert(taskman.layout.mode == TASKMAN_LAYOUT_TOO_NARROW);
    schedule_event(key(KEY_SPECIAL_HOME, true));
    schedule_event(key(KEY_SPECIAL_PAGE_UP, true));
    assert(process_input(&taskman, token) == TASKMAN_ACTION_NONE && taskman.ignored == 8);
    assert(taskman_layout_compute(90, 6, 0, 0, &taskman.layout));
    assert(taskman.layout.mode == TASKMAN_LAYOUT_TOO_SHORT);
    schedule_event(key(KEY_SPECIAL_PAGE_DOWN, true));
    schedule_event(key(KEY_SPECIAL_END, true));
    assert(process_input(&taskman, token) == TASKMAN_ACTION_NONE && taskman.ignored == 10);
    assert(!memcmp(&before, &taskman.nav, sizeof(before)));
    schedule_event(input_event_char(27));
    schedule_event(key(KEY_SPECIAL_HOME, false));
    assert(process_input(&taskman, token) == TASKMAN_ACTION_EXIT && consumed + 1 == queued);
    assert(!memcmp(&before, &taskman.nav, sizeof(before)));
    assert(taskman_navigation_input(NULL, key(KEY_SPECIAL_HOME, false), 3, 2) == TASKMAN_ACTION_NONE);
    assert(taskman_navigation_input(&taskman.nav, key(KEY_SPECIAL_HOME, false), 0, 2) == TASKMAN_ACTION_NONE);
}

int main(int argc, char **argv)
{
    assert(argc == 3);
    source = !strcmp(argv[2], "usb") ? INPUT_SOURCE_USB : INPUT_SOURCE_PS2;
    if (!strcmp(argv[1], "edit")) editing();
    else if (!strcmp(argv[1], "history")) history();
    else if (!strcmp(argv[1], "wrap")) wrapped();
    else if (!strcmp(argv[1], "modes")) shell_modes();
    else if (!strcmp(argv[1], "taskman-pages")) taskman_pages();
    else if (!strcmp(argv[1], "taskman-modes")) taskman_modes();
    else assert(0);
    assert(!g_shell_lock.word);
    printf("NAV case=%s source=%s keys=%u repeats=%u lines=%u frames=%u commands=%u PASS\n",
           argv[1], argv[2], pressed, repeats, lines, frames, commands);
    return 0;
}
