/* Laboratory serial console. One UART reader, one durable request, one shell owner. */
#include "serial_console.h"
#include "shell.h"
#include "commands/registry.h"
#include "commands/cmd_tasktest.h"
#include "../core/clock.h"
#include "../core/panic.h"
#include "../core/runtime_ready.h"
#include "../core/scheduler.h"
#include "../core/semaphore.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
#include "serial_platform_policy.h"
#ifdef HOBBYOS_SCALING_PROBE
#define SERIAL_MIGRATION_CONTROL
#else
#include "../core/input_router.h"
#include "commands/cmd_taskmantest.h"
#define SERIAL_LIVE_CONTROL
#endif
_Static_assert(HOBBYOS_SERIAL_BUILD != 0, "platform source identity required");
#endif
#if defined(HOBBYOS_SERIAL_PROOF_CONTROL) || defined(SERIAL_MIGRATION_CONTROL)
#define SERIAL_PAUSE_READER
#endif

#define LOAD(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define STORE(x,v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)
#define INC(x) __atomic_add_fetch(&(x), 1, __ATOMIC_RELAXED)
#define U64(x) ((unsigned long long)(x))
#define OUTPUT_LIMIT 1048576u
#define DATA_LIMIT 128u
#define ENVELOPE_LIMIT 640u
#define ID_LENGTH 32u
#define REPLY "%016llx %s %08x %u"
#define CORRELATION(r) U64(link.session), (r)->id, (r)->checksum, (r)->sequence
#define CAPABILITIES "%016llx %04x %u 255 128 query,stats,crc32"
#define FEATURES U64(HOBBYOS_SERIAL_BUILD), (unsigned)link.base, LOAD(link.next)
_Static_assert(OUTPUT_LIMIT >= 4096u + 384u + 32u * (640u + 81u * 384u),
               "bounded topology report");
_Static_assert(HOBBYOS_SERIAL_IO >= 0 && HOBBYOS_SERIAL_IO <= 0xfff8 &&
               !(HOBBYOS_SERIAL_IO & 7), "expected aligned UART I/O base");
extern volatile int g_panic_in_progress;

typedef struct {
    uint32_t sequence, checksum;
    char id[ID_LENGTH+1];
    char command[SHELL_CMD_BUFFER_SIZE];
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
    platform_operation_t operation;
#endif
} request_t;

static struct {
    uint64_t session;
    uint16_t base;
    uint32_t next;
    uint64_t bytes, errors, discarded, refused, completed, lost;
    bool enabled, pending, signaled, offline, listening;
    serial_tx_result_t failure;
    semaphore_t work, boot_complete;
    task_handle_t shell;
    request_t request;
#ifdef SERIAL_PAUSE_READER
    task_handle_t reader;
    semaphore_t resume;
    bool pause;
#endif
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
    bool proof_active;
#endif
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
    bool failed, restart_ready, churn, migrated;
#endif
#ifdef SERIAL_LIVE_CONTROL
    bool live;
    uint64_t live_route;
#endif
} link;

static struct {
    char text[ENVELOPE_LIMIT + 1];
    unsigned size;
    bool cr, framed, busy, resync;
#ifdef SERIAL_LIVE_CONTROL
    uint64_t live_route;
#endif
    const char *damage;
} editor;

static struct {
    bool active, lost;
    unsigned size;
    char text[OUTPUT_LIMIT];
} output;

static bool send_bytes(const char *text, unsigned length)
{
    if (LOAD(g_panic_in_progress) || LOAD(link.offline)) return false;
    serial_tx_result_t result = serial_console_transmit(text, length);
    if (result == SERIAL_TX_OK) return true;
    STORE(link.failure, result);
    INC(link.lost);
    STORE(link.offline, true);
    return false;
}

static bool send_text(const char *text)
{
    return send_bytes(text, (unsigned)strlen(text));
}

