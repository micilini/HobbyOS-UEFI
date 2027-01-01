/* The launcher replaces only the driver's two x86 port instructions. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint8_t host_inb(uint16_t port);
static void host_outb(uint16_t port, uint8_t value);
#include SERIAL_ACTUAL_SOURCE

volatile int g_panic_in_progress;
static BootInfo boot = {.header=HOBBYOS_BOOT_HEADER_INIT};
static unsigned lock_inits, waits, probes, rx_reads;
static bool locked;

typedef struct {
    uint16_t base;
    uint8_t lcr, scratch, rx;
    unsigned polls, busy, resets, writes, lcr_reads, length;
    bool stalled, shift_busy, bad_scratch, absent, hold_setting;
    char wire[4096];
} Uart;
static Uart devices[HOBBYOS_MAX_SERIAL_PORTS + 6];
static unsigned count;

static Uart *device(uint16_t base)
{
    for (unsigned i=0; i<count; ++i)
        if (devices[i].base == base) return &devices[i];
    assert(count < sizeof(devices)/sizeof(devices[0]));
    Uart *u = &devices[count++];
    *u = (Uart){.base=base, .lcr=3, .scratch=0x36, .absent=true};
    return u;
}

static Uart *present(uint16_t base)
{
    Uart *u = device(base);
    u->absent = false;
    return u;
}

static void candidate(uint16_t base, uint8_t sources)
{
    assert(boot.serial.count < HOBBYOS_MAX_SERIAL_PORTS);
    boot.serial.ports[boot.serial.count++] = (HobbyOSSerialPort){
        .io_base=base, .kind=HOBBYOS_SERIAL_KIND_16550_IO, .sources=sources};
}

static void append(Uart *u, char c)
{
    assert(u->length+1 < sizeof(u->wire));
    u->wire[u->length++] = c;
    u->wire[u->length] = 0;
}

static void deliver_pending(Uart *u)
{
    if (u->shift_busy) {
        append(u, '@'); /* last outstanding byte of the EFI banner */
        u->shift_busy = false;
    }
}

static uint8_t host_inb(uint16_t port)
{
    Uart *u = device(port & ~7u);
    ++probes;
    switch (port & 7) {
        case UART_LSR:
            ++u->polls;
            if (u->absent) return 0xff;
            if (u->stalled) return 0;
            if (u->busy) {
                --u->busy;
                return u->shift_busy ? 0x20 : 0;
            }
            deliver_pending(u);
            return 0x60 | (u->rx != 0);
        case UART_LCR: ++u->lcr_reads; return u->lcr;
        case UART_SCR: return u->scratch;
        case UART_RBR_THR_DLL: {
            assert(locked && u->rx && !(u->lcr & 0x80));
            ++rx_reads;
            uint8_t value = u->rx;
            u->rx = 0;
            return value;
        }
        default: assert(0);
    }
}

static void host_outb(uint16_t port, uint8_t value)
{
    if (port == 0x80) { ++waits; return; }
    Uart *u = device(port & ~7u);
    assert(!u->absent && !u->stalled);
    if ((port & 7) == UART_RBR_THR_DLL && !(u->lcr & 0x80)) {
        assert(u->lcr == 3 && (locked || g_panic_in_progress));
        deliver_pending(u);
        append(u, (char)value);
        return;
    }
    ++u->writes;
    assert(!u->shift_busy); /* never reconfigure while TX is draining */
    switch (port & 7) {
        case UART_IER_DLM: assert(value == 0); break;
        case UART_LCR: if (!u->hold_setting) u->lcr = value; break;
        case UART_RBR_THR_DLL: assert(value == 1); break;
        case UART_IIR_FCR: if (value & 4) ++u->resets; break;
        case UART_MCR: assert(value == 3); break;
        case UART_SCR: if (!u->bad_scratch) u->scratch = value; break;
        default: assert(0);
    }
}

void spinlock_init(spinlock_t *lock)
{
    assert(lock == &g_serial_lock && !lock_inits);
    ++lock_inits;
}
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(lock == &g_serial_lock && lock_inits && !locked);
    locked = true;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(lock == &g_serial_lock && locked && flags == 512);
    locked = false;
}
#ifdef HOBBYOS_SERIAL_CONSOLE
void serial_console_capture(const char *s, unsigned length, bool log)
{
    assert(s && !length && log);
}
#endif

static void repeat(void)
{
    unsigned before = probes, programmed = waits;
    uint64_t budget = g_panic_serial_poll_budget;
    const char *handoff = g_serial_handoff;
    unsigned candidates = g_serial_candidate_count, active = g_serial_count;
    for (unsigned i = 0; i < 2; ++i) {
        serial_init_from_bootinfo(i ? &boot : NULL);
        assert(!strcmp(g_serial_handoff, handoff));
        assert(g_serial_candidate_count == candidates && g_serial_count == active);
        assert(lock_inits == 1 && probes == before && waits == programmed);
        assert(g_panic_serial_poll_budget == budget);
    }
}

