/* Actual UART/diagnostic queue; port I/O, task identity and clock are host seams.
 * Real threads exercise publication and a directed wrap during the live drain. */
#define _GNU_SOURCE
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t host_inb(uint16_t port);
static void host_outb(uint16_t port, uint8_t value);
#include SERIAL_ACTUAL_SOURCE

volatile int g_panic_in_progress;
static _Thread_local bool host_irq = true, writer;
static _Thread_local task_handle_t current = {42, 7};
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static uint64_t now, clock_step;
static unsigned char transcript[5 * 1024 * 1024];
static size_t written, panic_at;
static bool blocked_port, wrap;
static atomic_uint release_writer, writer_done;
static pthread_barrier_t together;

bool irq_is_enabled(void) { return host_irq; }
bool scheduler_current_context_can_block(void) { return host_irq; }
bool scheduler_current_task_handle(task_handle_t *out) { *out = current; return true; }
uint64_t clock_monotonic_ns(void)
{ assert(host_irq); return __atomic_fetch_add(&now, clock_step, __ATOMIC_RELAXED); }
void timer_sleep(uint64_t ms) { assert(host_irq); now += ms * 1000000; }
void serial_console_capture(const char *text, unsigned length, bool log)
{ (void)text; (void)length; (void)log; }
int ksnprintf(char *out, size_t size, const char *fmt, ...)
{ va_list a; va_start(a, fmt); int n = vsnprintf(out, size, fmt, a); va_end(a); return n; }

irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(lock == &g_serial_lock && host_irq);
    assert(!pthread_mutex_lock(&mutex)); host_irq = false; return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(lock == &g_serial_lock && !host_irq && flags == 512);
    bool inject = wrap && !writer && diagnostic_tx.closing &&
        diagnostic_tx.exported >= DIAGNOSTIC_TX_BATCH && !atomic_load(&release_writer);
    host_irq = true; assert(!pthread_mutex_unlock(&mutex));
    if (inject) {
        atomic_store(&release_writer, 1);
        while (!atomic_load(&writer_done)) sched_yield();
    }
}
static uint8_t host_inb(uint16_t port)
{
    assert(!host_irq || g_panic_in_progress);
    assert(port == 0x2fd);
    return blocked_port ? 0 : UART_LSR_THRE;
}
static void host_outb(uint16_t port, uint8_t value)
{
    assert(port == 0x2f8 && (!host_irq || g_panic_in_progress));
    assert(written < sizeof(transcript)); transcript[written++] = value;
    if (panic_at && written == panic_at) g_panic_in_progress = 1;
}
static void *producer(void *arg)
{
    writer = true;
    unsigned p = (unsigned)(uintptr_t)arg;
    int r = pthread_barrier_wait(&together); assert(!r || r == PTHREAD_BARRIER_SERIAL_THREAD);
    for (unsigned i = 0; i < 100; ++i) {
        char text[48]; snprintf(text, sizeof(text), "p=%u row=%u\n", p, i);
        serial_write_all(text); memset(text, '!', sizeof(text));
    }
    return NULL;
}
static void *wrapped_producer(void *arg)
{
    (void)arg; writer = true;
    while (!atomic_load(&release_writer)) sched_yield();
    char text[DIAGNOSTIC_TX_BATCH + 1]; memset(text, 'B', sizeof(text)-1); text[sizeof(text)-1] = 0;
    serial_write_all(text); atomic_store(&writer_done, 1); return NULL;
}
static void fill(void)
{
    char text[1025]; memset(text, 'A', 1024); text[1024] = 0;
    assert(DIAGNOSTIC_TX_CAPACITY % 1024 == 0);
    for (unsigned i = 0; i < DIAGNOSTIC_TX_CAPACITY/1024; ++i) serial_write_all(text);
}

