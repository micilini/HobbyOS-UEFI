/* Opt-in, shell-owned receiver for three fixed concurrency workloads.
 * No receiver task, callback or UART read can run concurrently with a handler. */
#include "serial_workload_control.h"
#include "shell.h"
#include "commands/cmd_tasktest.h"
#include "../core/clock.h"
#include "../core/runtime_ready.h"
#include "../core/scheduler.h"
#include "../core/semaphore.h"
#include "../drivers/serial.h"
#include "../drivers/timer.h"
#include "../libc/string.h"
#include "../libc/memory.h"
#include "../smp/smp_topology.h"
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
#include "../power/power.h"
#endif

#if !defined(HOBBYOS_SELFTEST) || !defined(HOBBYOS_SERIAL_WORKLOAD_CONTROL) || \
    defined(HOBBYOS_SERIAL_CONSOLE) || defined(HOBBYOS_MEASUREMENT_PLAN) || \
    defined(HOBBYOS_SERIAL_PROOF_DIAGNOSTIC) || defined(HOBBYOS_SELFTEST_AUTORUN) || \
    !HOBBYOS_LOCK_VALIDATOR || !HOBBYOS_CONCURRENCY_MEASURE || HOBBYOS_IRQ_LATENCY || \
    HOBBYOS_CONCURRENCY_WAKE_BATCHES != 32
#error Invalid serial workload configuration
#endif

#define U64(v) ((unsigned long long)(v))
#define CORRELATION "%016llx %s %08x %u"
_Static_assert(HOBBYOS_SERIAL_WORKLOAD_IO >= 0 && HOBBYOS_SERIAL_WORKLOAD_IO <= 0xfff8 &&
               !(HOBBYOS_SERIAL_WORKLOAD_IO & 7), "aligned workload UART base");
_Static_assert(HOBBYOS_WORKLOAD_BUILD != 0, "workload source identity required");
extern volatile int g_panic_in_progress;

static const char *const workload_commands[] = {
    "concurrency wake-churn", "concurrency cpu-batch", "concurrency mixed-priority"
};
static struct {
    semaphore_t ready;
    task_handle_t owner;
    uint64_t session, bytes, refused;
    uint16_t base;
    unsigned next, completed;
    bool stopped, finished;
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
    char terminal_request[33];
    bool restart_announced, restart_consumed, restart_disabled;
#endif
} workload;
static struct { char line[65]; unsigned size; bool damaged, cr; } workload_editor;

typedef struct {
    char id[33];
    uint64_t session;
    uint32_t crc;
    unsigned sequence;
} workload_request_t;

void serial_workload_control_init(void) { sem_init(&workload.ready, 0); }
void serial_workload_control_release(void)
{
    if (!sem_signal(&workload.ready)) serial_write_all("[WORKLOAD_RX] FAIL release\n");
}

/* The leading newline is outside the control CRC. A final newline is optional
 * because serial_measurement_end appends the raw stream's length and CRC. */
static bool finish_record(char *line, size_t capacity, int n, bool newline)
{
    if (n < 2 || (size_t)n + 11u > capacity || line[0] != '\n') return false;
    uint32_t crc = tasktest_transport_crc32(line + 1, (uint32_t)n - 1u);
    int tail = ksnprintf(line + n, capacity - (size_t)n, " %08x%s", crc, newline ? "\n" : "");
    return tail == (newline ? 10 : 9);
}

static void reject_request(const char *reason)
{
    char line[112];
    ++workload.refused;
    int n = ksnprintf(line, sizeof(line), "\n@W1 X %016llx %s", U64(workload.session), reason);
    if (finish_record(line, sizeof(line), n, true)) serial_write_all(line);
    else workload.stopped = true;
}

static bool read_hex(const char *text, unsigned length, uint64_t *value)
{
    *value = 0;
    for (unsigned i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)text[i];
        unsigned digit;
        if (c >= '0' && c <= '9') digit = c - '0';
        else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10u;
        else return false;
        *value = (*value << 4) | digit;
    }
    return true;
}

static bool decode_request(const char *line, workload_request_t *out)
{
    uint64_t first, second, crc;
    if (strlen(line) != 64 || strncmp(line, "@W1 ", 4) ||
        line[36] != ' ' || line[53] != ' ' || line[55] != ' ' ||
        line[54] < '0' || line[54] > '3' ||
        !read_hex(line + 4, 16, &first) || !read_hex(line + 20, 16, &second) ||
        !(first | second) || !read_hex(line + 37, 16, &out->session) ||
        !read_hex(line + 56, 8, &crc) ||
        crc != tasktest_transport_crc32(line, 55)) return false;
    memcpy(out->id, line + 4, 32);
    out->id[32] = 0;
    out->crc = (uint32_t)crc;
    out->sequence = (unsigned)(line[54] - '0');
    return true;
}