/* One UART owner per record across short locked slices. The leading
 * newline separates records from unstructured kernel progress output. */
static bool record(const char *format, ...) __attribute__((format(printf,1,2)));
static bool record(const char *format, ...)
{
    char line[SERIAL_RECORD_LIMIT];
    va_list args;
    va_start(args, format);
    int n = kvsnprintf(line + 2, sizeof(line) - 2, format, args);
    va_end(args);
    if (n < 1 || n > (int)sizeof(line) - 14) return false;
    line[0] = '\r';
    line[1] = '\n';
    uint32_t crc = tasktest_transport_crc32(line + 2, (unsigned)n);
    int end = ksnprintf(line + 2 + n, sizeof(line) - 2 - (unsigned)n, " %08x\r\n", crc);
    return end == 11 && send_bytes(line, (unsigned)n + 13);
}

static bool announce(void)
{
    if (!record("@H2 B %016llx " CAPABILITIES, U64(link.session), FEATURES)) return false;
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
    return record("@H2 P %016llx %016llx " PLATFORM_PROFILE,
                  U64(link.session), U64(HOBBYOS_SERIAL_BUILD));
#else
    return true;
#endif
}

#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
/* A clean final statistics request is necessary but cannot judge the raw
 * workload observations. The host must separately validate them before
 * issuing a fresh, sequenced restart. No automatic reboot is scheduled. */
static bool clean_session(void)
{
    return LOAD(link.completed) && !LOAD(link.failed) && !LOAD(link.churn) &&
           !LOAD(link.errors) && !LOAD(link.discarded) && !LOAD(link.refused) &&
           !LOAD(link.lost) && !LOAD(link.offline)
#ifdef SERIAL_MIGRATION_CONTROL
           && LOAD(link.migrated)
#endif
           ;
}
#endif

static void control(const request_t *r)
{
    if (r->command[0] == '?') {
        record("@H2 H " REPLY " " CAPABILITIES, CORRELATION(r), FEATURES);
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
        record("@H2 P %016llx %016llx " PLATFORM_PROFILE,
               U64(link.session), U64(HOBBYOS_SERIAL_BUILD));
#endif
    } else {
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
        bool final = !LOAD(link.pending) && clean_session();
#endif
        record("@H2 S " REPLY " %llu %llu %llu %llu %llu %llu", CORRELATION(r),
               U64(LOAD(link.bytes)), U64(LOAD(link.errors)), U64(LOAD(link.discarded)),
               U64(LOAD(link.refused)), U64(LOAD(link.completed)), U64(LOAD(link.lost)));
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
        STORE(link.restart_ready, final && !LOAD(link.offline));
#endif
    }
}

static void refuse(bool framed, const request_t *r, const char *why)
{
    INC(link.refused);
    if (framed) {
        if (r && r->id[0])
            record("@H2 N " REPLY " %s", CORRELATION(r), why);
        else
            record("@H2 X %016llx %s", U64(link.session), why);
    } else {
        char line[96];
        ksnprintf(line, sizeof(line), "\r\n[SERIAL] refused=%s\r\nhobby> ", why);
        send_text(line);
    }
}

/* The shell task is permanent. No asynchronous user keeps a task pointer.
 * Output is private to this task, outside console and UART locks. */
void serial_console_capture(const char *text, unsigned length, bool log)
{
    if (!LOAD(output.active) || !text || LOAD(g_panic_in_progress) || !irq_is_enabled())
        return;
    task_handle_t current;
    if (!scheduler_current_task_handle(&current) || current.id != link.shell.id ||
        current.lifecycle_generation != link.shell.lifecycle_generation ||
        !scheduler_current_context_can_block()) return;
    if (log && (!link.request.sequence || !((!strcmp(link.request.command, "taskdiag rcu") &&
                   !strncmp(text, "\n[RCU][", 7)) ||
                  (!strcmp(link.request.command, "cpu topology") &&
                   !strncmp(text, "\n[CPU_TOPOLOGY][", 16))))) return;
    for (unsigned i = 0; (length ? i < length : text[i] != 0); ++i) {
        if (output.size == OUTPUT_LIMIT) {
            output.lost = true;
            break;
        }
        output.text[output.size++] = text[i];
    }
}

