/* Actual reader, mailbox, UART and shell; real threads model semaphore sleep.
 * Scheduler snapshots are a seam, never a claim about physical scheduling. */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
static uint8_t host_inb(uint16_t port);
static void host_outb(uint16_t port, uint8_t value);
#include SERIAL_ACTUAL_SOURCE
#include "../kernel/src/shell/shell.c"
#include SERIAL_CONSOLE_ACTUAL_SOURCE

volatile int g_panic_in_progress;
static _Thread_local bool enabled = true;
static pthread_mutex_t uart = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool blocked;
static unsigned fault, calls, sleeps;
static unsigned tx_case, tx_polls, tx_sleeps;
static bool tx_armed;
static int handler_status;
static uint64_t model_ns;
static char wire[65536], incoming[8192];
static unsigned written, read_at, read_end;
static uint8_t registers[65536];

static void delay(void)
{
    struct timespec value = {.tv_nsec = 1000000};
    nanosleep(&value, NULL);
}
uint64_t clock_monotonic_ns(void) { return LOAD(model_ns); }
void timer_sleep(uint64_t ms)
{
    assert(enabled && ms == 1);
    if (tx_armed) {
        pthread_mutex_lock(&gate);
        assert(blocked && link.pause && serial_console_proof_context());
        pthread_mutex_unlock(&gate);
        ++tx_sleeps;
    }
    __atomic_add_fetch(&model_ns, fault ? 100000000 : 1000000, __ATOMIC_RELAXED);
    INC(sleeps);
    delay();
}
bool irq_is_enabled(void) { return enabled; }
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert(enabled && (lock == &g_serial_lock || lock == &g_shell_lock));
    if (lock == &g_serial_lock) pthread_mutex_lock(&uart);
    enabled = false;
    return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock, irq_flags_t flags)
{
    assert(!enabled && flags == 512);
    enabled = true;
    if (lock == &g_serial_lock) pthread_mutex_unlock(&uart);
}
static uint8_t host_inb(uint16_t port)
{
    if (port == 0x2fd) {
        if (tx_armed) {
            assert(enabled); /* Raw proof polling may not disable IRQs. */
            ++tx_polls;
            if (tx_case == 1 && !tx_sleeps) return 0;
            if (tx_case == 2) return 0;
            if (tx_case == 3 && tx_polls < UART_NORMAL_POLL_LIMIT) return 0;
            if (tx_case == 4) return 0xff;
        }
        return 32 | (read_at < read_end);
    }
    if (port == 0x2f8) { assert(read_at < read_end); return incoming[read_at++]; }
    return registers[port];
}
static void host_outb(uint16_t port, uint8_t value)
{
    registers[port] = value;
    if (port == 0x2f8) {
        if (tx_armed) assert(enabled);
        assert(written + 1 < sizeof(wire));
        wire[written++] = value;
        wire[written] = 0;
    }
}
int kvsnprintf(char *s, size_t n, const char *f, va_list a) { return vsnprintf(s,n,f,a); }
int ksnprintf(char *s, size_t n, const char *f, ...)
{ va_list a; va_start(a,f); int nout=vsnprintf(s,n,f,a); va_end(a); return nout; }
void kpanic(const char *message) { fprintf(stderr,"%s\n",message); __builtin_trap(); }
bool scheduler_current_context_can_block(void) { return enabled; }
bool scheduler_current_task_handle(task_handle_t *out) { *out=link.shell; return true; }
bool runtime_ready_is_test_ready(void) { return true; }
void sem_init(semaphore_t *s, int n) { s->count=n; }
bool sem_signal(semaphore_t *s)
{
    assert(enabled);
    pthread_mutex_lock(&gate);
    ++s->count;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&gate);
    return true;
}
void sem_wait(semaphore_t *s)
{
    assert(enabled);
    pthread_mutex_lock(&gate);
    while (!s->count) {
        if (s == &link.resume) blocked=true;
        pthread_cond_wait(&changed,&gate);
        if (s == &link.resume) blocked=false;
    }
    --s->count;
    pthread_mutex_unlock(&gate);
}
bool scheduler_snapshot_task_by_handle(task_handle_t handle, task_snapshot_t *out)
{
    assert(handle.id==43 && handle.lifecycle_generation==8 && enabled);
    pthread_mutex_lock(&gate);
    bool sleeping=blocked;
    *out=(task_snapshot_t){.state=TASK_BLOCKED,.wait_active=1,.wait_generation=9,
        .wait_kind=TASK_WAIT_SEMAPHORE,.wait_object_key=(uintptr_t)&link.resume,
        .queue_membership=TASK_QUEUE_WAIT,.wake_reason=TASK_WAKE_NONE};
    if (fault==1) out->on_cpu=1;
    if (fault==2) ++out->wait_object_key;
    if (fault==3) out->wait_generation=0;
    if (fault==4) out->wake_intent.stage=TASK_WAKE_INTENT_DEPARTURE;
    if (fault==5) out->wait_active=0;
    if (fault==6) out->state=TASK_READY;
    if (fault==7) out->exit_started=1;
    pthread_mutex_unlock(&gate);
    return sleeping;
}
input_route_state_t input_router_route_state(void) { return INPUT_ROUTE_DEFAULT; }
void console_begin_batch(void) {}
void console_end_batch(void) {}
void console_put_char(char c) { serial_console_capture(&c,1,false); }
void console_write(const char *s) { serial_console_capture(s,0,false); }
void console_status_set(const char *s) { (void)s; }
void console_set_color(uint32_t f,uint32_t b) { (void)f;(void)b; }
void console_draw_cursor(char c) { (void)c; }
void console_redraw_char(char c) { (void)c; }
void console_get_cursor(uint32_t *x,uint32_t *y) { *x=*y=0; }

