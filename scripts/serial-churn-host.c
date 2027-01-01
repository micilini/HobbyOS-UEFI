/* Use the real driver and stack record formatter, with hosted port I/O and
 * a deterministic time model. No hardware or guest is involved. */
#include <assert.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
static uint8_t host_inb(uint16_t port);
static void host_outb(uint16_t port, uint8_t byte);
#include SERIAL_ACTUAL_SOURCE
#include "../kernel/src/memory/guard_probe.h"

volatile int g_panic_in_progress;
static const uint16_t bases[] = {0x03f8, 0x40c0, 0x40c8};
static uint64_t now, period, available[3], next_input;
static unsigned io_ns = 800;
static unsigned pos[3], input_count, probes, writes, stalled;
static uint8_t data[3][512*1024];
static _Thread_local bool masked, nested, peer;
static bool input_pending, competing, armed;
static pthread_barrier_t gate;

uint64_t clock_monotonic_ns(void) { assert(!masked); return now; }
uint32_t scheduler_reap_zombies(uint64_t grace) { assert(!grace && !masked); return 0; }
bool irq_is_enabled(void) { return !masked; }
int kvsnprintf(char *s, size_t n, const char *f, va_list a) { return vsnprintf(s,n,f,a); }
int ksnprintf(char *s, size_t n, const char *f, ...)
{
    va_list a;
    va_start(a,f);
    int result = vsnprintf(s,n,f,a);
    va_end(a);
    return result;
}
void serial_console_capture(const char *s, unsigned n, bool log)
{ assert(!masked && s && !n && log); }

static void rendezvous(void)
{
    int rc = pthread_barrier_wait(&gate);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}
void timer_sleep(uint64_t ms)
{
    assert(ms == 1 && !masked);
    if (peer && competing) {
        assert(churn.waiting == 1 && churn.broadcasting);
        rendezvous(); /* The H2 waiter has made its claim. */
        rendezvous(); /* Complete the current stack record. */
        competing = false;
    }
    now += 1000000;
}
irq_flags_t spin_lock_irqsave(spinlock_t *l)
{
    assert(!masked && l == &g_serial_lock);
    probes = writes = 0;
    masked = true;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *l, irq_flags_t f)
{
    assert(masked && f == 512 && l == &g_serial_lock);
    masked = false;
    if (nested || peer) return;
    if (churn.broadcasting) {
        assert(probes <= g_serial_count && writes <= g_serial_count);
        if (armed) {
            armed = false;
            nested = true;
            serial_write_all("[MEM][SUMMARY] PASS concurrent=1\n");
            nested = false;
            assert(lab_tx.length && !lab_tx.overflow);
            rendezvous();
            rendezvous();
        }
        if (now >= next_input) {
            nested = input_pending = true;
            serial_sample_t rx[SERIAL_RX_BATCH];
            assert(serial_console_read(rx) == 1);
            assert(!rx[0].errors && rx[0].byte == (uint8_t)input_count);
            assert(!input_pending);
            ++input_count;
            next_input = now + 2000000;
            nested = false;
        }
    } else if (competing && !armed && churn.waiting) {
        rendezvous();
        rendezvous();
    }
}

static uint8_t host_inb(uint16_t port)
{
    assert(masked);
    now += io_ns;
    for (unsigned i = 0; i < g_serial_count; ++i) {
        if (port == bases[i] + UART_LSR) {
            ++probes;
            return ((now >= available[i] && stalled != i + 1) ? UART_LSR_THRE : 0) |
                   (input_pending && i == selected_index);
        }
    }
    assert(input_pending && port == selected_base);
    input_pending = false;
    return (uint8_t)input_count;
}
static void host_outb(uint16_t port, uint8_t byte)
{
    assert(masked);
    now += io_ns;
    ++writes;
    for (unsigned i = 0; i < g_serial_count; ++i) {
        if (port != bases[i]) continue;
        assert(now >= available[i] && pos[i] < sizeof(data[i]));
        available[i] = now + period;
        data[i][pos[i]++] = byte;
        return;
    }
    assert(false);
}