static void inherited(bool duplicate)
{
    Uart *a = present(0x3f8);
    candidate(a->base, HOBBYOS_SERIAL_SOURCE_SPCR);
    a->shift_busy = true;
    a->busy = 2;
    a->rx = 'q';
    Uart *b = NULL;
    if (duplicate) {
        candidate(a->base, HOBBYOS_SERIAL_SOURCE_PCI);
        candidate(a->base, HOBBYOS_SERIAL_SOURCE_SPCR);
        b = present(0x40c0);
        candidate(b->base, HOBBYOS_SERIAL_SOURCE_PCI);
    }
    serial_init_from_bootinfo(&boot);
    assert(g_serial_count == (duplicate ? 2u : 1u));
    assert(a->polls == 1 && a->lcr_reads == 1 && !a->writes && a->shift_busy);
    assert(!waits && !rx_reads);
    serial_write_all("entry\n");
    repeat();
    serial_report_active();
    unsigned before = probes;
    serial_report_active();
    assert(probes == before);
    serial_write_all("after\n");
    const char *expected = duplicate ?
        "@entry\r\n"
        "[SERIAL][KERNEL] handoff=valid candidates=3 active=2\r\n"
        "[SERIAL][KERNEL] order=0 io=0x03f8 sources=0x03 mode=efi status=active\r\n"
        "[SERIAL][KERNEL] order=1 io=0x40c0 sources=0x0a mode=efi status=active\r\n"
        "[SERIAL][KERNEL] order=2 io=0x40c8 sources=0x08 mode=fallback status=absent\r\n"
        "after\r\n" :
        "@entry\r\n"
        "[SERIAL][KERNEL] handoff=valid candidates=3 active=1\r\n"
        "[SERIAL][KERNEL] order=0 io=0x03f8 sources=0x01 mode=efi status=active\r\n"
        "[SERIAL][KERNEL] order=1 io=0x40c0 sources=0x08 mode=fallback status=absent\r\n"
        "[SERIAL][KERNEL] order=2 io=0x40c8 sources=0x08 mode=fallback status=absent\r\n"
        "after\r\n";
    assert(!strcmp(a->wire, expected) && !a->writes && a->rx == 'q' && !rx_reads);
    if (b) assert(!strcmp(b->wire, expected+1) && !b->writes && b->lcr_reads == 1);
    fputs(a->wire, stdout);
#ifdef HOBBYOS_SERIAL_CONSOLE
    assert(serial_console_select(a->base) == a->base);
    repeat();
    serial_sample_t samples[SERIAL_RX_BATCH];
    assert(serial_console_read(samples) == 1 && samples[0].byte == 'q' && !samples[0].errors);
    assert(rx_reads == 1);
#elif defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
    assert(serial_workload_select(a->base) == a->base);
    repeat();
    uint8_t byte;
    assert(serial_workload_read(&byte) == 1 && byte == 'q' && rx_reads == 1);
#endif
}

static void progress(const char *scenario)
{
    Uart *a = present(0x3f8), *b = present(0x2f8);
    candidate(a->base, HOBBYOS_SERIAL_SOURCE_SPCR);
    candidate(a->base, HOBBYOS_SERIAL_SOURCE_PCI);
    candidate(b->base, HOBBYOS_SERIAL_SOURCE_PCI);
    if (!strcmp(scenario, "busy")) a->stalled = true;
    if (!strcmp(scenario, "absent")) a->absent = true;
    if (!strcmp(scenario, "line")) a->lcr = 0x83;
    if (!strcmp(scenario, "last")) a->busy = 19999;
    serial_init_from_bootinfo(&boot);
    if (a->stalled || a->absent || a->lcr != 3) {
        const char *reason = a->stalled ? "status=timeout" : a->absent ? "status=absent" : "status=line";
        assert(g_serial_count == 1 && g_serial_ports[0] == b->base);
        assert(a->polls == (a->stalled ? 20000u : 1u) && !a->writes);
        serial_report_active();
        assert(strstr(b->wire, reason) && !a->length);
    } else {
        assert(g_serial_count == 2);
        unsigned original = a->polls;
        if (!strcmp(scenario, "last")) {
            assert(original == 20000);
        } else {
            a->stalled = true;
            g_panic_in_progress = !strcmp(scenario, "panic");
        }
        serial_write_all("abc\nxyz\n");
        if (a->stalled) {
            assert(!a->length && g_serial_dead[0] && g_serial_fail[0] == 4);
            assert(a->polls-original == 4*20000);
        } else {
            assert(!strcmp(a->wire, "abc\r\nxyz\r\n"));
        }
        assert(!strcmp(b->wire, "abc\r\nxyz\r\n"));
        if (g_panic_in_progress)
            assert(g_panic_serial_poll_budget == UINT64_C(1000000)-80000-b->length);
    }
    repeat();
    unsigned before = a->polls;
    serial_write_all("still alive\n");
    if (a->stalled || a->absent || a->lcr != 3) assert(a->polls == before);
    assert(strstr(b->wire, "still alive\r\n"));
    printf("first_polls=%u second_bytes=%u\n", a->polls, b->length);
}

