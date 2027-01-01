#include "serial.h"
#include "../shell/serial_console.h"
#include <stddef.h>
#include <stdbool.h>
#include "../core/spinlock.h"
#include "../libc/string.h"
#ifdef HOBBYOS_SELFTEST
#include "../core/scheduler.h"
#include "../core/clock.h"
#include "../smp/cpu_limits.h"
#endif
#ifdef HOBBYOS_SERIAL_CONSOLE
#include "../core/clock.h"
#include "../core/idt.h"
#include "timer.h"
#endif

#ifndef HOBBYOS_MAX_SERIAL_PORTS
#define HOBBYOS_MAX_SERIAL_PORTS 32
#endif

#ifndef HOBBYOS_KERNEL_SERIAL_DEV_PORTS
#define HOBBYOS_KERNEL_SERIAL_DEV_PORTS 0
#endif

#define UART_NORMAL_POLL_LIMIT 20000u
#define PANIC_UART_TOTAL_POLL_BUDGET 1000000ULL
#define PANIC_SERIAL_MAX_TEXT_BYTES 512u

static uint16_t g_serial_ports[HOBBYOS_MAX_SERIAL_PORTS];
static uint32_t g_serial_count = 0;
static int g_serial_inited = 0;

/* Keep the discovery order, including refusals, separate from TX indices.
 * The latter are also bit positions in the laboratory delivery protocol. */
typedef enum {
    UART_PENDING, UART_ACTIVE, UART_ABSENT, UART_TIMEOUT, UART_LINE,
    UART_PROBE, UART_INVALID, UART_LIMIT
} uart_status_t;

typedef struct {
    uint16_t base;
    uint8_t sources;
    bool inherited;
    uart_status_t status;
} serial_candidate_t;

/* At most the complete handoff, two configured ports and four legacy ports. */
static serial_candidate_t g_serial_candidates[HOBBYOS_MAX_SERIAL_PORTS + 6u];
static uint32_t g_serial_candidate_count;
static const char *g_serial_handoff;
static bool g_serial_reported;

extern volatile int g_panic_in_progress;

static spinlock_t g_serial_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_SERIAL);
static int g_serial_lock_inited = 0;

static uint8_t g_serial_dead[HOBBYOS_MAX_SERIAL_PORTS];
static uint8_t g_serial_fail[HOBBYOS_MAX_SERIAL_PORTS];
static volatile uint64_t g_panic_serial_poll_budget;

#ifdef HOBBYOS_SELFTEST
#define DIAGNOSTIC_TX_CAPACITY (HOBBYOS_MAX_CPUS * 1024u)
#define DIAGNOSTIC_TX_BATCH 64u
#define DIAGNOSTIC_TX_EXPORT_NS UINT64_C(120000000000)
static struct {
    bool active, closing, failed;
    task_handle_t owner;
    uint64_t session, bytes, exported;
    uint32_t head, length, crc;
    unsigned char data[DIAGNOSTIC_TX_CAPACITY];
} diagnostic_tx;

/* All queue fields are protected by the UART lock. No caller pointer escapes.
 * The digest covers the wire's CR expansion once, independent of port fanout. */
static void diagnostic_tx_crc(unsigned char byte)
{
    diagnostic_tx.crc ^= byte;
    for (unsigned bit = 0; bit < 8; ++bit)
        diagnostic_tx.crc = (diagnostic_tx.crc >> 1) ^
            (UINT32_C(0xedb88320) & (0u - (diagnostic_tx.crc & 1u)));
    ++diagnostic_tx.bytes;
}

static void diagnostic_tx_queue(unsigned char byte)
{
    if (diagnostic_tx.length == DIAGNOSTIC_TX_CAPACITY ||
        diagnostic_tx.bytes > UINT64_MAX - 2) {
        diagnostic_tx.failed = true;
        return;
    }
    unsigned tail = (diagnostic_tx.head + diagnostic_tx.length) % DIAGNOSTIC_TX_CAPACITY;
    diagnostic_tx.data[tail] = byte;
    ++diagnostic_tx.length;
    if (byte == '\n') diagnostic_tx_crc('\r');
    diagnostic_tx_crc(byte);
}
#endif

#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
/* One digest over the intended byte stream, including driver-generated CRs.
 * All writers and both boundaries are serialized by g_serial_lock. */
static struct { uint32_t crc; uint64_t bytes; bool active; } capture;

static void measurement_byte(uint8_t byte)
{
    capture.crc ^= byte;
    for (unsigned bit = 0; bit < 8; ++bit)
        capture.crc = (capture.crc >> 1) ^ (0xedb88320u & (0u - (capture.crc & 1u)));
    ++capture.bytes;
}
#endif

#if defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && HOBBYOS_SERIAL_PROOF_DIAGNOSTIC
#if !defined(HOBBYOS_SELFTEST) || !HOBBYOS_IRQ_LATENCY
#error Serial proof transport requires the measured SELFTEST build
#endif
#define SERIAL_PROOF_PENDING_BYTES 65536u
#define SERIAL_PROOF_DRAIN_BYTES 1048576u
static unsigned char g_serial_proof_pending[SERIAL_PROOF_PENDING_BYTES];
static size_t g_serial_proof_pending_length, g_serial_proof_pending_head;
static uint64_t g_serial_proof_session;
static uint32_t g_serial_proof_ports;
static bool g_serial_proof_failed;
static uint64_t g_serial_aux_sequence, g_serial_aux_bytes;
static uint32_t g_serial_proof_failed_ports;

/* Called only under g_serial_lock. Never retains the caller's pointer. */
static void serial_proof_queue_byte(unsigned char c)
{
    size_t needed = c == '\n' ? 2u : 1u;
    if (needed > SERIAL_PROOF_PENDING_BYTES - g_serial_proof_pending_length) {
        __atomic_store_n(&g_serial_proof_failed, true, __ATOMIC_RELEASE);
        return;
    }
    size_t tail=(g_serial_proof_pending_head+g_serial_proof_pending_length)%SERIAL_PROOF_PENDING_BYTES;
    if (c == '\n') {
        g_serial_proof_pending[tail]='\r';
        tail=(tail+1u)%SERIAL_PROOF_PENDING_BYTES;
        ++g_serial_proof_pending_length;
    }
    g_serial_proof_pending[tail]=c;
    ++g_serial_proof_pending_length;
}

static void serial_proof_queue_text(const char *s)
{
    while (*s && !__atomic_load_n(&g_serial_proof_failed, __ATOMIC_ACQUIRE))
        serial_proof_queue_byte((unsigned char)*s++);
}
#endif

