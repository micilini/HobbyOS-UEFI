/* Actual UART, shell dispatcher and finite receiver. Hardware and scheduler
 * identity are seams; this is transport coverage, not workload qualification. */
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <setjmp.h>
static uint8_t host_inb(uint16_t port);
static void host_outb(uint16_t port, uint8_t value);
#include SERIAL_ACTUAL_SOURCE
#ifndef SHELL_ACTUAL_SOURCE
#define SHELL_ACTUAL_SOURCE "../kernel/src/shell/shell.c"
#endif
#include SHELL_ACTUAL_SOURCE
#include WORKLOAD_ACTUAL_SOURCE

volatile int g_panic_in_progress;
uint32_t g_cpu_count = 24;
static bool enabled = true, in_handler;
static unsigned scenario, calls, sleeps, handle_calls, rbr_reads;
static char wire[8 * 1024 * 1024], incoming[4096];
static size_t written, read_at, read_end;
static uint8_t registers[65536], uart_error;
static unsigned local_calls, local_keys, queued_keys;
static jmp_buf local_done;
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
static bool restart_tx_empty = true;
#endif

static uint8_t host_inb(uint16_t port)
{
    if (port == 0x2fd) {
        unsigned status = 32u | (read_at < read_end) | uart_error;
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
        if (restart_tx_empty) status |= 64u;
#endif
        uart_error = 0; /* Real LSR error bits may clear on read. */
        return (uint8_t)status;
    }
    if (port == 0x2f8) {
        assert(!in_handler && read_at < read_end);
        ++rbr_reads;
        return (uint8_t)incoming[read_at++];
    }
    return registers[port];
}
static void host_outb(uint16_t port, uint8_t value)
{
    registers[port] = value;
    if (port == 0x2f8) {
        assert(written + 1 < sizeof(wire));
        wire[written++] = (char)value;
        wire[written] = 0;
    }
}
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(enabled && (lock == &g_serial_lock || lock == &g_shell_lock));
    enabled = false;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(!enabled && (lock == &g_serial_lock || lock == &g_shell_lock) && flags == 512);
    enabled = true;
}
bool scheduler_current_context_can_block(void) { return enabled; }
bool scheduler_current_task_handle(task_handle_t *out)
{
    ++handle_calls;
    *out = (task_handle_t){.id = 41, .lifecycle_generation = 7};
    if (scenario == 5 && handle_calls == 2) ++out->id;
    if (scenario == 8 && handle_calls == 3) ++out->lifecycle_generation;
    return true;
}
bool runtime_ready_is_test_ready(void) { return true; }
uint64_t clock_monotonic_ns(void) { return 0x1234; }
void timer_sleep(uint64_t ms)
{
    assert(enabled && !in_handler && ms == 1 && ++sleeps < 2000);
    if (read_at == read_end
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
        && !workload.finished
#endif
       ) g_panic_in_progress = 1; /* Hosted loop terminator. */
}
void sem_init(semaphore_t *s, int n) { s->count = n; }
bool sem_signal(semaphore_t *s) { ++s->count; return true; }
void sem_wait(semaphore_t *s)
{
    assert(s->count == 1); --s->count;
    /* Real boot starts the shell task before graphics and shell_init. */
    if (scenario == 12) shell_init();
}
int kvsnprintf(char *s, size_t n, const char *f, va_list a) { return vsnprintf(s, n, f, a); }
int ksnprintf(char *s, size_t n, const char *f, ...)
{ va_list a; va_start(a, f); int out = vsnprintf(s, n, f, a); va_end(a); return out; }
void console_set_color(uint32_t f, uint32_t b) { (void)f; (void)b; }
void console_write(const char *s) { (void)s; }
void console_put_char(char c) { (void)c; }
void console_draw_cursor(char c) { (void)c; }
void console_redraw_char(char c) { (void)c; }
void console_status_set(const char *s) { (void)s; }
void console_status_clear(void) {}
void console_begin_batch(void) {}
void console_end_batch(void) {}
void console_backspace(void) {}
void console_move_left(void) {}
void console_move_right(void) {}
void console_get_cursor(uint32_t *x, uint32_t *y) { *x = *y = 0; }
void console_set_cursor(uint32_t x, uint32_t y) { (void)x; (void)y; }
uint32_t console_get_max_cols(void) { return 100; }
void lock_validator_initialize(spinlock_t *lock, lock_class_t cls)
{ assert(lock == &g_shell_lock && cls == LOCK_CLASS_SHELL && enabled); }
bool input_router_diagnostics_snapshot(input_router_diagnostics_t *out)
{
    assert(scenario == 12 && enabled && !g_shell_active && calls == 3);
    *out = (input_router_diagnostics_t){.default_queue = {.count = queued_keys}};
    return true;
}
bool input_router_default_try_pop(input_event_t *out)
{
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
    if (scenario == 12 && g_shell_active) {
        *out = input_router_default_wait();
        return true;
    }
#endif
    assert(scenario == 12 && enabled && !g_shell_active && queued_keys);
    --queued_keys;
    *out = input_event_char('x');
    return true;
}
input_event_t input_router_default_wait(void)
{
    static const char keys[] = "mem\n";
    assert(scenario == 12 && enabled && g_shell_active && g_cursor_visible &&
           !queued_keys && !g_panic_in_progress && calls == 3);
    if (local_keys == sizeof(keys) - 1) {
        assert(local_calls == 1 && g_len == 0 && g_pos == 0);
        longjmp(local_done, 1);
    }
    return input_event_char(keys[local_keys++]);
}
static int local_handler(int argc, char **argv)
{
    assert(argc == 1 && !strcmp(argv[0], "mem") && calls == 3 && enabled);
    ++local_calls;
    return 0;
}