static void execute_request(const workload_request_t *r)
{
    if (r->session != workload.session && (r->session || r->sequence)) {
        reject_request("SESSION");
        return;
    }
    char line[256];
    if (!r->sequence) {
        int n = ksnprintf(line, sizeof(line),
            "\n@W1 %c " CORRELATION " %016llx %04x %llu %llu %u %u %u %llu %llu %u",
            r->session ? 'S' : 'H', U64(workload.session), r->id, r->crc, 0u,
            U64(HOBBYOS_WORKLOAD_BUILD), (unsigned)workload.base, U64(workload.owner.id),
            U64(workload.owner.lifecycle_generation), g_cpu_count, workload.next,
            workload.completed, U64(workload.bytes), U64(workload.refused), (unsigned)workload.stopped);
        if (finish_record(line, sizeof(line), n, true)) {
            serial_write_all(line);
            /* The collector requests this correlated terminal state only
             * after receiving all three complete handler streams. */
            workload.finished = r->session && workload.next == 4 &&
                workload.completed == 3 && !workload.stopped;
#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
            if (workload.finished)
                memcpy(workload.terminal_request, r->id, sizeof(workload.terminal_request));
#endif
        } else workload.stopped = true;
        return;
    }
    if (workload.stopped || r->sequence != workload.next || workload.next > 3) {
        reject_request("ORDER");
        return;
    }
    task_handle_t before, after;
    bool owner = scheduler_current_task_handle(&before) &&
        before.id == workload.owner.id && before.lifecycle_generation == workload.owner.lifecycle_generation;
    if (!owner || !scheduler_current_context_can_block() || !runtime_ready_is_test_ready()) {
        workload.stopped = true;
        reject_request("OWNER");
        return;
    }
    int n = ksnprintf(line, sizeof(line), "\n@W1 A " CORRELATION " %s",
        U64(workload.session), r->id, r->crc, r->sequence, workload_commands[r->sequence - 1]);
    if (!finish_record(line, sizeof(line), n, true) || !serial_measurement_begin(line)) {
        workload.stopped = true;
        reject_request("STREAM");
        return;
    }
    /* Consume before dispatch. A repeated request never executes twice, even
     * after a failed handler. No receive/poll/wait is called across this call. */
    ++workload.next;
    int status = shell_execute_command_line_for_selftest(workload_commands[r->sequence - 1]);
    bool same = scheduler_current_task_handle(&after) &&
        after.id == before.id && after.lifecycle_generation == before.lifecycle_generation;
    ++workload.completed;
    n = ksnprintf(line, sizeof(line), "\n@W1 E " CORRELATION " %d %u",
        U64(workload.session), r->id, r->crc, r->sequence, status, (unsigned)same);
    bool closed = finish_record(line, sizeof(line), n, false) && serial_measurement_end(line);
    if (!closed || status || !same) workload.stopped = true;
}

static void receive_byte(uint8_t byte)
{
    ++workload.bytes;
    bool paired = workload_editor.cr && byte == '\n';
    workload_editor.cr = byte == '\r';
    if (paired) return;
    if (byte == '\r' || byte == '\n') {
        workload_editor.line[workload_editor.size] = 0;
        workload_request_t request = {0};
        if (workload_editor.damaged ||
            (workload_editor.size && !decode_request(workload_editor.line, &request)))
            reject_request("FRAME");
        else if (workload_editor.size) execute_request(&request);
        workload_editor.size = 0;
        workload_editor.damaged = false;
    } else if (byte < 32 || byte > 126 || workload_editor.size == 64) {
        workload_editor.damaged = true;
    } else if (!workload_editor.damaged) workload_editor.line[workload_editor.size++] = (char)byte;
}

void serial_workload_control_run(void)
{
    sem_wait(&workload.ready);
    if (!runtime_ready_is_test_ready() || !scheduler_current_task_handle(&workload.owner) ||
        !workload.owner.id || !workload.owner.lifecycle_generation ||
        !(workload.base = serial_workload_select(HOBBYOS_SERIAL_WORKLOAD_IO))) {
        serial_write_all("[WORKLOAD_RX] FAIL startup\n");
        return;
    }
    workload.session = clock_monotonic_ns() ^ (uint64_t)HOBBYOS_WORKLOAD_BUILD;
    if (!workload.session) workload.session = 1;
    workload.next = 1;
    char line[192];
    int n = ksnprintf(line, sizeof(line), "\n@W1 B %016llx %016llx %04x %llu %llu %u 1 0",
        U64(workload.session), U64(HOBBYOS_WORKLOAD_BUILD), (unsigned)workload.base,
        U64(workload.owner.id), U64(workload.owner.lifecycle_generation), g_cpu_count);
    if (!finish_record(line, sizeof(line), n, true)) return;
    serial_write_all(line);
    while (!workload.finished && !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE)) {
        for (unsigned i = 0; i < 16 && !workload.finished; ++i) {
            uint8_t byte;
            int count = serial_workload_read(&byte);
            if (count < 0) {
                serial_write_all("[WORKLOAD_RX] FAIL UART\n");
                return;
            }
            if (!count) break;
            receive_byte(byte);
        }
        if (!workload.finished) timer_sleep(1);
    }
}