static void reset(unsigned ports)
{
    memset(&churn,0,sizeof(churn));
    memset(&lab_tx,0,sizeof(lab_tx));
    memset(g_serial_dead,0,sizeof(g_serial_dead));
    memset(available,0,sizeof(available));
    memset(pos,0,sizeof(pos));
    g_panic_in_progress = 0;
    g_serial_inited = 1;
    g_serial_count = ports;
    for (unsigned i = 0; i < ports; ++i) g_serial_ports[i] = bases[i];
    selected_index = ports == 3;
    selected_base = bases[selected_index];
    now = next_input = stalled = input_count = pending_errors = 0;
    period = ports == 3 ? UINT64_C(86806) : 0;
}
static void event(unsigned n, bool retire)
{
    unsigned slot = 8200 + n % 16;
    unsigned long long generation = n / 16 + 1, base = 0xffffe00020000000ULL + slot*65536ULL;
    unsigned long long physical = 0x400000 + slot*16384ULL;
    unsigned long long request = 1 + n + (n/16)*16 + (retire ? 16 : 0);
    if (!retire)
        assert(stack_test_emit("[STACK_GUARD][ALLOC] slot=%u generation=%llu base=%016llx physical=%016llx bytes=16384 request=%llu requested=ffffff acknowledged=ffffff status=COMPLETE\n",
                               slot, generation, base, physical, request));
    else
        assert(stack_test_emit("[STACK_GUARD][RETIRE] slot=%u generation=%llu task=%u lifecycle=%u base=%016llx physical=%016llx bytes=16384 request=%llu requested=ffffff acknowledged=ffffff status=COMPLETE\n",
                               slot, generation, 26+n, 83+n, base, physical, request));
}

static void *h2_writer(void *unused)
{
    (void)unused;
    peer = true;
    rendezvous();
    const char packet[] = "\r\n@H2 TEST\r\n";
    assert(serial_console_transmit(packet, sizeof(packet)-1) == SERIAL_TX_OK);
    assert(!churn.waiting && !lab_tx.owned);
    rendezvous();
    return NULL;
}

static void controls(void)
{
    reset(1);
    lab_tx.owned = true;
    for (unsigned i = 0; i < 16; ++i) { event(i,false); event(i,true); }
    assert(lab_tx.overflow && lab_tx.length == 4096);
    reset(1);
    assert(serial_churn_begin());
    event(0,false);
    assert(!serial_churn_batch(1,now+3000000));
    assert(!serial_churn_end());
    reset(1);
    assert(serial_churn_begin());
    for (unsigned i = 0; i < 33; ++i) event(i,false);
    assert(!serial_churn_batch(16,now+5000000000ULL));
    assert(!serial_churn_end());
    reset(3);
    assert(serial_churn_begin());
    event(0,false); event(0,true);
    stalled = 3;
    uint64_t start = now;
    assert(!serial_churn_batch(1,now+5000000000ULL));
    assert(!lab_tx.owned && !churn.broadcasting && g_serial_dead[selected_index]);
    assert(now-start >= 2000000000ULL && now-start < 2002000000ULL);
    reset(1);
    assert(serial_churn_begin());
    event(0,false); event(0,true);
    g_panic_in_progress = 1;
    assert(!serial_churn_batch(1,now+5000000000ULL));
    assert(!lab_tx.owned && !g_serial_dead[selected_index]);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    controls();
    unsigned ports = !strcmp(argv[1],"single") ? 1 : 3;
    if (!strcmp(argv[1],"slow")) io_ns = 6000;
    if (!strcmp(argv[1],"fast")) io_ns = 50;
    reset(ports);
    assert(serial_churn_begin());
    for (unsigned batch = 0; batch < 32; ++batch) {
        /* Exercise the same pressure that overflowed the selected UART. */
        lab_tx.owned = true;
        for (unsigned i = 0; i < 16; ++i) event(batch*16+i,false);
        for (unsigned i = 0; i < 16; ++i) event(batch*16+i,true);
        assert(!lab_tx.overflow && !lab_tx.length && churn.count == 32);
        lab_tx.owned = false;
        pthread_t writer;
        if (!batch) {
            assert(!pthread_barrier_init(&gate,NULL,2));
            armed = competing = true;
            assert(!pthread_create(&writer,NULL,h2_writer,NULL));
        }
        assert(serial_churn_batch(16,now+5000000000ULL));
        if (!batch) {
            assert(!pthread_join(writer,NULL));
            pthread_barrier_destroy(&gate);
        }
    }
    assert(serial_churn_end() && !churn.active && !churn.failed);
    assert(now < 120000000000ULL && input_count > 50);
    printf("ports=%u ns=%llu input=%u\n",ports,(unsigned long long)now,input_count);
    for (unsigned i=0; i<ports; ++i) {
        printf("%u\n",pos[i]);
        assert(fwrite(data[i],1,pos[i],stdout) == pos[i]);
    }
    return 0;
}