#ifdef HOBBYOS_PANIC_TEST
volatile uint32_t g_panic_test_uart_unresponsive;
volatile uint64_t g_panic_test_uart_polls;
#endif

static inline void outb_u8(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}

static inline uint8_t inb_u8(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

static inline void io_wait(void)
{
    outb_u8(0x80, 0);
}

enum
{
    UART_RBR_THR_DLL = 0,
    UART_IER_DLM = 1,
    UART_IIR_FCR = 2,
    UART_LCR = 3,
    UART_MCR = 4,
    UART_LSR = 5,
    UART_SCR = 7,
};

#define UART_LSR_THRE (1u << 5)
#define UART_LSR_TEMT (1u << 6)

#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL
static uint16_t workload_base;
static uint32_t workload_index;
static uint8_t workload_errors;
#endif

static bool panic_uart_take_poll(void)
{
    uint64_t old = __atomic_load_n(&g_panic_serial_poll_budget,
                                   __ATOMIC_RELAXED);
    while (old)
    {
        if (__atomic_compare_exchange_n(&g_panic_serial_poll_budget, &old,
                                        old - 1u, false,
                                        __ATOMIC_RELAXED,
                                        __ATOMIC_RELAXED))
            return true;
    }
    return false;
}

#ifdef HOBBYOS_SERIAL_CONSOLE
/* Normal LSR reads clear overrun/parity/framing/break. All regular callers
 * share g_serial_lock, so TX can leave the observation for the RX owner. */
static uint16_t selected_base;
static uint32_t selected_index;
static uint8_t pending_errors;
#if defined(HOBBYOS_SERIAL_PLATFORM_CONTROL) && !defined(HOBBYOS_SCALING_PROBE)
#define SERIAL_CHURN_CONTROL
/* One fixed batch of 16 workers. Producers copy complete stack records under
 * the serial lock. The controller alone exports these and starts the next
 * batch only after export. No caller buffer survives a producer's return. */
#define CHURN_WORKERS 16u
typedef struct {
    unsigned length;
    char wire[SERIAL_RECORD_LIMIT];
} churn_record_t;
static struct {
    bool active, failed, broadcasting;
    unsigned waiting, count, allocated, retired, bytes;
    uint32_t crc;
    churn_record_t records[2 * CHURN_WORKERS];
} churn;

static bool churn_stack_record(const char *text)
{
    bool allocation = !strncmp(text, "\n[STACK_GUARD][ALLOC] ", 22);
    if (!allocation && strncmp(text, "\n[STACK_GUARD][RETIRE] ", 23)) return false;
    if (churn.count == 2 * CHURN_WORKERS) {
        churn.failed = true;
        return false;
    }
    churn_record_t *record = &churn.records[churn.count];
    unsigned length = 0;
    while (*text) {
        if (length + (*text == '\n' ? 2 : 1) > sizeof(record->wire)) {
            churn.failed = true;
            return false;
        }
        if (*text == '\n') record->wire[length++] = '\r';
        record->wire[length++] = *text++;
    }
    record->length = length;
    ++churn.count;
    if (allocation) ++churn.allocated;
    else ++churn.retired;
    return true;
}
#endif
/* Only the selected UART needs a backlog. A task retains the record across
 * lock releases. Normal log producers never sleep or retain a caller buffer. */
static struct {
    bool owned, overflow;
    unsigned head, length;
    uint8_t logs[4096];
} lab_tx;
#endif

static uint8_t uart_read_lsr(uint16_t base, int emergency)
{
#ifdef HOBBYOS_PANIC_TEST
    if (emergency && __atomic_load_n(&g_panic_test_uart_unresponsive,
                                     __ATOMIC_ACQUIRE))
    {
        __atomic_add_fetch(&g_panic_test_uart_polls, 1, __ATOMIC_RELAXED);
        return 0;
    }
#else
    (void)emergency;
#endif
    uint8_t status = inb_u8(base + UART_LSR);
#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL
    /* LSR errors can be cleared by a TX poll. Retain them for the sole reader. */
    if (!emergency && workload_base && base == workload_base)
        workload_errors |= status == 0xff ? 0xff : status & 0x9e;
#endif
#ifdef HOBBYOS_SERIAL_CONSOLE
    if (!emergency && selected_base && base == selected_base)
        pending_errors |= status == 0xff ? 0xff : status & 0x9e;
#endif
    return status;
}

static int uart_wait_thre(uint16_t base, int emergency)
{
    if (emergency && !panic_uart_take_poll())
        return 0;

    uint8_t first = uart_read_lsr(base, emergency);
    if (first == 0xFF)
        return 0;
    if (first & UART_LSR_THRE)
        return 1;

    for (uint32_t spin = 1; spin < UART_NORMAL_POLL_LIMIT; spin++)
    {
        if (emergency && !panic_uart_take_poll())
            return 0;
        uint8_t lsr = uart_read_lsr(base, emergency);
        if (lsr == 0xFF)
            return 0;
        if (lsr & UART_LSR_THRE)
            return 1;
    }
    return 0;
}

static uart_status_t uart_probe(uint16_t base, bool inherited)
{
    /* The loader may still have a byte on the wire. Continue on the existing
     * line without touching the divisor, FIFO, interrupt or modem controls.
     * Fallback setup must first let both the FIFO and shift register drain. */
    uint8_t ready = inherited ? UART_LSR_THRE : UART_LSR_THRE | UART_LSR_TEMT;
    for (uint32_t poll = 0; poll < UART_NORMAL_POLL_LIMIT; ++poll) {
        uint8_t status = uart_read_lsr(base, 0);
        if (status == 0xff) return UART_ABSENT;
        if ((status & ready) != ready) continue;
        if (inherited)
            return inb_u8(base + UART_LCR) == 0x03 ? UART_ACTIVE : UART_LINE;

        /* A floating I/O region must not be programmed as a UART. Check two
         * patterns in the 16550 scratch register and restore its prior value. */
        uint8_t old = inb_u8(base + UART_SCR);
        outb_u8(base + UART_SCR, 0x5a);
        uint8_t first = inb_u8(base + UART_SCR);
        outb_u8(base + UART_SCR, 0xa5);
        uint8_t second = inb_u8(base + UART_SCR);
        outb_u8(base + UART_SCR, old);
        return first == 0x5a && second == 0xa5 ? UART_ACTIVE : UART_PROBE;
    }
    return UART_TIMEOUT;
}

static void uart_init_115200_8n1(uint16_t base)
{
    outb_u8(base + UART_LCR, 0x03);
    outb_u8(base + UART_IER_DLM, 0x00);
    outb_u8(base + UART_LCR, 0x80);
    outb_u8(base + UART_RBR_THR_DLL, 0x01);
    outb_u8(base + UART_IER_DLM, 0x00);
    outb_u8(base + UART_LCR, 0x03);
    outb_u8(base + UART_IIR_FCR, 0xC7);
    outb_u8(base + UART_MCR, 0x03);
    io_wait();
}

static void uart_putc_idx(uint32_t idx, uint16_t base, char c, int emergency)
{
    if (c == '\n')
        uart_putc_idx(idx, base, '\r', emergency);
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
    /* Count once even when the first port in the fanout is dead. */
    if (!emergency && idx == 0 && capture.active)
        measurement_byte((uint8_t)c);
#endif
    /* The generated CR may itself have triggered quarantine. */
    if (g_serial_dead[idx])
        return;

#ifdef HOBBYOS_SERIAL_CONSOLE
#ifdef SERIAL_CHURN_CONTROL
    /* The controller broadcasts the deferred line and queued diagnostics
     * to all ports in parallel. Collect ordinary bytes once, including CR. */
    if (!emergency && churn.broadcasting && base != selected_base) return;
#endif
    if (!emergency && base == selected_base && lab_tx.owned) {
        if (lab_tx.length == sizeof(lab_tx.logs))
            lab_tx.overflow = true;
        else {
            unsigned at = (lab_tx.head + lab_tx.length) % sizeof(lab_tx.logs);
            lab_tx.logs[at] = (uint8_t)c;
            ++lab_tx.length;
        }
        return;
    }
#endif
    if (!uart_wait_thre(base, emergency))
    {
#ifdef HOBBYOS_SELFTEST
        if (!emergency && diagnostic_tx.active && diagnostic_tx.closing)
            diagnostic_tx.failed = true;
#endif
        if (g_serial_fail[idx] < 0xFF)
            g_serial_fail[idx]++;
        if (g_serial_fail[idx] >= 4)
            g_serial_dead[idx] = 1;
        if (emergency &&
            __atomic_load_n(&g_panic_serial_poll_budget,
                            __ATOMIC_RELAXED) == 0)
            g_serial_dead[idx] = 1;
        return;
    }

    g_serial_fail[idx] = 0;
    outb_u8(base + UART_RBR_THR_DLL, (uint8_t)c);
}

static void uart_write_idx(uint32_t idx, uint16_t base, const char *s,
                           int emergency)
{
    uint32_t count = 0;
    while (*s && (!emergency || count < PANIC_SERIAL_MAX_TEXT_BYTES))
    {
        uart_putc_idx(idx, base, *s++, emergency);
        count++;
    }
}

#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
bool serial_measurement_begin(const char *line)
{
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    bool ok = g_serial_inited && g_serial_count && line && !capture.active;
#ifdef HOBBYOS_SELFTEST
    ok = ok && !diagnostic_tx.active;
#endif
    if (ok) {
        for (unsigned i = 0; i < g_serial_count; ++i)
            uart_write_idx(i, g_serial_ports[i], line, 0);
        capture.crc = UINT32_MAX;
        capture.bytes = 0;
        capture.active = true;
    }
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return ok;
}

bool serial_measurement_end(const char *prefix)
{
    char line[256];
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    int n = ksnprintf(line, sizeof(line), "%s bytes=%llu crc=%08x\n",
                      prefix, (unsigned long long)capture.bytes, ~capture.crc);
    bool ok = capture.active && n > 0 && (size_t)n < sizeof(line);
    capture.active = false;
    if (ok)
        for (unsigned i = 0; i < g_serial_count; ++i)
            uart_write_idx(i, g_serial_ports[i], line, 0);
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return ok;
}
#endif

#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL
uint16_t serial_workload_select(uint16_t requested)
{
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    if (!workload_base && g_serial_inited) {
        for (uint32_t i = 0; i < g_serial_count; ++i) {
            uint16_t base = g_serial_ports[i];
            if (!base || g_serial_dead[i] || (requested && requested != base)) continue;
            uint8_t status = uart_read_lsr(base, 0);
            if (status == 0xff) continue;
            workload_index = i;
            workload_base = base;
            workload_errors |= status & 0x9e;
            break;
        }
    }
    uint16_t result = workload_base;
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return result;
}

int serial_workload_read(uint8_t *byte)
{
    if (!byte) return -1;
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    int result = -1;
    if (workload_base && !g_serial_dead[workload_index] &&
        !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) {
        uint8_t status = uart_read_lsr(workload_base, 0);
        if (!workload_errors) {
            result = 0;
            if (status & 1u) {
                *byte = inb_u8(workload_base + UART_RBR_THR_DLL);
                result = 1;
            }
        }
    }
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return result;
}
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
int serial_workload_tx_idle(void)
{
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    int result = -1;
    if (workload_base && !g_serial_dead[workload_index] &&
        !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) {
        uint8_t status = uart_read_lsr(workload_base, 0);
        if (!workload_errors) result = (status & 0x40u) ? 1 : 0;
    }
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return result;
}
#endif
#endif

static void uart_write_hex64_idx(uint32_t idx, uint16_t base, uint64_t v,
                                 int emergency)
{
    for (int i = 60; i >= 0; i -= 4)
    {
        uint8_t nibble = (v >> i) & 0xF;
        char c = (nibble < 10) ? ('0' + nibble) : ('A' + (nibble - 10));
        uart_putc_idx(idx, base, c, emergency);
    }
}

static void serial_candidate(uint16_t base, uint8_t sources, bool inherited, bool valid)
{
    if (valid) {
        for (uint32_t i = 0; i < g_serial_candidate_count; ++i) {
            serial_candidate_t *port = &g_serial_candidates[i];
            if (port->base == base && port->status != UART_INVALID) {
                port->sources |= sources;
                return;
            }
        }
    }
    if (g_serial_candidate_count == sizeof(g_serial_candidates)/sizeof(g_serial_candidates[0]))
        return;
    g_serial_candidates[g_serial_candidate_count++] = (serial_candidate_t){
        .base = base, .sources = sources, .inherited = inherited,
        .status = valid ? UART_PENDING : UART_INVALID
    };
}

static void serial_legacy_candidates(void)
{
    static const uint16_t bases[] = {0x3f8, 0x2f8, 0x3e8, 0x2e8};
    for (unsigned i = 0; i < sizeof(bases)/sizeof(bases[0]); ++i)
        serial_candidate(bases[i], HOBBYOS_SERIAL_SOURCE_LEGACY, false, true);
}

static void serial_admit_candidates(void)
{
    for (uint32_t i = 0; i < g_serial_candidate_count; ++i) {
        serial_candidate_t *port = &g_serial_candidates[i];
        if (port->status != UART_PENDING) continue;
        if (g_serial_count == HOBBYOS_MAX_SERIAL_PORTS) {
            port->status = UART_LIMIT;
            continue;
        }
        port->status = uart_probe(port->base, port->inherited);
        if (port->status != UART_ACTIVE) continue;
        if (!port->inherited) {
            uart_init_115200_8n1(port->base);
            if (inb_u8(port->base + UART_LCR) != 0x03) {
                port->status = UART_LINE;
                continue;
            }
        }
        g_serial_ports[g_serial_count++] = port->base;
    }
}

void serial_init_from_bootinfo(const BootInfo *boot_info)
{
    /* This is a single BSP transition. A second call must not reset the
     * panic budget, clear a lab owner, or program any port a second time. */
    if (g_serial_inited) return;
    if (!g_serial_lock_inited) {
        spinlock_init_named(&g_serial_lock, LOCK_CLASS_SERIAL);
        g_serial_lock_inited = 1;
    }
    __atomic_store_n(&g_panic_serial_poll_budget, PANIC_UART_TOTAL_POLL_BUDGET, __ATOMIC_RELAXED);

    if ((uintptr_t)boot_info < 0x1000) {
        g_serial_handoff = "missing";
    } else if (!hobbyos_boot_header_valid(&boot_info->header)) {
        g_serial_handoff = "header";
    } else if (boot_info->serial.count > HOBBYOS_MAX_SERIAL_PORTS) {
        g_serial_handoff = "count";
    } else {
        g_serial_handoff = "valid";
        for (uint32_t i = 0; i < boot_info->serial.count; ++i) {
            const HobbyOSSerialPort *entry = &boot_info->serial.ports[i];
            bool valid = entry->kind == HOBBYOS_SERIAL_KIND_16550_IO &&
                         hobbyos_serial_base_valid(entry->io_base) &&
                         !(entry->sources & ~HOBBYOS_SERIAL_SOURCE_ALL) && !entry->reserved2;
            serial_candidate(entry->io_base, entry->sources, true, valid);
        }
    }

    if (!g_serial_candidate_count) serial_legacy_candidates();
#if HOBBYOS_KERNEL_SERIAL_DEV_PORTS
    serial_candidate(0x40c0, HOBBYOS_SERIAL_SOURCE_CONFIG, false, true);
    serial_candidate(0x40c8, HOBBYOS_SERIAL_SOURCE_CONFIG, false, true);
#endif
    serial_admit_candidates();
    if (!g_serial_count) {
        serial_legacy_candidates();
        serial_admit_candidates();
    }
    g_serial_inited = 1;
}

void serial_report_active(void)
{
    if (!g_serial_inited || !g_serial_count || g_serial_reported) return;
    g_serial_reported = true;
    static const char *const status[] = {
        [UART_ACTIVE] = "active", [UART_ABSENT] = "absent",
        [UART_TIMEOUT] = "timeout", [UART_LINE] = "line",
        [UART_PROBE] = "probe", [UART_INVALID] = "invalid", [UART_LIMIT] = "limit"
    };
    char line[128];
    int n = ksnprintf(line, sizeof(line), "[SERIAL][KERNEL] handoff=%s candidates=%u active=%u\n",
                      g_serial_handoff, g_serial_candidate_count, g_serial_count);
    if (n > 0 && (size_t)n < sizeof(line)) serial_write_all(line);
    for (uint32_t i = 0; i < g_serial_candidate_count; ++i) {
        const serial_candidate_t *port = &g_serial_candidates[i];
        n = ksnprintf(line, sizeof(line),
                      "[SERIAL][KERNEL] order=%u io=0x%04x sources=0x%02x mode=%s status=%s\n",
                      i, (unsigned)port->base, (unsigned)port->sources,
                      port->inherited ? "efi" : "fallback", status[port->status]);
        if (n > 0 && (size_t)n < sizeof(line)) serial_write_all(line);
    }
}

void serial_putc_all(char c)
{
    if (!g_serial_inited)
        return;

    int emergency = __atomic_load_n(&g_panic_in_progress,
                                    __ATOMIC_ACQUIRE) != 0;
    if (!emergency)
    {
        irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
#if defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && HOBBYOS_SERIAL_PROOF_DIAGNOSTIC
        if (g_serial_proof_session) {
            serial_proof_queue_byte((unsigned char)c);
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return;
        }
#endif
#ifdef HOBBYOS_SELFTEST
        if (diagnostic_tx.active) {
            diagnostic_tx_queue((unsigned char)c);
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return;
        }
#endif
        for (uint32_t i = 0; i < g_serial_count; i++)
            uart_putc_idx(i, g_serial_ports[i], c, 0);
        spin_unlock_irqrestore(&g_serial_lock, flags);
        return;
    }

    uint32_t count = g_serial_count;
    if (count > HOBBYOS_MAX_SERIAL_PORTS)
        count = HOBBYOS_MAX_SERIAL_PORTS;
    for (uint32_t i = 0; i < count; i++)
        uart_putc_idx(i, g_serial_ports[i], c, 1);
}

/* Only the final CPU may call this after the SMP rendezvous. No callbacks,
 * capture, logging lock or scheduler access is allowed at this point.
 * Limit each UART independently so an absent device cannot block the rest. */
void serial_terminal_write(const char *text)
{
    if (!text || !g_serial_inited) return;
    for (unsigned i = 0; i < g_serial_count; ++i) {
        uint16_t base = g_serial_ports[i];
        unsigned budget = 1000000u;
        unsigned pos = 0;
        bool cr = false;
        while (budget--) {
            uint8_t status = inb_u8(base + UART_LSR);
            if (status == UINT8_MAX) break;
            if (pos == 256 || !text[pos]) {
                if (status & UART_LSR_TEMT) break;
                continue;
            }
            if (!(status & UART_LSR_THRE)) continue;
            if (!cr && text[pos] == '\n') {
                cr = true;
                outb_u8(base + UART_RBR_THR_DLL, '\r');
            } else {
                cr = false;
                outb_u8(base + UART_RBR_THR_DLL, (uint8_t)text[pos++]);
            }
        }
    }
}

void serial_write_all(const char *s)
{
    if (!g_serial_inited || !s)
        return;

    int emergency = __atomic_load_n(&g_panic_in_progress,
                                    __ATOMIC_ACQUIRE) != 0;
    if (!emergency)
    {
#ifdef HOBBYOS_SERIAL_CONSOLE
        serial_console_capture(s, 0, true);
#endif
        irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
#ifdef SERIAL_CHURN_CONTROL
        if (churn.active && churn_stack_record(s)) {
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return;
        }
#endif
#if defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && HOBBYOS_SERIAL_PROOF_DIAGNOSTIC
        if (g_serial_proof_session) {
            serial_proof_queue_text(s);
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return;
        }
#endif
#ifdef HOBBYOS_SELFTEST
        if (diagnostic_tx.active) {
            while (*s) diagnostic_tx_queue((unsigned char)*s++);
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return;
        }
#endif
        for (uint32_t i = 0; i < g_serial_count; i++)
            uart_write_idx(i, g_serial_ports[i], s, 0);
        spin_unlock_irqrestore(&g_serial_lock, flags);
        return;
    }

    uint32_t count = g_serial_count;
    if (count > HOBBYOS_MAX_SERIAL_PORTS)
        count = HOBBYOS_MAX_SERIAL_PORTS;
    for (uint32_t i = 0; i < count; i++)
        uart_write_idx(i, g_serial_ports[i], s, 1);
}

void serial_write_hex64_all(uint64_t v)
{
    if (!g_serial_inited)
        return;

    int emergency = __atomic_load_n(&g_panic_in_progress,
                                    __ATOMIC_ACQUIRE) != 0;
    if (!emergency)
    {
        irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
#if defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && HOBBYOS_SERIAL_PROOF_DIAGNOSTIC
        if (g_serial_proof_session) {
            for (int i=60; i>=0; i-=4) {
                unsigned digit=(unsigned)((v >> i) & 15u);
                serial_proof_queue_byte((unsigned char)(digit < 10u ? '0'+digit : 'A'+digit-10u));
            }
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return;
        }
#endif
#ifdef HOBBYOS_SELFTEST
        if (diagnostic_tx.active) {
            for (int shift = 60; shift >= 0; shift -= 4) {
                unsigned digit = (unsigned)((v >> shift) & 15u);
                diagnostic_tx_queue((unsigned char)(digit < 10u ? '0' + digit : 'A' + digit - 10u));
            }
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return;
        }
#endif

        for (uint32_t i = 0; i < g_serial_count; i++)
            uart_write_hex64_idx(i, g_serial_ports[i], v, 0);

        spin_unlock_irqrestore(&g_serial_lock, flags);
        return;
    }

    uint32_t count = g_serial_count;
    if (count > HOBBYOS_MAX_SERIAL_PORTS)
        count = HOBBYOS_MAX_SERIAL_PORTS;
    for (uint32_t i = 0; i < count; i++)
        uart_write_hex64_idx(i, g_serial_ports[i], v, 1);
}

#ifdef HOBBYOS_SELFTEST
bool serial_test_defer_begin(uint64_t *session)
{
    task_handle_t owner;
    if (!session || !g_serial_inited || !irq_is_enabled() ||
        !scheduler_current_context_can_block() || !scheduler_current_task_handle(&owner) ||
        !owner.id || !owner.lifecycle_generation ||
        __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) return false;
    char line[128];
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    bool ok = !diagnostic_tx.active && !diagnostic_tx.closing && !diagnostic_tx.length &&
        diagnostic_tx.session < UINT64_MAX && g_serial_count && g_serial_count <= HOBBYOS_MAX_SERIAL_PORTS &&
        !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE);
#ifdef HOBBYOS_SERIAL_CONSOLE
    ok = ok && !lab_tx.owned;
#endif
#if defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && HOBBYOS_SERIAL_PROOF_DIAGNOSTIC
    ok = ok && !g_serial_proof_session;
#endif
#if defined(HOBBYOS_MEASUREMENT_PLAN) || defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL)
    ok = ok && !capture.active;
#endif
    bool port = false;
    for (unsigned i = 0; ok && i < g_serial_count; ++i) port |= !g_serial_dead[i];
    ok = ok && port;
    if (ok) {
        int n = ksnprintf(line, sizeof(line), "\n[DEFERRED_TX][BEGIN] session=%llu capacity=%u\n",
            (unsigned long long)(diagnostic_tx.session + 1), DIAGNOSTIC_TX_CAPACITY);
        ok = n > 0 && (size_t)n < sizeof(line);
    }
    if (ok) {
        diagnostic_tx.owner = owner;
        ++diagnostic_tx.session;
        diagnostic_tx.head = diagnostic_tx.length = 0;
        diagnostic_tx.bytes = diagnostic_tx.exported = 0;
        diagnostic_tx.crc = UINT32_MAX;
        diagnostic_tx.failed = false;
        diagnostic_tx.active = diagnostic_tx.closing = true;
        for (unsigned i = 0; i < g_serial_count; ++i)
            uart_write_idx(i, g_serial_ports[i], line, 0);
        diagnostic_tx.closing = false;
        *session = diagnostic_tx.session;
    }
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return ok;
}

