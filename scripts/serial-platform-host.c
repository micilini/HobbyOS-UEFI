/* Hosted envelope, dispatch, modal routing and proof-admission controls.
 * Queue insertion, scheduler snapshots and command handlers are test seams. */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/core/input_router.c"
#include "../kernel/src/shell/shell.c"
#include "../kernel/src/shell/serial_console.c"

#define TOKEN "0123456789abcdef0123456789abcdef"
#define SESSION UINT64_C(0x1133557799aabbcc)
#define PAIR "taskmantest migration 1 23"
#define LIVE "taskmantest live load"
#define CHURN "taskmantest churn-start 512"
#define WAIT "taskmantest churn-status wait"
#define STOP "taskmantest churn-stop"

volatile int g_panic_in_progress;
static char wire[65536];
static unsigned written, calls, fault, releases;
static bool missing, returning_error, fail_tx;
static uint64_t now;
static const char *expected;
static const spinlock_t *held;

int kvsnprintf(char *s, size_t n, const char *f, va_list a) { return vsnprintf(s,n,f,a); }
int ksnprintf(char *s, size_t n, const char *f, ...)
{
    va_list a;
    va_start(a,f);
    int result = vsnprintf(s,n,f,a);
    va_end(a);
    return result;
}
void kpanic(const char *s) { fprintf(stderr,"%s\n",s); __builtin_trap(); }
bool irq_is_enabled(void) { return !held; }
irq_flags_t spin_lock_irqsave(spinlock_t *l)
{
    assert(!held && (l == &g_router.lock || l == &g_shell_lock));
    held = l;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *l, irq_flags_t f)
{
    assert(l == held && f == 512);
    held = NULL;
}
bool scheduler_current_context_can_block(void) { return !held; }
bool scheduler_current_task_handle(task_handle_t *out) { *out = link.shell; return true; }
uint64_t clock_monotonic_ns(void) { return now; }
void timer_sleep(uint64_t ms) { assert(!held && ms == 1); now += 100000000; }
bool sem_signal(semaphore_t *s)
{
#ifdef SERIAL_MIGRATION_CONTROL
    if (s == &link.resume) { ++releases; return true; }
#endif
    assert(s == &link.work);
    return true;
}
void console_begin_batch(void) {}
void console_end_batch(void) {}
void console_put_char(char c) { serial_console_capture(&c,1,false); }
void console_write(const char *s) { serial_console_capture(s,0,false); }
void console_status_set(const char *s) { (void)s; }
void console_set_color(uint32_t f, uint32_t b) { (void)f; (void)b; }
void console_draw_cursor(char c) { (void)c; }
void console_redraw_char(char c) { (void)c; }
void console_get_cursor(uint32_t *x, uint32_t *y) { *x = *y = 0; }

serial_tx_result_t serial_console_transmit(const char *data, unsigned n)
{
    assert(!held && n + written < sizeof(wire));
    if (fail_tx) return SERIAL_TX_TIMEOUT;
    memcpy(wire + written, data, n);
    written += n;
    wire[written] = 0;
    return SERIAL_TX_OK;
}
void serial_write_all(const char *s)
{
    assert(serial_console_transmit(s, (unsigned)strlen(s)) == SERIAL_TX_OK);
}

static void packet(char *out, uint64_t session, unsigned seq, const char *value, bool foreign)
{
    unsigned len = (unsigned)strlen(value);
    assert(len && len < 256);
    int n = sprintf(out, "@2 %s %016llx %u %u ",
                    foreign ? "1123456789abcdef0123456789abcdef" : TOKEN, U64(session), seq, len);
    for (unsigned i = 0; i < len; ++i)
        n += sprintf(out + n, "%02x", (unsigned char)value[i]);
    sprintf(out + n, " %08x\r", tasktest_transport_crc32(out,n));
}
static void feed(const char *s)
{
    while (*s) receive((serial_sample_t){.byte=(unsigned char)*s++});
}
static void request(unsigned seq, const char *s)
{
    char line[640];
    packet(line, *s == '?' ? 0 : SESSION, seq, s, false);
    feed(line);
}