static void fallback(const char *scenario)
{
    Uart *a = present(0x40c0), *b = present(0x40c8);
    bool missing = !strcmp(scenario, "missing");
    a->bad_scratch = true;
    b->lcr = 0x80;
    b->shift_busy = true;
    b->busy = 12;
    candidate(0x530, HOBBYOS_SERIAL_SOURCE_SPCR);
    if (!strcmp(scenario, "count")) boot.serial.count = HOBBYOS_MAX_SERIAL_PORTS+1;
    if (!strcmp(scenario, "header")) ++boot.header.version;
    serial_init_from_bootinfo(missing ? NULL : &boot);
    assert(g_serial_count == 1 && g_serial_ports[0] == b->base);
    assert(a->writes == 3 && !a->resets && b->polls == 13 && b->resets == 1);
    assert(b->scratch == 0x36 && b->lcr == 3 && waits == 1);
    serial_report_active();
    repeat();
    assert(!a->length && b->wire[0] == '@' && b->resets == 1);
    assert(strstr(b->wire, "io=0x40c0 sources=0x08 mode=fallback status=probe"));
    assert(strstr(b->wire, "io=0x40c8 sources=0x08 mode=fallback status=active"));
    if (strcmp(scenario, "fallback")) {
        char expected[64];
        snprintf(expected,sizeof(expected),"handoff=%s candidates=6 active=1",scenario);
        assert(strstr(b->wire, expected) && count == 6);
    }
    fputs(b->wire, stdout);
}

static void invalid(void)
{
    candidate(0, 1);
    candidate(0xf8, 2);
    candidate(0x3ff, 4);
    candidate(0x210, 8);
    boot.serial.ports[3].kind = HOBBYOS_SERIAL_KIND_NONE;
    candidate(0x220, 16);
    candidate(0x230, 1);
    boot.serial.ports[5].reserved2 = 1;
    Uart *a = present(0x100), *b = present(0xfff8);
    candidate(a->base, 0);
    candidate(b->base, HOBBYOS_SERIAL_SOURCE_ALL);
    serial_init_from_bootinfo(&boot);
    assert(g_serial_count == 2 && count == 4);
    for (unsigned i=0; i<6; ++i) assert(g_serial_candidates[i].status == UART_INVALID);
    serial_report_active();
    assert(!strcmp(a->wire, b->wire) && strstr(a->wire, "io=0x0100 sources=0x00 mode=efi status=active"));
    assert(strstr(a->wire, "io=0xfff8 sources=0x0f mode=efi status=active"));
    assert(a->lcr_reads == 1 && b->lcr_reads == 1 && !a->writes && !b->writes);
}

static void legacy(bool configured)
{
    Uart *u = present(0x2f8);
    if (!configured) present(0x40c0);
    serial_init_from_bootinfo(NULL);
    assert(g_serial_count == 1 && g_serial_ports[0] == u->base);
    assert(u->resets == 1 && u->scratch == 0x36);
    serial_report_active();
    assert(strstr(u->wire,"io=0x02f8 sources=0x04 mode=fallback status=active"));
    if (!configured) assert(!device(0x40c0)->polls && !strstr(u->wire,"io=0x40c0"));
    repeat();
}

static void full(void)
{
    for (unsigned i=0; i<HOBBYOS_MAX_SERIAL_PORTS; ++i) {
        Uart *u = present(0x800 + 8*i);
        candidate(u->base, HOBBYOS_SERIAL_SOURCE_PCI);
    }
    serial_init_from_bootinfo(&boot);
    assert(g_serial_count == 32 && count == 32 && !waits);
    serial_report_active();
    assert(strstr(devices[0].wire,"io=0x40c8 sources=0x08 mode=fallback status=limit"));
    for (unsigned i=0; i<32; ++i)
        assert(!strcmp(devices[i].wire,devices[0].wire) && !devices[i].writes);
    repeat();
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *s = argv[1];
    if (!strcmp(s, "spcr") || !strcmp(s, "duplicate")) inherited(!strcmp(s,"duplicate"));
    else if (!strcmp(s,"busy") || !strcmp(s,"absent") || !strcmp(s,"line") ||
             !strcmp(s,"last") || !strcmp(s,"tx") || !strcmp(s,"panic")) progress(s);
    else if (!strcmp(s,"fallback") || !strcmp(s,"missing") ||
             !strcmp(s,"header") || !strcmp(s,"count")) fallback(s);
    else if (!strcmp(s,"invalid")) invalid();
    else if (!strcmp(s,"legacy")) legacy(!!HOBBYOS_KERNEL_SERIAL_DEV_PORTS);
    else if (!strcmp(s,"full")) full();
    else if (!strcmp(s,"empty")) {
        serial_init_from_bootinfo(&boot);
        serial_report_active();
        serial_write_all("none\n");
        repeat();
        assert(g_serial_count == 0 && count == 6 && probes == 6 && !waits);
    } else assert(0);
    assert(!locked);
#if !defined(HOBBYOS_SERIAL_CONSOLE) && !defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
    assert(!rx_reads);
#endif
    printf("kernel UART %s PASS rx_reads=%u\n",s,rx_reads);
}