bool serial_test_defer_end(uint64_t session)
{
    task_handle_t owner;
    if (!session || !irq_is_enabled() || !scheduler_current_context_can_block() ||
        !scheduler_current_task_handle(&owner) ||
        __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) return false;
    uint64_t start = clock_monotonic_ns();
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    bool admitted = diagnostic_tx.active && !diagnostic_tx.closing && diagnostic_tx.session == session &&
        diagnostic_tx.owner.id == owner.id &&
        diagnostic_tx.owner.lifecycle_generation == owner.lifecycle_generation;
    if (admitted) diagnostic_tx.closing = true;
    spin_unlock_irqrestore(&g_serial_lock, flags);
    if (!admitted) return false;
    for (;;) {
        bool expired = clock_monotonic_ns() - start >= DIAGNOSTIC_TX_EXPORT_NS;
        flags = spin_lock_irqsave(&g_serial_lock);
        bool panic = __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE) != 0;
        if (expired || panic || diagnostic_tx.exported >= 4u * (uint64_t)DIAGNOSTIC_TX_CAPACITY)
            diagnostic_tx.failed = true;
        for (unsigned n = 0; !expired && !panic && n < DIAGNOSTIC_TX_BATCH && diagnostic_tx.length; ++n) {
            unsigned char byte = diagnostic_tx.data[diagnostic_tx.head];
            for (unsigned i = 0; i < g_serial_count; ++i) {
                panic = __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE) != 0;
                if (panic) { diagnostic_tx.failed = true; break; }
                uart_putc_idx(i, g_serial_ports[i], (char)byte, 0);
            }
            if (panic) break;
            diagnostic_tx.head = (diagnostic_tx.head + 1) % DIAGNOSTIC_TX_CAPACITY;
            --diagnostic_tx.length;
            diagnostic_tx.exported += byte == '\n' ? 2u : 1u;
        }
        bool stop = expired || panic || !diagnostic_tx.length ||
            diagnostic_tx.exported >= 4u * (uint64_t)DIAGNOSTIC_TX_CAPACITY;
        if (stop) {
            char line[192];
            bool ok = !diagnostic_tx.failed && !diagnostic_tx.length &&
                diagnostic_tx.bytes == diagnostic_tx.exported;
            if (!panic) {
                int n = ksnprintf(line, sizeof(line),
                    "\n[DEFERRED_TX][END] session=%llu bytes=%llu exported=%llu pending=%u crc=%08x status=%u\n",
                    (unsigned long long)session, (unsigned long long)diagnostic_tx.bytes,
                    (unsigned long long)diagnostic_tx.exported, diagnostic_tx.length, ~diagnostic_tx.crc, ok);
                if (n < 1 || (size_t)n >= sizeof(line)) diagnostic_tx.failed = true;
                else for (unsigned i = 0; i < g_serial_count; ++i)
                    uart_write_idx(i, g_serial_ports[i], line, 0);
            }
            ok = ok && !diagnostic_tx.failed;
            diagnostic_tx.active = diagnostic_tx.closing = false;
            spin_unlock_irqrestore(&g_serial_lock, flags);
            return ok;
        }
        spin_unlock_irqrestore(&g_serial_lock, flags);
    }
}
#endif