#ifdef SERIAL_MIGRATION_CONTROL
bool scheduler_snapshot_task_by_handle(task_handle_t handle, task_snapshot_t *row)
{
    assert(!held && link.pause && handle.id == 43 && handle.lifecycle_generation == 8);
    *row = (task_snapshot_t){.state=TASK_BLOCKED, .wait_active=1, .wait_generation=9,
        .wait_kind=TASK_WAIT_SEMAPHORE, .wait_object_key=(uintptr_t)&link.resume,
        .queue_membership=TASK_QUEUE_WAIT, .wake_reason=TASK_WAKE_NONE};
    switch (fault) {
        case 1: row->on_cpu=1; break;
        case 2: ++row->wait_object_key; break;
        case 3: row->wait_generation=0; break;
        case 4: row->wake_intent.stage=TASK_WAKE_INTENT_DEPARTURE; break;
        case 5: row->wait_active=0; break;
        case 6: row->state=TASK_READY; break;
        case 7: row->exit_started=1; break;
        case 8: return false;
        case 9: row->queue_membership=TASK_QUEUE_NONE; break;
        case 10: row->wait_kind=TASK_WAIT_NONE; break;
    }
    return true;
}
#else
static unsigned keys, progress;
uint32_t taskmantest_churn_progress(void) { return progress; }
bool input_queue_snapshot(input_queue_t *q, input_queue_stats_t *out)
{
    assert(held == &g_router.lock && (q == &g_modal_queue || q == &g_default_queue));
    *out = (input_queue_stats_t){0};
    return true;
}
input_queue_push_result_t input_queue_push(input_queue_t *q, input_event_t ev,
        uint64_t gen, uint8_t dest, input_queue_entry_t *entry)
{
    assert(held == &g_router.lock && q == &g_modal_queue && !entry);
    assert(ev.type == INPUT_EVENT_CHAR && ev.value == 27 && ev.source == INPUT_SOURCE_SYNTHETIC);
    assert(gen == 20 && dest == INPUT_DEST_MODAL);
    if (fault == 4) return INPUT_QUEUE_PUSH_FULL;
    ++keys;
    return INPUT_QUEUE_PUSH_OK;
}

static void run_live(void)
{
    char line[640];
    g_router.state = INPUT_ROUTE_MODAL;
    g_router.generation = 20;
    assert(link.live && !link.live_route);
    packet(line, SESSION, 0, "!", fault == 1);
    if (fault == 2) request(0, "!");
    if (fault == 3) feed("@");
    serial_console_live_ready();
    assert(link.live_route == 20);
    if (fault == 5) ++g_router.generation;
    if (fault == 6) g_router.state = INPUT_ROUTE_DEFAULT;
    if (fault != 2) feed(line + (fault == 3));
    if (fault == 7) request(0, "!");
    assert(keys == (unsigned)(!fault || fault == 7));
    assert(!g_router.default_routed && g_router.modal_routed == keys);
    assert((strstr(wire,"@H2 K ") != NULL) == (keys != 0));
    g_router.state = INPUT_ROUTE_DEFAULT;
}
#endif

static int handler(int argc, char **argv)
{
    assert(argc >= 1 && argc <= 4 && !g_shell_active && !held && link.pending);
    char joined[256] = {0};
    for (int i=0; i<argc; ++i) {
        if (i) strcat(joined, " ");
        strcat(joined, argv[i]);
    }
    assert(!strcmp(joined, expected));
    ++calls;
    if (!strcmp(joined, "restart")) {
        assert(strstr(wire, "@H2 R ") && strstr(wire, " RESTART "));
        return 1; /* A reset that returns is a failure. */
    }
#ifdef SERIAL_MIGRATION_CONTROL
    if (!strcmp(joined, PAIR)) {
        assert(link.pause && !output.active && !releases);
        assert(strstr(wire, " H2_MIGRATION_CONTROL_V1 43 8 9 "));
        serial_write_all("[MIGRATION] BEGIN\n");
    }
#else
    if (!strcmp(joined, LIVE)) run_live();
    if (!strcmp(joined, "mem") && link.churn) progress += 16;
#endif
    console_write("payload");
    return returning_error ? 1 : 0;
}
const ShellCommand *shell_registry_find(const char *name)
{
    static ShellCommand cmd;
    if (missing) return NULL;
    cmd = (ShellCommand){.name=name, .handler=handler};
    return &cmd;
}

static void fresh(void)
{
    memset(&link,0,sizeof(link));
    memset(&editor,0,sizeof(editor));
    link.session=SESSION;
    link.base=0x2f8;
    link.next=1;
    link.enabled=true;
    link.shell=(task_handle_t){.id=15, .lifecycle_generation=9};
#ifdef SERIAL_MIGRATION_CONTROL
    link.reader=(task_handle_t){.id=43, .lifecycle_generation=8};
#else
    keys=0;
    progress=64;
#endif
    g_router=(input_router_state_t){.state=INPUT_ROUTE_DEFAULT, .generation=1};
    g_shell_active=true;
    shell_reset_buffer();
    calls=fault=releases=written=0;
    now=0;
    wire[0]=0;
    missing=returning_error=fail_tx=false;
}
static void execute(const char *s)
{
    unsigned before=calls;
    expected=s;
    request(link.next,s);
    assert(link.pending);
    serial_console_service();
    assert(!link.pending && g_shell_active && calls == before+1);
    assert(link.completed == calls && link.next == calls+1);
}
static void deny(const char *s)
{
    unsigned before=link.refused;
    request(link.next,s);
    serial_console_service();
    assert(!link.pending && link.refused == before+1 && link.completed == calls);
}