int main(int argc, char **argv)
{
    assert(argc == 2); const char *mode = argv[1];
    g_serial_inited = 1; g_serial_count = 1; g_serial_ports[0] = 0x2f8;
    selected_base = 0x2f8; selected_index = 0;
    g_panic_serial_poll_budget = PANIC_UART_TOTAL_POLL_BUDGET;
    uint64_t session = 0;
    assert(serial_test_defer_begin(&session) && session == 1);
    size_t begin = written;
    assert(begin && diagnostic_tx.active && !diagnostic_tx.length);
    if (!strcmp(mode, "basic")) {
        serial_write_all("alpha\n"); serial_putc_all('Z'); serial_write_hex64_all(0x12);
        assert(written == begin);
        assert(serial_test_defer_end(session));
        const char expected[] = "alpha\r\nZ0000000000000012";
        assert(!memcmp(transcript+begin, expected, sizeof(expected)-1));
        assert(diagnostic_tx.bytes == sizeof(expected)-1 && diagnostic_tx.exported == diagnostic_tx.bytes);
        assert(!serial_test_defer_end(session));
        assert(serial_test_defer_begin(&session) && session == 2);
        serial_write_all("again\n"); assert(serial_test_defer_end(session));
    } else if (!strcmp(mode, "owner")) {
        uint64_t unchanged = 17;
        assert(!serial_test_defer_begin(&unchanged) && unchanged == 17);
        serial_write_all("owner\n");
        assert(!serial_test_defer_end(session+1));
        ++current.id; assert(!serial_test_defer_end(session)); --current.id;
        ++current.lifecycle_generation; assert(!serial_test_defer_end(session)); --current.lifecycle_generation;
        host_irq = false; assert(!serial_test_defer_end(session)); host_irq = true;
        assert(serial_test_defer_end(session));
    } else if (!strcmp(mode, "parallel")) {
        pthread_t threads[8]; assert(!pthread_barrier_init(&together, NULL, 8));
        for (uintptr_t i = 0; i < 8; ++i) assert(!pthread_create(&threads[i], NULL, producer, (void *)i));
        for (unsigned i = 0; i < 8; ++i) assert(!pthread_join(threads[i], NULL));
        assert(!pthread_barrier_destroy(&together) && written == begin);
        assert(serial_test_defer_end(session));
        bool seen[8][100] = {{0}}; unsigned count = 0;
        char *at = (char *)transcript+begin, *end = at + diagnostic_tx.bytes;
        while (at < end) {
            unsigned p, n; int bytes = 0;
            char *lf = memchr(at, '\n', (size_t)(end-at));
            assert(sscanf(at, "p=%u row=%u%n", &p, &n, &bytes) == 2 && bytes && p < 8 && n < 100);
            assert(lf == at+bytes+1 && at[bytes] == '\r');
            assert(!seen[p][n]); seen[p][n] = true; ++count; at = lf+1;
        }
        assert(count == 800 && at == end);
    } else if (!strcmp(mode, "wrap")) {
        fill(); wrap = true; pthread_t thread;
        assert(!pthread_create(&thread, NULL, wrapped_producer, NULL));
        assert(serial_test_defer_end(session)); assert(!pthread_join(thread, NULL));
        assert(diagnostic_tx.bytes == DIAGNOSTIC_TX_CAPACITY + DIAGNOSTIC_TX_BATCH);
        for (unsigned i = 0; i < diagnostic_tx.bytes; ++i)
            assert(transcript[begin+i] == (i < DIAGNOSTIC_TX_CAPACITY ? 'A' : 'B'));
    } else if (!strcmp(mode, "overflow")) {
        fill(); serial_putc_all('X');
        assert(!serial_test_defer_end(session) && diagnostic_tx.failed && !diagnostic_tx.length);
        assert(diagnostic_tx.bytes == DIAGNOSTIC_TX_CAPACITY && diagnostic_tx.exported == diagnostic_tx.bytes);
    } else if (!strcmp(mode, "timeout")) {
        serial_write_all("abc"); clock_step = DIAGNOSTIC_TX_EXPORT_NS;
        assert(!serial_test_defer_end(session) && diagnostic_tx.failed && diagnostic_tx.length == 3);
        assert(!diagnostic_tx.exported && !serial_test_defer_begin(&session));
    } else if (!strcmp(mode, "port")) {
        serial_write_all("abcde"); blocked_port = true;
        assert(!serial_test_defer_end(session) && diagnostic_tx.failed && g_serial_dead[0]);
    } else if (!strcmp(mode, "panic")) {
        serial_write_all("queued"); g_panic_in_progress = 1;
        serial_write_all("PANIC\n");
        assert(written == begin+7 && !memcmp(transcript+begin, "PANIC\r\n", 7));
        assert(!serial_test_defer_end(session) && diagnostic_tx.length == 6 && !diagnostic_tx.exported);
    } else if (!strcmp(mode, "panic-drain")) {
        serial_write_all("abc"); panic_at = begin+1;
        assert(!serial_test_defer_end(session) && diagnostic_tx.failed && written == begin+1);
    } else if (!strcmp(mode, "framed")) {
        serial_write_all("abc");
        assert(serial_console_transmit("X", 1) == SERIAL_TX_OK);
        assert(!serial_test_defer_end(session) && diagnostic_tx.failed);
    } else assert(!"unknown case");
    assert(host_irq);
    assert(fwrite(transcript, 1, written, stdout) == written);
    fprintf(stderr, "SERIAL_DEFER_HOST PASS mode=%s capacity=%u\n", mode, DIAGNOSTIC_TX_CAPACITY);
    return 0;
}