#if defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) && HOBBYOS_SERIAL_PROOF_DIAGNOSTIC
bool serial_proof_begin(uint64_t session)
{
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
    if (!serial_console_proof_context()) return false;
#endif
    if (!session || !irq_is_enabled() || !g_serial_inited ||
        __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) return false;
    irq_flags_t flags=spin_lock_irqsave(&g_serial_lock);
    bool ok=!g_serial_proof_session && g_serial_count && g_serial_count<=32u;
    ok = ok && !diagnostic_tx.active;
    uint32_t ports=0;
    if (ok) for (uint32_t i=0; i<g_serial_count; ++i)
        if (!g_serial_dead[i]) ports |= UINT32_C(1) << i;
    ok=ok && ports;
    if (ok) {
        g_serial_proof_pending_length=0;
        g_serial_proof_pending_head=0;
        g_serial_proof_ports=ports;
        __atomic_store_n(&g_serial_proof_failed, false, __ATOMIC_RELEASE);
        __atomic_store_n(&g_serial_proof_session, session, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return ok;
}

/* UART polling and every output instruction run with IF=1, outside locks.
 * A checked-write failure quarantines the port until UART initialization.
 * Rejoining at the next record could put a complete footer after lost bytes. */
static bool serial_proof_wait_thre(uint16_t base)
{
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
    if (base == selected_base) {
        /* The shell owns this proof while the RX task sleeps on its private
         * semaphore. Keep the original read budget; let an occupied UART
         * progress between bounded polling batches without holding a lock.
         * No byte is retried after an output instruction or a refusal. */
        for (uint32_t polls = 0; polls < UART_NORMAL_POLL_LIMIT; ++polls) {
            if (!irq_is_enabled() ||
                __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) return false;
            uint8_t status = uart_read_lsr(base, 0);
            if (status == 0xff) return false;
            if (status & UART_LSR_THRE) return true;
            if ((polls + 1u) % 1024u == 0) timer_sleep(1);
        }
        return false;
    }
#endif
    return uart_wait_thre(base, 0);
}

static bool serial_proof_raw_byte(unsigned char c)
{
    if (!irq_is_enabled() || __atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))
        return false;
    for (uint32_t i=0; i<g_serial_count; ++i) if (g_serial_proof_ports & (UINT32_C(1) << i)) {
        if (!serial_proof_wait_thre(g_serial_ports[i])) {
            g_serial_proof_ports &= ~(UINT32_C(1) << i);
            irq_flags_t flags=spin_lock_irqsave(&g_serial_lock);
            g_serial_dead[i]=1;
            __atomic_fetch_or(&g_serial_proof_failed_ports,UINT32_C(1)<<i,__ATOMIC_RELEASE);
            spin_unlock_irqrestore(&g_serial_lock,flags);
            continue;
        }
        if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) return false;
        outb_u8(g_serial_ports[i] + UART_RBR_THR_DLL, c);
    }
    return g_serial_proof_ports != 0;
}