static void grammar(void)
{
    static const char *const bad[] = {
        " cpu", "CPU", "cpu ", "cpu topology", "cpu;diag", "cpu\t", "pci 1",
        "diag check", "usb", "usbdiag claim", "usbdiag ", "mem 1", "taskdiag  input",
        "help", "shutdown", "reboot", "reset", "restart now", "restart ",
        "taskmantest live", "taskmantest LIVE load", "taskmantest churn-start 0512",
        "taskmantest churn-start 513", "taskmantest churn-status", "taskmantest churn-stop 1",
        "taskmantest migration 00 2", "taskmantest migration 2 01", "taskmantest migration 1 +2",
        "taskmantest migration 0 -1", "taskmantest migration 0 23 ", "taskmantest migration 0 1 x",
        "taskmantest migration 2  3", "taskmantest migration 1 100",
        "taskmantest migration 123 8", "taskmantest migration 3", "taskmantest migration 1 ",
        "panic", "!", "?", "#"
    };
    fresh();
    for (unsigned i=0; i<sizeof(bad)/sizeof(bad[0]); ++i) deny(bad[i]);
    for (unsigned a=0; a<26; ++a) for (unsigned b=0; b<26; ++b) {
        char text[64];
        sprintf(text,"taskmantest migration %u %u",a,b);
#ifdef SERIAL_MIGRATION_CONTROL
        bool valid = a < 24 && b < 24 && a != b;
#else
        bool valid = false;
#endif
        assert(platform_operation(text) == (valid ? PLATFORM_MIGRATE : PLATFORM_DENY));
    }
#ifdef SERIAL_MIGRATION_CONTROL
    deny(CHURN); deny(WAIT); deny(STOP); deny(LIVE);
#else
    deny(PAIR); deny(WAIT); deny(STOP);
#endif
    missing=true;
    deny("cpu");
    assert(strstr(wire," UNAVAILABLE "));
    missing=false;
    feed("raw-unknown-text\r");
    assert(!strstr(wire,"raw-unknown-text") && !strstr(wire,"panic") && !calls);
    request(0,"!");
    assert(!calls && !link.pending);
}

static void transport(void)
{
    char line[640];
    fresh();
    packet(line,SESSION,1,"cpu",false);
    line[strlen(line)-2] ^= 1;
    feed(line);
    packet(line,SESSION+1,1,"cpu",false);
    feed(line);
    request(2,"cpu");
    assert(strstr(wire," CRC ") && strstr(wire," SESSION ") && strstr(wire," ORDER "));
    g_len=1;
    deny("mem");
    g_len=0;
    request(1,"cpu");
    assert(link.pending);
    request(1,"mem");
    assert(strstr(wire," BUSY "));
    expected="cpu";
    serial_console_service();
    request(1,"mem");
    assert(calls==1 && strstr(wire," DUPLICATE "));
    request(0,"#");
    deny("restart");
    fresh();
    fail_tx=true;
    request(1,"mem");
    serial_console_service();
    assert(!calls && link.offline && link.lost);
    fresh();
    deny("restart");
    fresh();
    returning_error=true;
    execute("cpu");
    request(0,"#");
    deny("restart");
    assert(link.failed);
    fresh();
    execute("mem");
    deny("restart");
}

static void sequence(void)
{
    fresh();
    assert(announce());
    request(0,"?");
    const char *profile="@H2 P 1133557799aabbcc 0000000012345678 " PLATFORM_PROFILE " ";
    assert(strstr(wire,profile) && strstr(strstr(wire,"@H2 H "),profile));
    for (unsigned i=0; i<6; ++i)
        execute((const char *[]){"cpu","pci","diag","usbdiag","taskdiag input","mem"}[i]);
#ifdef SERIAL_MIGRATION_CONTROL
    execute(PAIR);
    assert(releases == 1 && !link.pause && link.migrated);
    assert(strstr(wire,"@H2 Q ") < strstr(wire,"[MIGRATION] BEGIN"));
#else
    execute(LIVE);
    assert(!link.live && !link.live_route && strstr(wire," ESC 7 "));
    assert(strstr(strstr(wire,"@H2 K "),"@H2 E "));
    execute(CHURN);
    execute("mem");
    assert(strstr(wire,"[TASKMANTEST][CHURN_OVERLAP] before=64 after=80 rounds=512\n"));
    execute(WAIT);
    execute(STOP);
    assert(!link.churn);
#endif
    assert(!link.failed && !link.refused && !link.discarded && !link.lost);
    request(0,"#");
    char stats[96];
    sprintf(stats," 0 %llu 0 0 0 %u 0 ",U64(link.bytes),calls);
    assert(strstr(wire,stats) && link.restart_ready);
    execute("restart");
    assert(link.failed && !link.restart_ready && strstr(wire,"@H2 R "));
    fputs(wire,stdout);
}
int main(void)
{
    grammar();
    transport();
#ifdef SERIAL_MIGRATION_CONTROL
    fresh();
    execute("cpu");
    request(0,"#");
    deny("restart");
    fresh();
    execute(PAIR);
    deny(PAIR);
    for (unsigned i=1; i<=10; ++i) {
        fresh();
        fault=i;
        request(1,PAIR);
        serial_console_service();
        assert(!calls && !link.pause && releases==1 && strstr(wire," QUIESCE "));
    }
#else
    for (unsigned i=1; i<=7; ++i) {
        fresh();
        fault=i;
        execute(LIVE);
        assert(link.refused == 1 && !link.live && !link.live_route);
    }
    fresh();
    execute(CHURN);
    deny(CHURN);
    request(0,"#");
    deny("restart");
#endif
    sequence();
    return 0;
}