static void enqueue(const char *s)
{
    pthread_mutex_lock(&uart);
    unsigned n=(unsigned)strlen(s);
    assert(n+read_end<sizeof(incoming));
    memcpy(incoming+read_end,s,n);
    read_end+=n;
    pthread_mutex_unlock(&uart);
}
static void frame(char *out,uint64_t session,unsigned seq,const char *command)
{
    char hex[512];
    unsigned n=(unsigned)strlen(command);
    for(unsigned i=0;i<n;++i) sprintf(hex+2*i,"%02x",(unsigned char)command[i]);
    int used=sprintf(out,"@2 0123456789abcdef0123456789abcdef %016llx %u %u %s",
                     U64(session),seq,n,hex);
    sprintf(out+used," %08x\r",tasktest_transport_crc32(out,used));
}
static int handler(int argc,char **argv)
{
    assert(argc==2 && !strcmp(argv[0],"irqlatency") && !strcmp(argv[1],"reference"));
    assert(serial_console_proof_context() && !output.active && !g_shell_active);
    pthread_mutex_lock(&gate);
    assert(blocked && link.pause);
    pthread_mutex_unlock(&gate);
    unsigned before=LOAD(link.bytes), before_sleeps=LOAD(sleeps);
    char request[640]; frame(request,link.session,0,"#"); enqueue(request);
    for (unsigned i=0;i<20;++i) delay();
    assert(LOAD(link.bytes)==before && LOAD(sleeps)==before_sleeps);
    tx_armed = tx_case != 0;
    bool sent = serial_proof_record("[CONTROL_TEST] raw proof\n",24);
    tx_armed = false;
    if (tx_case == 2 || tx_case == 4) {
        assert(!sent && g_serial_dead[0] && serial_proof_failure_mask()==1);
        assert(!g_serial_proof_session && !strstr(wire,"[CONTROL_TEST]"));
        assert(tx_polls==(tx_case==2 ? UART_NORMAL_POLL_LIMIT : 1));
        assert(tx_sleeps<=19 && (tx_case!=4 || !tx_sleeps));
        handler_status=1;
    } else {
        assert(sent);
        if (tx_case) assert(tx_sleeps>0 && tx_sleeps<=19);
        if (tx_case==3) assert(tx_polls==UART_NORMAL_POLL_LIMIT+23);
    }
    assert(!strstr(wire,"@H2 S "));
    ++calls;
    return handler_status;
}
const ShellCommand *shell_registry_find(const char *name)
{
    static const ShellCommand command={.name="irqlatency",.handler=handler};
    return !strcmp(name,"irqlatency") ? &command : NULL;
}
static void *receiver(void *unused) { reader(unused); return NULL; }
static bool seen(const char *word)
{
    pthread_mutex_lock(&uart);
    bool found=strstr(wire,word)!=NULL;
    pthread_mutex_unlock(&uart);
    return found;
}
static void until(bool (*predicate)(void))
{
    for(unsigned i=0;i<3000 && !predicate();++i) delay();
    assert(predicate());
}
static bool announced(void) { return seen("hobby> "); }
static bool pending(void) { return LOAD(link.pending); }
static bool stats(void) { return seen("@H2 S "); }
static bool duplicate(void) { return seen(" DUPLICATE "); }
static bool human_refused(void) { return seen("refused=FRAME_REQUIRED"); }
int main(int argc,char **argv)
{
    fault=argc>1?(unsigned)(argv[1][0]-'0'):0;
    handler_status=argc>2 && !strcmp(argv[2],"failed");
    if (argc>2 && !strcmp(argv[2],"tx-yield")) tx_case=1;
    if (argc>2 && !strcmp(argv[2],"tx-busy")) tx_case=2;
    if (argc>2 && !strcmp(argv[2],"tx-last")) tx_case=3;
    if (argc>2 && !strcmp(argv[2],"tx-absent")) tx_case=4;
    link.base=0x2f8;link.session=0x1234;link.next=1;link.enabled=true;
    link.shell=(task_handle_t){42,7};link.reader=(task_handle_t){43,8};
    g_serial_inited=1;g_serial_count=1;g_serial_ports[0]=0x2f8;
    selected_base=0x2f8;selected_index=0;g_shell_active=true;
    assert(!serial_proof_begin(1));
    serial_console_boot_init();serial_console_boot_complete();
    pthread_t thread;assert(!pthread_create(&thread,NULL,receiver,NULL));until(announced);
    enqueue("irqlatency reference\r");until(human_refused);
    assert(!link.pending && !calls);
    char request[640];frame(request,link.session,1,"irqlatency reference");
    enqueue(request);until(pending);serial_console_service();
    assert(!serial_console_proof_context() && !link.pause && !link.pending);
    if (fault) {
        assert(!calls && !seen("@H2 A ") && !seen("@H2 E ") && seen(" QUIESCE "));
        assert(link.next==1);
    } else if (tx_case==2 || tx_case==4) {
        assert(calls==1 && link.offline && link.lost && !seen("@H2 E ") && !seen("@H2 S "));
        assert(link.next==2 && handler_status==1);
    } else {
        until(stats);assert(calls==1 && link.next==2 && !output.lost && output.size==0);
        assert(strstr(wire,"@H2 A ") < strstr(wire,"@H2 Q "));
        assert(strstr(wire,"@H2 Q ") < strstr(wire,"[CONTROL_TEST]"));
        assert(strstr(wire,"[CONTROL_TEST]") < strstr(wire,"@H2 E "));
        assert(strstr(wire,"@H2 E ") < strstr(wire,"@H2 S "));
        enqueue(request);until(duplicate);assert(!link.pending && calls==1);
    }
    STORE(link.offline,true);assert(!pthread_join(thread,NULL));
    assert(!serial_proof_begin(2));
    printf("PASS fault=%u calls=%u status=%d\n",fault,calls,handler_status);
    fwrite(wire,1,written,stdout);
}