bool serial_proof_write(uint64_t session, const void *bytes, size_t length)
{
    if (!session || !irq_is_enabled() || (length && !bytes) ||
        __atomic_load_n(&g_serial_proof_session, __ATOMIC_ACQUIRE)!=session ||
        __atomic_load_n(&g_serial_proof_failed, __ATOMIC_ACQUIRE)) return false;
    const unsigned char *data=bytes;
    for (size_t i=0; i<length; ++i)
        if (__atomic_load_n(&g_serial_proof_failed, __ATOMIC_ACQUIRE) ||
            !serial_proof_raw_byte(data[i])) {
            __atomic_store_n(&g_serial_proof_failed, true, __ATOMIC_RELEASE);
            return false;
        }
    return true;
}

static bool serial_proof_drain(uint64_t session, bool close)
{
    if (!session || !irq_is_enabled() ||
        __atomic_load_n(&g_serial_proof_session, __ATOMIC_ACQUIRE)!=session) return false;
    size_t drained=0;
    for (;;) {
        unsigned char chunk[128];
        irq_flags_t flags=spin_lock_irqsave(&g_serial_lock);
        bool ok=!g_serial_proof_failed && !g_panic_in_progress;
        if (g_serial_proof_pending_length && drained==SERIAL_PROOF_DRAIN_BYTES) {
            __atomic_store_n(&g_serial_proof_failed,true,__ATOMIC_RELEASE);
            ok=false;
        }
        size_t count=ok ? g_serial_proof_pending_length : 0;
        if (count>sizeof(chunk)) count=sizeof(chunk);
        if (count>SERIAL_PROOF_DRAIN_BYTES-drained) count=SERIAL_PROOF_DRAIN_BYTES-drained;
        for (size_t i=0;i<count;++i)
            chunk[i]=g_serial_proof_pending[(g_serial_proof_pending_head+i)%SERIAL_PROOF_PENDING_BYTES];
        g_serial_proof_pending_head=(g_serial_proof_pending_head+count)%SERIAL_PROOF_PENDING_BYTES;
        g_serial_proof_pending_length-=count;
        if (!count && close) __atomic_store_n(&g_serial_proof_session,0,__ATOMIC_RELEASE);
        spin_unlock_irqrestore(&g_serial_lock, flags);
        if (!count) return ok;
        /* Copy before reclaiming ring slots. Encode ordinary output so even
         * partial lines remain exact, separate from immutable proof records. */
        char encoded[257],line[448];
        static const char hex[]="0123456789abcdef";
        uint64_t digest=UINT64_C(14695981039346656037);
        for (size_t i=0;i<count;++i) {
            encoded[2*i]=hex[chunk[i]>>4];encoded[2*i+1]=hex[chunk[i]&15u];
            digest=(digest^chunk[i])*UINT64_C(1099511628211);
        }
        encoded[2*count]=0;
        if (g_serial_aux_sequence==UINT64_MAX || g_serial_aux_bytes>UINT64_MAX-count) {
            __atomic_store_n(&g_serial_proof_failed,true,__ATOMIC_RELEASE);
            continue;
        }
        int n=ksnprintf(line,sizeof(line),"[SERIAL_AUX] build=0x%llx seq=%llu bytes=%llu data=%s fnv1a=0x%llx\n",
            (unsigned long long)HOBBYOS_SERIAL_PROOF_ID,
            (unsigned long long)(g_serial_aux_sequence+1u),(unsigned long long)count,encoded,
            (unsigned long long)digest);
        if (n<1 || (size_t)n>=sizeof(line) || !serial_proof_write(session,line,(size_t)n)) {
            __atomic_store_n(&g_serial_proof_failed,true,__ATOMIC_RELEASE);
            continue;
        }
        flags=spin_lock_irqsave(&g_serial_lock);
        ++g_serial_aux_sequence;g_serial_aux_bytes+=count;
        spin_unlock_irqrestore(&g_serial_lock,flags);
        drained+=count;
    }
}