#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
static const char *platform_policy(request_t *r)
{
    char *line = r->command;
    r->operation = platform_operation(line);
    if (r->operation == PLATFORM_DENY) return "POLICY";
    unsigned first = 0;
    while (line[first] && line[first] != ' ') ++first;
    char delimiter = line[first];
    line[first] = 0;
    const ShellCommand *cmd = shell_registry_find(line);
    bool canonical = cmd && cmd->handler && !strcmp(cmd->name, line);
    line[first] = delimiter;
    if (!canonical) return "UNAVAILABLE";
    if (r->operation == PLATFORM_RESTART && (!LOAD(link.restart_ready) || !clean_session()))
        return "NOT_READY";
    if (r->operation == PLATFORM_MIGRATE && LOAD(link.migrated)) return "DUPLICATE";
    if ((r->operation == PLATFORM_CHURN_WAIT || r->operation == PLATFORM_CHURN_STOP) &&
        !LOAD(link.churn)) return "NOT_READY";
    if (r->operation == PLATFORM_CHURN_START && LOAD(link.churn)) return "BUSY";
    return NULL;
}
#else
/* Ordinary H2 canonicalizes whitespace before the registry lookup. */
static const char *policy(char *line)
{
    char *dst = line;
    unsigned argc = 0, first = 0;
    for (char *src = line; *src;) {
        while (*src == ' ' || *src == '\t') ++src;
        if (!*src) break;
        if (++argc > 16) return "ARGS";
        if (argc > 1) *dst++ = ' ';
        while (*src && *src != ' ' && *src != '\t') {
            if (*src == '"') return "POLICY";
            *dst++ = *src++;
        }
        if (argc == 1) first = (unsigned)(dst - line);
    }
    *dst = 0;
    if (!argc) return "EMPTY";
    static const char *const forms[] = {
        "help", "mem", "cpu", "ps", "diag", "pci", "cpu topology", "irq check", "taskdiag check", "taskdiag rcu"
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
        , "irqlatency reference"
#endif
    };
    for (unsigned i = 0; i < sizeof(forms)/sizeof(forms[0]); ++i) {
        if (strcmp(line, forms[i])) continue;
        char delimiter = line[first];
        line[first] = 0;
        const ShellCommand *cmd = shell_registry_find(line);
        bool canonical = cmd && cmd->handler && !strcmp(cmd->name, line);
        line[first] = delimiter;
        return canonical ? NULL : "UNAVAILABLE";
    }
    return "POLICY";
}
#endif

static int digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool hex_field(const char *p, unsigned n, uint64_t *value)
{
    *value = 0;
    for (unsigned i = 0; i < n; ++i) {
        int v = digit(p[i]);
        if (v < 0) return false;
        *value = (*value << 4) | (unsigned)v;
    }
    return true;
}

static bool positive(const char **cursor, uint32_t *value)
{
    const char *p = *cursor;
    *value = 0;
    if (*p < '1' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p++ - '0');
        if (*value > (UINT32_MAX - d)/10) return false;
        *value = *value * 10 + d;
    }
    if (*p != ' ') return false;
    *cursor = p + 1;
    return true;
}