static int handler(int argc, char **argv)
{
    static const char *const names[] = {"wake-churn", "cpu-batch", "mixed-priority"};
    assert(argc == 2 && !strcmp(argv[0], "concurrency") && calls < 3);
    assert(!strcmp(argv[1], names[calls]) && enabled);
    assert(scenario != 5);
    in_handler = true;
    size_t pending = read_at;
    unsigned polls = rbr_reads, waits = sleeps;
    if (scenario == 6) uart_error = 2;
    serial_write_all("\n[HOST_WORKLOAD] begin\n");
    /* Exceed the ordinary H2 text buffer without buffering in the receiver. */
    static char chunk[1025];
    memset(chunk, 'x', sizeof(chunk) - 1);
    chunk[1024] = 0;
    unsigned chunks = scenario == 0 && calls == 0 ? 1100 : 1;
    for (unsigned i = 0; i < chunks; ++i) serial_write_all(chunk);
    serial_write_all("\n[HOST_WORKLOAD] end\n");
    assert(read_at == pending && polls == rbr_reads && waits == sleeps);
    ++calls;
    in_handler = false;
    return scenario == 7 ? 7 : 0;
}
const ShellCommand *shell_registry_find(const char *name)
{
    static const ShellCommand command = {.name = "concurrency", .handler = handler};
    static const ShellCommand local = {.name = "mem", .handler = local_handler};
    return !strcmp(name, "concurrency") ? &command :
           !strcmp(name, "mem") ? &local : NULL;
}
static void enqueue(const char *line)
{
    size_t size = strlen(line);
    assert(size + read_end < sizeof(incoming));
    memcpy(incoming + read_end, line, size);
    read_end += size;
}
static void request(uint64_t session, unsigned seq, unsigned nonce, bool corrupt)
{
    char line[96];
    int n = snprintf(line, sizeof(line), "@W1 %032x %016llx %u", nonce, U64(session), seq);
    assert(n == 55);
    snprintf(line + n, sizeof(line) - (size_t)n, " %08x\r\n",
             tasktest_transport_crc32(line, (unsigned)n));
    if (corrupt) line[56] = line[56] == '0' ? '1' : '0';
    enqueue(line);
}
int main(int argc, char **argv)
{
    scenario = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 0;
    if (scenario == 10) {
        shell_init();
        assert(g_shell_initialized && !g_shell_active && !g_cursor_visible);
        puts("WORKLOAD_UI_RESERVED_WITHOUT_PROMPT PASS");
        return 0;
    }
    g_serial_inited = 1;
    g_serial_count = 2;
    g_serial_ports[0] = 0x3f8;
    g_serial_dead[0] = 1; /* Digest must still count once when fanout port 0 is dead. */
    g_serial_ports[1] = 0x2f8;
    uint64_t session = clock_monotonic_ns() ^ HOBBYOS_WORKLOAD_BUILD;
    request(0, 0, 1, false);
    if (scenario == 1) request(session, 1, 2, true);
    else if (scenario == 2) request(session, 2, 2, false);
    else if (scenario == 3) request(session + 1, 1, 2, false);
    else if (scenario == 4) enqueue("reboot\r\n");
    request(session, 1, 3, false);
    if (scenario == 9) request(session, 1, 4, false);
    if (scenario == 13) request(session, 0, 4, false);
    request(session, 2, 5, false);
    request(session, 3, 6, false);
    request(session, 0, 7, false);
    serial_workload_control_init();
    serial_workload_control_release();
    if (scenario == 12) {
        queued_keys = 4;
        if (!setjmp(local_done)) shell_thread_entry(NULL);
        assert(local_calls == 1 && !queued_keys && local_keys == 4);
    } else serial_workload_control_run();
    unsigned expected = scenario == 5 ? 0 : scenario >= 6 && scenario <= 8 ? 1 : 3;
    assert(calls == expected && workload.completed == expected);
    assert(g_shell_dispatch_count == calls + local_calls);
    if (scenario >= 11) assert(!g_panic_in_progress);
    if (calls) {
        char expected_ack[96];
        int n = snprintf(expected_ack, sizeof(expected_ack), "@W1 A %016llx %032x ", U64(session), 3u);
        const char *first_ack = strstr(wire, "@W1 A ");
        /* Counts alone cannot distinguish admitting a damaged request from
         * rejecting its legitimate successor. Bind the actual first dispatch. */
        assert(first_ack && !strncmp(first_ack, expected_ack, (size_t)n));
    }
    if (scenario == 5 || scenario == 7 || scenario == 8) assert(workload.stopped);
    if (scenario == 1 || scenario == 2 || scenario == 3 || scenario == 4 || scenario == 9)
        assert(workload.refused == 1);
    if (scenario == 6) assert(strstr(wire, "[WORKLOAD_RX] FAIL UART") && workload_errors);
    else assert((read_at == read_end ||
                (calls == 3 && read_at + 1 == read_end && incoming[read_at] == '\n')) &&
                strstr(wire, "@W1 S "));
    assert(fwrite(wire, 1, written, stdout) == written);
    return 0;
}