bool serial_proof_flush(uint64_t session) { return serial_proof_drain(session,false); }
bool serial_proof_end(uint64_t session) { return serial_proof_drain(session,true); }

void serial_proof_aux_totals(uint64_t *records,uint64_t *bytes)
{
    irq_flags_t flags=spin_lock_irqsave(&g_serial_lock);
    *records=g_serial_aux_sequence;*bytes=g_serial_aux_bytes;
    spin_unlock_irqrestore(&g_serial_lock,flags);
}

uint32_t serial_proof_failure_mask(void)
{
    return __atomic_load_n(&g_serial_proof_failed_ports,__ATOMIC_ACQUIRE);
}

bool serial_proof_record(const void *bytes, size_t length)
{
    /* One bounded diagnostic record, with ordinary writers queued until its
     * checked transmission ends. No UART polling holds the serial lock. */
    if (!bytes || !length || length > 768u || !serial_proof_begin(UINT64_MAX)) return false;
    bool sent=serial_proof_write(UINT64_MAX,bytes,length);
    bool closed=serial_proof_end(UINT64_MAX);
    return sent && closed;
}
#endif

#ifdef HOBBYOS_SERIAL_CONSOLE
uint16_t serial_console_select(uint16_t requested)
{
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    if (!selected_base && g_serial_inited) {
        for (uint32_t i = 0; i < g_serial_count; ++i) {
            uint16_t base = g_serial_ports[i];
            if ((requested && requested != base) || !base || g_serial_dead[i])
                continue;
            selected_index = i;
            selected_base = base;
            if (uart_read_lsr(base, 0) != 0xff) break;
            selected_base = 0;
            pending_errors = 0;
        }
    }
    uint16_t result = selected_base;
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return result;
}