static const char *decode(const char *line, request_t *r)
{
    uint64_t session, crc, byte;
    uint32_t length;
    if (strlen(line) < 3 + ID_LENGTH + 1 + 16 + 1 || strncmp(line, "@2 ", 3))
        return "FRAME";
    const char *id = line + 3;
    for (unsigned i = 0; i < ID_LENGTH; ++i)
        if (digit(id[i]) < 0) return "FRAME";
    if (id[ID_LENGTH] != ' ') return "FRAME";
    memcpy(r->id, id, ID_LENGTH);
    const char *data = id + ID_LENGTH + 1;
    if (!hex_field(data, 16, &session) || data[16] != ' ') return "FRAME";
    data += 17;
    if (data[0] == '0' && data[1] == ' ') data += 2;
    else if (!positive(&data, &r->sequence)) return "FRAME";
    if (!positive(&data, &length)) return "FRAME";
    if (length >= SHELL_CMD_BUFFER_SIZE || strlen(data) != length*2 + 9 ||
        data[2*length] != ' ' || !hex_field(data+2*length+1, 8, &crc)) return "LENGTH";
    r->checksum = (uint32_t)crc;
    if (crc != tasktest_transport_crc32(line, (unsigned)(data-line)+2*length)) return "CRC";
    if (!r->sequence) {
        if (length != 1) return "FRAME";
        if (!strncmp(data, "3f", 2) && !session) r->command[0] = '?';
        else if (!strncmp(data, "23", 2) && session == link.session) r->command[0] = '#';
#ifdef SERIAL_LIVE_CONTROL
        else if (!strncmp(data, "21", 2) && session == link.session) r->command[0] = '!';
#endif
        else return "SESSION";
        return NULL;
    }
    if (session != link.session) return "SESSION";
    uint32_t next = LOAD(link.next);
    if (r->sequence < next) return "DUPLICATE";
    if (r->sequence != next || next == UINT32_MAX) return "ORDER";
    for (unsigned i = 0; i < length; ++i) {
        if (!hex_field(data+2*i, 2, &byte) || byte < 32 || byte > 126) return "PAYLOAD";
        r->command[i] = (char)byte;
    }
    r->command[length] = 0;
    return NULL;
}

void serial_console_notify(void)
{
    if (LOAD(link.enabled) && !__atomic_exchange_n(&link.signaled, true, __ATOMIC_ACQ_REL)) {
        if (!sem_signal(&link.work)) kpanic("Serial shell notification failed");
    }
}

void serial_console_wait(void)
{
    sem_wait(&link.work);
    STORE(link.signaled, false);
}

#ifdef SERIAL_LIVE_CONTROL
bool serial_console_churn_requested(void)
{
    /* The shell asks before publishing its controller thread. */
    return LOAD(link.pending) && LOAD(output.active) &&
           link.request.operation == PLATFORM_CHURN_START;
}

/* Published by the modal worker after presenting frame ten. Only a frame
 * started after this point may consume the matching route exactly once. */
void serial_console_live_ready(void)
{
    input_router_diagnostics_t state;
    if (LOAD(link.live) && input_router_diagnostics_snapshot(&state) &&
        state.state == INPUT_ROUTE_MODAL && state.route_generation != UINT64_MAX)
        STORE(link.live_route, state.route_generation);
}