#ifdef HOBBYOS_SERIAL_WORKLOAD_REBOOT
/* R1 is deliberately separate from W1. It cannot dispatch a shell command,
 * extend a workload, or run until the correlated terminal statistics exist.
 * The host must retain and replay those statistics before requesting reboot. */
static struct { char line[96]; unsigned size; bool damaged, cr; } restart_editor;

static bool restart_admitted(void)
{
    task_handle_t current;
    return workload.finished && workload.next == 4 && workload.completed == 3 &&
        !workload.stopped && !workload.restart_consumed && !workload.restart_disabled &&
        !__atomic_load_n(&g_panic_in_progress, __ATOMIC_ACQUIRE) &&
        runtime_ready_is_test_ready() && scheduler_current_context_can_block() &&
        scheduler_current_task_handle(&current) && current.id == workload.owner.id &&
        current.lifecycle_generation == workload.owner.lifecycle_generation;
}

static void restart_request(const char *line)
{
    uint64_t first, second, session, token_first, token_second, crc;
    /* @R1 <fresh nonce:32> <session:16> <final W1 request:32> <crc:8> */
    bool valid = strlen(line) == 95 && !strncmp(line, "@R1 ", 4) &&
        line[36] == ' ' && line[53] == ' ' && line[86] == ' ' &&
        read_hex(line + 4, 16, &first) && read_hex(line + 20, 16, &second) &&
        (first | second) && read_hex(line + 37, 16, &session) &&
        read_hex(line + 54, 16, &token_first) && read_hex(line + 70, 16, &token_second) &&
        read_hex(line + 87, 8, &crc) && crc == tasktest_transport_crc32(line, 86) &&
        session == workload.session && !strncmp(line + 54, workload.terminal_request, 32) &&
        strncmp(line + 4, workload.terminal_request, 32);
    if (!valid || !restart_admitted()) {
        serial_write_all("\n[R1] REFUSED request\n");
        return;
    }
    /* Consume before any acknowledgement or side effect. A returning reset
     * implementation cannot execute the same request a second time. */
    workload.restart_consumed = true;
    char reply[160], nonce[33];
    memcpy(nonce, line + 4, 32);
    nonce[32] = 0;
    int n = ksnprintf(reply, sizeof(reply), "\n@R1 A %016llx %s %08x",
                     U64(workload.session), nonce, (unsigned)crc);
    if (!finish_record(reply, sizeof(reply), n, true)) return;
    serial_write_all(reply);
    for (unsigned i = 0; i < 1000; ++i) {
        int idle = serial_workload_tx_idle();
        if (idle == 1) {
            power_restart();
            serial_write_all("\n[R1] FAIL reset_returned\n");
            return;
        }
        if (idle < 0) break;
        timer_sleep(1);
    }
    serial_write_all("\n[R1] FAIL tx_drain\n");
}

void serial_workload_control_poll_restart(void)
{
    if (!restart_admitted()) return;
    if (!workload.restart_announced) {
        char line[160];
        int n = ksnprintf(line, sizeof(line), "\n@R1 B %016llx %s %016llx",
                         U64(workload.session), workload.terminal_request,
                         U64(HOBBYOS_WORKLOAD_BUILD));
        if (!finish_record(line, sizeof(line), n, true)) {
            workload.restart_disabled = true;
            return;
        }
        serial_write_all(line);
        workload.restart_announced = true;
    }
    for (unsigned i = 0; i < 16 && restart_admitted(); ++i) {
        uint8_t byte;
        int count = serial_workload_read(&byte);
        if (count < 0) {
            workload.restart_disabled = true;
            serial_write_all("\n[R1] FAIL UART\n");
            return;
        }
        if (!count) break;
        bool paired = restart_editor.cr && byte == '\n';
        restart_editor.cr = byte == '\r';
        if (paired) continue;
        if (byte == '\r' || byte == '\n') {
            restart_editor.line[restart_editor.size] = 0;
            if (restart_editor.damaged) serial_write_all("\n[R1] REFUSED frame\n");
            else if (restart_editor.size) restart_request(restart_editor.line);
            restart_editor.size = 0;
            restart_editor.damaged = false;
        } else if (byte < 32 || byte > 126 || restart_editor.size == 95) {
            restart_editor.damaged = true;
        } else if (!restart_editor.damaged) {
            restart_editor.line[restart_editor.size++] = (char)byte;
        }
    }
}
#endif