static bool session_live(void)
{
    return selected_base && !g_serial_dead[selected_index] &&
           !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE);
}

#ifdef SERIAL_CHURN_CONTROL
/* Advance all transmitters together. Never wait for THRE with interrupts
 * masked. RX and panic retain their normal paths. A waiting H2 writer has
 * priority at every complete record boundary. */
static bool churn_export(const churn_record_t *row)
{
    uint64_t start = clock_monotonic_ns();
    unsigned sent = 0, idle = 0, sleeps = 0;
    bool owner = false;
    for (;;) {
        bool expired = clock_monotonic_ns() - start >= UINT64_C(2000000000) ||
                       sleeps >= 2000;
        irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
        bool ok = !expired && session_live() && !lab_tx.overflow && !diagnostic_tx.active;
        bool finished = false, progress = false;
        if (ok && (owner || (!lab_tx.owned && !churn.waiting))) {
            owner = lab_tx.owned = churn.broadcasting = true;
            bool ready = true;
            for (unsigned i = 0; i < g_serial_count; ++i) {
                uint8_t status = uart_read_lsr(g_serial_ports[i], 0);
                if (g_serial_dead[i] || status == 0xff) { ok = false; break; }
                if (!(status & UART_LSR_THRE)) ready = false;
            }
            if (ok && ready) {
                uint8_t byte;
                if (sent < row->length) byte = (uint8_t)row->wire[sent++];
                else {
                    byte = lab_tx.logs[lab_tx.head];
                    lab_tx.head = (lab_tx.head + 1) % sizeof(lab_tx.logs);
                    --lab_tx.length;
                }
                for (unsigned i = 0; i < g_serial_count; ++i)
                    outb_u8(g_serial_ports[i] + UART_RBR_THR_DLL, byte);
                progress = true;
                finished = sent == row->length && !lab_tx.length;
            }
        }
        if (owner && (!ok || finished)) {
            if (!ok && !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))
                g_serial_dead[selected_index] = 1;
            lab_tx.owned = churn.broadcasting = false;
            lab_tx.length = 0;
        }
        spin_unlock_irqrestore(&g_serial_lock, flags);
        if (!ok || finished) return ok;
        if (progress) idle = 0;
        /* One byte takes 87 us at 115200 8N1. Sleeping a millisecond for
         * every byte would exceed the existing workload deadline. */
        else if (owner && ++idle < 1024) __asm__ volatile("pause");
        else { idle = 0; ++sleeps; timer_sleep(1); }
    }
}