static void live_escape(const request_t *r)
{
    uint64_t route = editor.live_route;
    if (!route || route == UINT64_MAX || !LOAD(link.pending) || !LOAD(link.live) ||
        strcmp(link.request.id, r->id) ||
        !__atomic_compare_exchange_n(&link.live_route, &route, UINT64_MAX, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        refuse(true, r, "NOT_READY");
        return;
    }
    if (input_router_live_escape(route))
        record("@H2 K " REPLY " ESC %u", CORRELATION(r), link.request.sequence);
    else
        refuse(true, r, "ROUTE");
    STORE(link.live_route, 0);
}

/* The key can wake the handler before its K acknowledgement is on the
 * wire. Finish the acknowledgement before the shell releases the request. */
static bool close_live(void)
{
    STORE(link.live, false);
    for (unsigned i = 0; i < 2000; ++i) {
        uint64_t route = LOAD(link.live_route);
        if (route != UINT64_MAX &&
            __atomic_compare_exchange_n(&link.live_route, &route, 0, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return true;
        timer_sleep(1);
    }
    INC(link.lost);
    STORE(link.offline, true);
    return false;
}

static void report_churn_overlap(uint32_t before)
{
    char line[112];
    int n = ksnprintf(line, sizeof(line),
        "[TASKMANTEST][CHURN_OVERLAP] before=%u after=%u rounds=512\n",
        before, taskmantest_churn_progress());
    if (n > 0 && (size_t)n < sizeof(line)) serial_write_all(line);
    else INC(link.lost);
}
#endif

static void submit(void)
{
    bool framed = editor.framed;
    editor.text[editor.size] = 0;
    request_t r = {0};
    const char *why = NULL;
    if (framed) why = decode(editor.text, &r);
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
    else why = "FRAME_REQUIRED";
#ifdef SERIAL_LIVE_CONTROL
    if (!why && !r.sequence && r.command[0] == '!') { live_escape(&r); return; }
#endif
    if (!why && !r.sequence) { control(&r); return; }
    if (!why) why = platform_policy(&r);
#else
    else strcpy(r.command, editor.text);
    if (!why && framed && !r.sequence) { control(&r); return; }
    if (!why) why = policy(r.command);
#endif
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
    if (!why && !framed && !strcmp(r.command, "irqlatency reference")) why = "FRAME_REQUIRED";
#endif
    if (why && !framed && !strcmp(why, "EMPTY")) { send_text("\r\nhobby> "); return; }
    if (!why && (editor.busy || LOAD(link.pending) || shell_serial_busy())) why = "BUSY";
    if (why) { refuse(framed, &r, why); return; }
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
    STORE(link.restart_ready, false);
#endif
    link.request = r;
    STORE(link.pending, true);
    serial_console_notify();
}

static void reset_edit(void)
{
    editor.size = 0;
    editor.framed = editor.busy = false;
    editor.damage = NULL;
}

static void receive(serial_sample_t sample)
{
    unsigned char c = sample.byte;
    INC(link.bytes);
    if (sample.errors) {
        INC(link.errors);
        INC(link.discarded);
        editor.damage = "UART";
        editor.resync = true;
        editor.cr = false;
        return;
    }
    bool paired = editor.cr && c == '\n';
    editor.cr = c == '\r';
    if (paired) return;
    if (c == '\r' || c == '\n') {
        if (editor.damage) refuse(editor.framed, NULL, editor.damage);
        else if (editor.resync) {
            if (!editor.size) {
                editor.resync = false;
                send_text("\r\n[SERIAL] resynced\r\nhobby> ");
            } else refuse(editor.framed, NULL, "RESYNC");
        } else if (editor.size) submit();
        else send_text("\r\nhobby> ");
        reset_edit();
        return;
    }
    if (editor.damage) { INC(link.discarded); return; }
    if (!editor.size) {
        editor.framed = c == '@';
        editor.busy = false;
#ifdef SERIAL_LIVE_CONTROL
        editor.live_route = LOAD(link.live_route);
#endif
    }
    if (!editor.busy) editor.busy = LOAD(link.pending) || shell_serial_busy();
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
    if (!editor.framed) {
        editor.damage = "FRAME_REQUIRED";
        INC(link.discarded);
        return;
    }
#else
    if (!editor.framed && c == 3) {
        reset_edit();
        send_text("^C\r\nhobby> ");
        return;
    }
    if (!editor.framed && (c == 8 || c == 127)) {
        if (editor.size) {
            --editor.size;
            send_text("\b \b");
        }
        return;
    }
#endif
    if ((c < 32 && (editor.framed || c != '\t')) || c > 126)
        editor.damage = "CHAR";
    else if (editor.size >= (editor.framed ? ENVELOPE_LIMIT : SHELL_CMD_BUFFER_SIZE-1))
        editor.damage = "LENGTH";
    if (editor.damage) { INC(link.discarded); return; }
    editor.text[editor.size++] = (char)c;
    if (!editor.framed && !editor.busy) send_bytes((const char *)&c, 1);
}

static bool automatic_result(const request_t *request, int status, uint64_t completed)
{
    static const char digits[] = "0123456789abcdef";
    unsigned blocks = 0;
    for (unsigned at = 0; at < output.size; at += DATA_LIMIT) {
        char data[DATA_LIMIT * 2 + 1];
        unsigned n = output.size - at;
        if (n > DATA_LIMIT) n = DATA_LIMIT;
        for (unsigned j = 0; j < n; ++j) {
            uint8_t c = (uint8_t)output.text[at+j];
            data[2*j] = digits[c >> 4];
            data[2*j+1] = digits[c & 15];
        }
        data[2*n] = 0;
        if (!record("@H2 D " REPLY " %u %u %s", CORRELATION(request), blocks++, n, data))
            return false;
        /* Let the socket consumer drain long reports outside every lock. */
        if (at + n < output.size) timer_sleep(1);
    }
    return record("@H2 E " REPLY " %d %u %u %08x %u %llu", CORRELATION(request),
                  status, blocks, output.size,
                  tasktest_transport_crc32(output.text, output.size),
                  (unsigned)output.lost, U64(completed));
}

static void human_result(const char *command, int status, uint64_t completed)
{
    /* help and the diagnostics already write their text to all UARTs. */
    if (!strcmp(command, "mem") || !strcmp(command, "ps") ||
        !strcmp(command, "cpu") || !strcmp(command, "cpu topology")) {
        char chunk[96];
        unsigned used = 0;
        for (unsigned i = 0; i < output.size; ++i) {
            if (output.text[i] == '\n') chunk[used++] = '\r';
            chunk[used++] = output.text[i];
            if (used >= sizeof(chunk)-1) {
                if (!send_bytes(chunk, used)) return;
                used = 0;
            }
        }
        if (used && !send_bytes(chunk, used)) return;
    }
    char status_line[112];
    ksnprintf(status_line, sizeof(status_line),
              "\r\n[SERIAL] status=%d lost=%u completed=%llu\r\nhobby> ",
              status, (unsigned)output.lost, U64(completed));
    send_text(status_line);
}

#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
bool serial_console_proof_context(void)
{
    return LOAD(link.proof_active);
}
#endif

#ifdef SERIAL_PAUSE_READER
/* Only the shell signals resume. The protected reader cannot be cancelled.
 * Observe the actual semaphore wait after the physical switch, not a flag
 * published just before blocking. Once observed, it cannot run until release.
 * All snapshots and deadline polling finish before the measurement begins. */
static bool pause_reader(uint64_t *generation)
{
    STORE(link.pause, true);
    uint64_t start = clock_monotonic_ns(), previous = start;
    for (unsigned attempt = 0; attempt < 2000; ++attempt) {
        uint64_t now = clock_monotonic_ns();
        if (now < previous || now - start >= UINT64_C(2000000000) ||
            LOAD(link.offline) || LOAD(g_panic_in_progress)) return false;
        previous = now;
        task_snapshot_t row;
        if (scheduler_snapshot_task_by_handle(link.reader, &row) &&
            row.state == TASK_BLOCKED && !row.on_cpu && row.wait_active &&
            row.wait_kind == TASK_WAIT_SEMAPHORE && row.wait_generation &&
            row.wait_object_key == (uintptr_t)&link.resume &&
            row.queue_membership == TASK_QUEUE_WAIT && row.wake_reason == TASK_WAKE_NONE &&
            row.wake_intent.stage == TASK_WAKE_INTENT_NONE && !row.exit_started) {
            *generation = row.wait_generation;
            return true;
        }
        timer_sleep(1);
    }
    return false;
}

static void reader_pause_point(void)
{
    while (LOAD(link.pause)) sem_wait(&link.resume);
}
#endif

void serial_console_service(void)
{
    if (!LOAD(link.pending)) return;
    const request_t *r = &link.request;
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
    bool proof = r->sequence && !strcmp(r->command, "irqlatency reference");
#elif defined(SERIAL_MIGRATION_CONTROL)
    bool proof = r->operation == PLATFORM_MIGRATE;
#endif
#ifdef SERIAL_PAUSE_READER
    bool paused = false;
#endif
    if (!LOAD(link.offline) && !LOAD(g_panic_in_progress)) {
        if (!shell_serial_reserve()) {
            refuse(r->sequence != 0, r, "BUSY");
        } else {
            bool sent = true;
#ifdef SERIAL_PAUSE_READER
            uint64_t generation = 0;
            if (proof) {
                paused = true;
                sent = pause_reader(&generation);
                if (!sent) refuse(true, r, "QUIESCE");
            }
#endif
            if (sent && r->sequence) {
                STORE(link.next, r->sequence + 1);
                sent = record("@H2 A " REPLY, CORRELATION(r));
            } else if (sent) sent = send_text("\r\n");
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
            if (sent && proof) {
                sent = record("@H2 Q " REPLY " H2_PROOF_CONTROL_V1 %016llx %llu %llu %llu",
                    CORRELATION(r), U64(HOBBYOS_SERIAL_PROOF_ID), U64(link.reader.id),
                    U64(link.reader.lifecycle_generation), U64(generation));
            }
#elif defined(SERIAL_MIGRATION_CONTROL)
            if (sent && proof) {
                sent = record("@H2 Q " REPLY " H2_MIGRATION_CONTROL_V1 %llu %llu %llu",
                    CORRELATION(r), U64(link.reader.id),
                    U64(link.reader.lifecycle_generation), U64(generation));
            }
#endif
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
            if (sent && r->operation == PLATFORM_RESTART)
                sent = record("@H2 R " REPLY " RESTART", CORRELATION(r));
#endif
            if (sent && !LOAD(g_panic_in_progress)) {
                output.size = 0;
                output.lost = false;
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
                STORE(link.proof_active, proof);
#endif
#ifdef SERIAL_PAUSE_READER
                STORE(output.active, !proof);
#else
                STORE(output.active, true);
#endif
#ifdef SERIAL_LIVE_CONTROL
                bool observe = LOAD(link.churn) && !strcmp(r->command, "mem");
                uint32_t before = observe ? taskmantest_churn_progress() : 0;
                STORE(link.live, r->operation == PLATFORM_LIVE);
#endif
                int status = shell_serial_dispatch(r->command);
                STORE(output.active, false);
#ifdef SERIAL_LIVE_CONTROL
                if (observe) report_churn_overlap(before);
                if (r->operation == PLATFORM_LIVE && !close_live()) status = 1;
                if (!status && r->operation == PLATFORM_CHURN_START) STORE(link.churn, true);
                if (!status && r->operation == PLATFORM_CHURN_STOP) STORE(link.churn, false);
#elif defined(SERIAL_MIGRATION_CONTROL)
                if (proof) STORE(link.migrated, true);
#endif
#ifdef HOBBYOS_SERIAL_PLATFORM_CONTROL
                if (status || output.lost) STORE(link.failed, true);
#endif
#ifdef HOBBYOS_SERIAL_PROOF_CONTROL
                STORE(link.proof_active, false);
#endif
                if (output.lost) INC(link.lost);
                uint64_t count = INC(link.completed);
                if (r->sequence) automatic_result(r, status, count);
                else human_result(r->command, status, count);
            }
            shell_serial_release();
        }
    }
    STORE(link.pending, false);
#ifdef SERIAL_PAUSE_READER
    if (paused) {
        STORE(link.pause, false);
        if (!sem_signal(&link.resume)) kpanic("Serial receiver resume failed");
    }
#endif
}

/* The IRQ and device startup logs can exceed the entire TX backlog while a
 * slow UART is still sending its first record. Keep the shell and logging
 * live and block only the reader. A release before the wait leaves a permit. */
void serial_console_boot_init(void)
{
    sem_init(&link.boot_complete, 0);
}

void serial_console_boot_complete(void)
{
    if (!sem_signal(&link.boot_complete)) kpanic("Serial boot notification failed");
}

static bool start_reader(void)
{
    sem_wait(&link.boot_complete);
    if (!runtime_ready_is_test_ready()) return false;
    char banner[96];
    ksnprintf(banner, sizeof(banner), "\r\n[SERIAL] ready io=%04x 115200 8N1\r\n", (unsigned)link.base);
    if (!send_text(banner) || !announce() || !send_text("hobby> ")) return false;
    STORE(link.listening, true);
    return true;
}

static void reader(void *unused)
{
    (void)unused;
    bool started = start_reader();
    if (!started) STORE(link.offline, true);
    while (!LOAD(link.offline) && !LOAD(g_panic_in_progress)) {
#ifdef SERIAL_PAUSE_READER
        reader_pause_point();
        if (LOAD(link.offline) || LOAD(g_panic_in_progress)) break;
#endif
        serial_sample_t batch[SERIAL_RX_BATCH];
        int n = serial_console_read(batch);
        if (n < 0) {
            STORE(link.offline, true);
            INC(link.errors);
            break;
        }
        for (int i = 0; i < n; ++i) {
            receive(batch[i]);
#ifdef SERIAL_PAUSE_READER
            reader_pause_point();
#endif
        }
        timer_sleep(1);
    }
    if (!LOAD(g_panic_in_progress)) {
        char banner[96];
        serial_tx_result_t reason = LOAD(link.failure);
        const char *name = reason == SERIAL_TX_TIMEOUT ? "TX_TIMEOUT" :
                           reason == SERIAL_TX_LOG_OVERFLOW ? "LOG_OVERFLOW" :
                           reason == SERIAL_TX_ABSENT ? "ABSENT" :
                           reason == SERIAL_TX_QUARANTINE ? "QUARANTINE" :
                           !started ? "BOOT" : "UART_FAILURE";
        ksnprintf(banner, sizeof(banner), "\n[SERIAL] disabled reason=%s\n", name);
        serial_write_all(banner);
    }
}

const char *serial_console_rx_status(void)
{
    if (!LOAD(link.enabled) || LOAD(link.offline)) return "off";
    return LOAD(link.listening) ? "lab" : "pending";
}

bool serial_console_start(void)
{
    link.base = serial_console_select(HOBBYOS_SERIAL_IO);
    if (!link.base || !scheduler_current_task_handle(&link.shell)) {
        serial_write_all("[SERIAL] disabled reason=UNAVAILABLE\n");
        return false;
    }
    char route[96];
    ksnprintf(route, sizeof(route), "[SERIAL][ROUTE] requested=%04x selected=%04x\n",
              (unsigned)HOBBYOS_SERIAL_IO, (unsigned)link.base);
    serial_write_all(route);
    /* Boot correlation only, never an authentication secret. */
    link.session = clock_monotonic_ns() ^ U64(HOBBYOS_SERIAL_BUILD);
    if (!link.session) link.session = 1;
    link.next = 1;
    sem_init(&link.work, 0);
    STORE(link.enabled, true);
#ifdef SERIAL_PAUSE_READER
    sem_init(&link.resume, 0);
    if (!thread_create_named_with_class_flags_handle(reader, NULL, TASK_CLASS_INTERACTIVE,
            "uart-rx", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED, &link.reader)) {
#else
    if (!thread_create_named_with_class_flags(reader, NULL, TASK_CLASS_INTERACTIVE,
            "uart-rx", TASK_FLAG_SYSTEM | TASK_FLAG_KILL_PROTECTED)) {
#endif
        STORE(link.enabled, false);
        serial_write_all("[SERIAL] disabled reason=READER\n");
        return false;
    }
    return true;
}