bool serial_churn_begin(void)
{
    if (!irq_is_enabled()) return false;
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    bool ok = session_live() && !churn.active && !churn.failed && !diagnostic_tx.active;
    if (ok) {
        churn.active = true;
        churn.count = churn.allocated = churn.retired = churn.bytes = 0;
        churn.crc = UINT32_MAX;
    }
    spin_unlock_irqrestore(&g_serial_lock, flags);
    if (ok) serial_write_all("[TASKMANTEST][CHURN_STACK_BEGIN] rounds=512\n");
    return ok;
}

bool serial_churn_batch(unsigned workers, uint64_t retirement_deadline_ns)
{
    if (!workers || workers > CHURN_WORKERS || !irq_is_enabled()) return false;
    unsigned target = workers * 2;
    /* An unlisted task may still be in the physical retirement path.
     * Observe the record itself, using the existing retirement deadline. */
    for (;;) {
        irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
        unsigned count = churn.count;
        bool valid = churn.active && !churn.failed && count <= target;
        spin_unlock_irqrestore(&g_serial_lock, flags);
        if (!valid) return false;
        if (count == target) break;
        if (clock_monotonic_ns() >= retirement_deadline_ns) return false;
        scheduler_reap_zombies(0);
        timer_sleep(1);
    }
    for (unsigned i = 0; i < target; ++i) {
        const churn_record_t *row = &churn.records[i];
        if (!churn_export(row)) return false;
        for (unsigned j = 0; j < row->length; ++j) {
            churn.crc ^= (uint8_t)row->wire[j];
            for (unsigned bit = 0; bit < 8; ++bit)
                churn.crc = (churn.crc >> 1) ^
                    (UINT32_C(0xedb88320) & (0u - (churn.crc & 1u)));
        }
        churn.bytes += row->length;
    }
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    bool ok = churn.count == target && !churn.failed && churn.allocated == churn.retired;
    if (ok) churn.count = 0;
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return ok;
}

bool serial_churn_end(void)
{
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    bool ok = churn.active && !churn.failed && !churn.count &&
              churn.allocated == 512 && churn.retired == 512;
    churn.active = false;
    if (!ok) churn.failed = true;
    spin_unlock_irqrestore(&g_serial_lock, flags);
    char line[160];
    int n = ksnprintf(line, sizeof(line),
        "[TASKMANTEST][CHURN_STACK_END] alloc=%u retire=%u bytes=%u crc=%08x errors=%u\n",
        churn.allocated, churn.retired, churn.bytes, ~churn.crc, (unsigned)!ok);
    if (n <= 0 || (size_t)n >= sizeof(line)) return false;
    serial_write_all(line);
    return ok;
}
#endif

int serial_console_read(serial_sample_t samples[SERIAL_RX_BATCH])
{
    irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
    int count = 0;
    while (count < (int)SERIAL_RX_BATCH) {
        if (!session_live()) { count = -1; break; }
        uint8_t status = uart_read_lsr(selected_base, 0);
        if (pending_errors == 0xff) { count = -1; break; }
        if (!(status & 1) && !pending_errors) break;
        samples[count].errors = pending_errors;
        pending_errors = 0;
        samples[count++].byte = (status & 1) ? inb_u8(selected_base + UART_RBR_THR_DLL) : 0;
    }
    spin_unlock_irqrestore(&g_serial_lock, flags);
    return count;
}

/* The owner is the one synchronous task that changed owned from false to
 * true. No callback or shared caller pointer is needed. Check the complete
 * two-second budget outside the IRQ-off section, including arbitration and
 * queued logs. A hung clock also encounters the finite wait bound. */
serial_tx_result_t serial_console_transmit(const char *data, unsigned size)
{
    if (!data || !size || size > SERIAL_RECORD_LIMIT || !irq_is_enabled())
        return SERIAL_TX_INVALID;
    uint64_t start = clock_monotonic_ns();
    unsigned written = 0, sleeps = 0;
    bool owner = false;
#ifdef SERIAL_CHURN_CONTROL
    bool queued = false;
#endif
    for (;;) {
        bool expired = clock_monotonic_ns() - start >= 2000000000ULL || sleeps >= 2000;
        serial_tx_result_t result = SERIAL_TX_OK;
        bool wait = false;
        irq_flags_t flags = spin_lock_irqsave(&g_serial_lock);
#ifdef SERIAL_CHURN_CONTROL
        if (!queued && !owner && lab_tx.owned) {
            queued = true;
            ++churn.waiting;
        }
#endif
#ifdef HOBBYOS_SELFTEST
        if (diagnostic_tx.active) diagnostic_tx.failed = true;
#endif
        if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE))
            result = SERIAL_TX_PANIC;
        else if (!selected_base || pending_errors == 0xff)
            result = SERIAL_TX_ABSENT;
        else if (g_serial_dead[selected_index])
            result = SERIAL_TX_QUARANTINE;
        else if (expired)
            result = SERIAL_TX_TIMEOUT;
        else if (!owner && lab_tx.owned)
            wait = true;
        else {
            owner = lab_tx.owned = true;
            for (unsigned polls = 0; polls < 16; ++polls) {
                if (__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) {
                    result = SERIAL_TX_PANIC;
                    break;
                }
                if (lab_tx.overflow) {
                    result = SERIAL_TX_LOG_OVERFLOW;
                    break;
                }
                uint8_t status = uart_read_lsr(selected_base, 0);
                if (status == 0xff) {
                    result = SERIAL_TX_ABSENT;
                    break;
                }
                if (!(status & UART_LSR_THRE)) {
                    wait = true;
                    continue;
                }
                wait = false;
                uint8_t byte;
                if (written < size) {
                    byte = (uint8_t)data[written++];
                } else {
                    byte = lab_tx.logs[lab_tx.head];
                    lab_tx.head = (lab_tx.head + 1) % sizeof(lab_tx.logs);
                    --lab_tx.length;
                }
                outb_u8(selected_base + UART_RBR_THR_DLL, byte);
                if (written == size && !lab_tx.length) break;
            }
        }
        bool finished = owner && written == size && !lab_tx.length;
#ifdef SERIAL_CHURN_CONTROL
        if (queued && (owner || result != SERIAL_TX_OK)) {
            queued = false;
            --churn.waiting;
        }
#endif
        if (owner && (result != SERIAL_TX_OK || finished)) {
            if (result != SERIAL_TX_OK && result != SERIAL_TX_PANIC)
                g_serial_dead[selected_index] = 1;
            lab_tx.owned = false;
            lab_tx.length = 0;
        }
        spin_unlock_irqrestore(&g_serial_lock, flags);
        if (result != SERIAL_TX_OK || finished) return result;
        if (wait) {
            ++sleeps;
            timer_sleep(1);
        }
    }
}
#endif
