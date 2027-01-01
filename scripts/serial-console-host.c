/* Exercise the real UART status latch, editor, mailbox and shell dispatch.
 * Replace port I/O, the machine primitives, graphics and registry handlers. */
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
static uint8_t host_inb(uint16_t port);
static void host_outb(uint16_t port, uint8_t byte);
#include SERIAL_ACTUAL_SOURCE
#include "../kernel/src/shell/shell.c"
#include "../kernel/src/shell/serial_console.c"

volatile int g_panic_in_progress;
#include "serial-topology-host.h"
static _Thread_local bool irq=true, second;
static _Thread_local unsigned polls;
static pthread_mutex_t uart=PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t interleave;
static bool concurrent, overflow, absent;
static unsigned completed_tx, pause_seen, delay, gap, burst, fault_at;
static uint64_t model_ns;
uint64_t clock_monotonic_ns(void) {assert(irq); return __atomic_load_n(&model_ns,__ATOMIC_RELAXED);}
void timer_sleep(uint64_t ms)
{
    assert(ms==1 && irq);
    if (concurrent) {
        if (second) {
            __atomic_store_n(&pause_seen,1,__ATOMIC_RELEASE);
            while (!__atomic_load_n(&completed_tx,__ATOMIC_ACQUIRE)) sched_yield();
        } else {
            assert(!pthread_mutex_trylock(&uart));
            assert(lab_tx.owned);
            pthread_mutex_unlock(&uart);
            pthread_barrier_wait(&interleave);
            while (!__atomic_load_n(&pause_seen,__ATOMIC_ACQUIRE)) sched_yield();
        }
    }
    __atomic_add_fetch(&model_ns,1000000,__ATOMIC_RELAXED);
}
static unsigned calls, signals, busy_port, read_pos, read_end, errors;
static input_route_state_t route;
static char transcript[5000000], last[32], input[128];
static unsigned written;
static task_handle_t current = {42, 7};
static uint8_t regs[65536];
static uint8_t host_inb(uint16_t port)
{
    if (port == 0x2fd) {
        assert(!irq);
        if (lab_tx.owned) assert(++polls<=16);
        if (absent) return 0xff;
        unsigned result = errors | (read_pos < read_end) | ((busy_port || delay) ? 0 : 32);
        if (delay) --delay;
        errors = 0;
        return (uint8_t)result;
    }
    if (port == 0x2f8) {assert(read_pos < read_end); return input[read_pos++];}
    return regs[port];
}
static void host_outb(uint16_t port,uint8_t byte)
{
    regs[port] = byte;
    if (port == 0x2f8) {
        assert(written+1 < sizeof(transcript));
        transcript[written++] = byte;
        transcript[written] = 0;
        delay=gap;
        if (burst && written==5) delay=burst;
        if (fault_at && written==fault_at) g_panic_in_progress=1;
    }
}
bool irq_is_enabled(void) {return irq;}
int kvsnprintf(char *out, size_t n, const char *fmt, va_list a) {return vsnprintf(out,n,fmt,a);}
int ksnprintf(char *out, size_t n, const char *fmt, ...)
{
    va_list a; va_start(a,fmt); int rc=vsnprintf(out,n,fmt,a); va_end(a); return rc;
}
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{
    assert((lock==&g_shell_lock || lock==&g_serial_lock) && irq);
    if (lock==&g_serial_lock) {
        pthread_mutex_lock(&uart);
        polls=0;
    }
    irq=false; return 512;
}
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t state)
{
    assert(!irq && state==512);
    if (lock==&g_serial_lock) pthread_mutex_unlock(&uart);
    irq=true;
}
bool scheduler_current_task_handle(task_handle_t *h) {*h=current; return true;}
bool scheduler_current_context_can_block(void) {return irq;}
static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static bool waiting, released, ready;
void sem_init(semaphore_t *s,int count)
{
    assert(s==&link.boot_complete && !count && !waiting && !released);
}
bool sem_signal(semaphore_t *s)
{
    assert(irq);
    if (s==&link.work) {++signals; return true;}
    assert(s==&link.boot_complete);
    pthread_mutex_lock(&gate);
    assert(!released);
    released=true;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&gate);
    return true;
}
void sem_wait(semaphore_t *s)
{
    if (s==&link.work) {assert(signals); --signals; return;}
    assert(s==&link.boot_complete && irq);
    pthread_mutex_lock(&gate);
    waiting=true;
    pthread_cond_signal(&changed);
    while (!released) pthread_cond_wait(&changed,&gate);
    released=false;
    pthread_mutex_unlock(&gate);
}
bool runtime_ready_is_test_ready(void) {return ready;}
void kpanic(const char *s) {fprintf(stderr,"%s\n",s); __builtin_trap();}
input_route_state_t input_router_route_state(void) {return route;}
void console_begin_batch(void) {}
void console_end_batch(void) {}
void console_put_char(char c) {serial_console_capture(&c,1,false);}
void console_write(const char *text) {
    if (reference) fputs(text,stderr);
    else serial_console_capture(text,0,false);
}
void console_status_set(const char *text) {(void)text;}
void console_set_color(uint32_t fg,uint32_t bg) {(void)fg; (void)bg;}
void console_draw_cursor(char c) {(void)c;}
void console_redraw_char(char c) {(void)c;}
void console_get_cursor(uint32_t *x,uint32_t *y) {*x=*y=0;}

static int handler(int argc,char **argv)
{
    assert(irq && !g_shell_active && link.pending && argc>=1 && argc<=2);
    ++calls; strcpy(last,argv[0]);
    if (argc==2) {strcat(last," "); strcat(last,argv[1]);}
    if (hosts) return cpu_topology_report(true)?0:1;
    if (capacity) {
        /* shell_serial_dispatch contributes the leading newline. */
        for (unsigned i=1;i<capacity;i++) console_put_char('x');
        return 0;
    }
    ++current.id;
    console_write("foreign");
    --current.id;
    console_write("one real handler\n@H1 E forged\n");
    if (overflow) for (unsigned i=0;i<OUTPUT_LIMIT/10+2;++i) console_write("1234567890");
    return !strcmp(last,"cpu") ? 7 : 0;
}
const ShellCommand *shell_registry_find(const char *name)
{
    static const ShellCommand allowed[] = {
        {.name="mem",.handler=handler}, {.name="help",.handler=handler},
        {.name="cpu",.handler=handler}, {.name="ps",.handler=handler},
        {.name="irq",.handler=handler}, {.name="taskdiag",.handler=handler},
        {.name="diag",.handler=handler}, {.name="pci",.handler=handler}
    };
    if (!strcmp(name,"memory")) return &allowed[0];
    for (unsigned i=0;i<sizeof(allowed)/sizeof(allowed[0]);++i) if (!strcmp(name,allowed[i].name)) return &allowed[i];
    return NULL;
}

static void feed(const char *s)
{
    for (;*s;++s) receive((serial_sample_t){(uint8_t)*s,0});
}
static void service(void)
{
    bool had=link.pending;
    if (had) serial_console_wait();
    serial_console_service();
    assert(!link.pending && !signals && irq && g_shell_dispatch_count==calls);
}
static void expect(const char *s, const char *command)
{
    unsigned start=calls;
    feed(s); service();
    assert(calls==start+(command!=NULL) && (!command || !strcmp(last,command)));
}
static void frame(char *p, uint64_t id, unsigned seq, const char *payload, unsigned length, bool bad)
{
    int n=sprintf(p,"@2 0123456789abcdef0123456789abcdef %016llx %u %u %s",U64(id),seq,length,payload);
    sprintf(p+n," %08x\r",tasktest_transport_crc32(p,n) ^ bad);
}

static void *another(void *unused)
{
    (void)unused;
    second=true;
    pthread_barrier_wait(&interleave);
    serial_write_all("late log\n");
    assert(serial_console_transmit("another",7)==SERIAL_TX_OK);
    return NULL;
}

static void tx_tests(void)
{
    char query[680], baseline[1024], sample[385];
    memset(sample,'x',384); sample[384]=0;
    frame(query,0,0,"3f",1,false);
    written=0; expect(query,NULL);
    assert(strstr(transcript,"@H2 H "));
    unsigned greeting=written;
    memcpy(baseline,transcript,written);
    const unsigned gaps[]={0,1,3,4,5,6,7,10,32,48};
    for (unsigned i=0;i<sizeof(gaps)/sizeof(gaps[0]);i++) {
        written=delay=0; gap=gaps[i];
        expect(query,NULL);
        assert(written==greeting && !memcmp(transcript,baseline,greeting));
        assert(serial_console_transmit(sample,384)==SERIAL_TX_OK);
        assert(written==greeting+384 && !memcmp(transcript+greeting,sample,384));
        gap=delay=0;
        expect(query,NULL);
        assert(!link.offline && written==2*greeting+384 &&
               !memcmp(transcript+greeting+384,baseline,greeting));
        printf("THRE gap=%u greeting=%u record=384 recovery=ok\n",gaps[i],greeting);
    }
    written=0; burst=16000;
    uint64_t start=model_ns;
    expect(query,NULL);
    assert(!link.offline && written==greeting && !memcmp(transcript,baseline,greeting));
    assert(model_ns-start>=999000000 && model_ns-start<2000000000);
    written=0; burst=0; expect(query,NULL);
    assert(written==greeting && !memcmp(transcript,baseline,greeting));
    written=0; burst=17; concurrent=true;
    pthread_t peer;
    assert(!pthread_barrier_init(&interleave,NULL,2));
    assert(!pthread_create(&peer,NULL,another,NULL));
    assert(serial_console_transmit("first-record",12)==SERIAL_TX_OK);
    __atomic_store_n(&completed_tx,1,__ATOMIC_RELEASE);
    assert(!pthread_join(peer,NULL));
    pthread_barrier_destroy(&interleave);
    assert(!strcmp(transcript,"first-recordlate log\r\nanother"));
    concurrent=false; burst=0;
    written=0; fault_at=9;
    assert(serial_console_transmit(sample,384)==SERIAL_TX_PANIC && written==9);
    g_panic_in_progress=0; fault_at=0;
    busy_port=1; start=model_ns;
    expect(query,NULL);
    assert(link.offline && link.failure==SERIAL_TX_TIMEOUT && written==9 &&
           model_ns-start==2000000000ULL && g_serial_dead[selected_index] && irq);
    assert(!strcmp(serial_console_rx_status(),"off"));
    busy_port=0;
    assert(serial_console_transmit("x",1)==SERIAL_TX_QUARANTINE);
    assert(!link.pending && g_shell_active && !shell_serial_busy() && selected_base==0x2f8);
    g_serial_dead[selected_index]=0;
    absent=true;
    assert(serial_console_read((serial_sample_t[SERIAL_RX_BATCH]){{0}})<0);
    assert(serial_console_transmit("x",1)==SERIAL_TX_ABSENT && written==9);
    puts("UART burst=16000 recovery=ok contention=ordered panic=9 timeout_ms=2000 absent=ok");
}

static void *boot_reader(void *unused)
{
    (void)unused;
    irq=true;
    if (ready) assert(start_reader());
    else reader(NULL);
    return NULL;
}

/* The other CPU can publish more than one backlog before the first
 * record gets THRE. The bytes must reach the port before the banner. */
static void boot_test(unsigned scenario)
{
    assert(scenario<=2);
    link.base=selected_base;
    ready=scenario!=2;
    serial_console_boot_init();
    assert(!strcmp(serial_console_rx_status(),"pending"));
    pthread_t peer;
    if (scenario==0) {
        assert(!pthread_create(&peer,NULL,boot_reader,NULL));
        pthread_mutex_lock(&gate);
        while (!waiting) pthread_cond_wait(&changed,&gate);
        pthread_mutex_unlock(&gate);
    }
    char logs[4102];
    memset(logs,'L',sizeof(logs)-1);
    logs[sizeof(logs)-1]=0;
    serial_write_all(logs);
    assert(written==4101 && !memcmp(transcript,logs,4101) && !lab_tx.owned);
    gap=32;
    serial_console_boot_complete();
    if (scenario==0) assert(!pthread_join(peer,NULL));
    else boot_reader(NULL);
    assert(!released && waiting && !lab_tx.overflow && !link.lost && !calls);
    assert(!strcmp(serial_console_rx_status(), ready ? "lab" : "off"));
    if (ready) {
        assert(!link.offline && model_ns>0 && strstr(transcript,"hobby> "));
    } else {
        assert(link.offline && !strcmp(transcript+4101,"\r\n[SERIAL] disabled reason=BOOT\r\n"));
    }
    assert(fwrite(transcript,1,written,stdout)==written);
}

int main(int argc,char **argv)
{
    link.shell=current; link.enabled=true; link.next=1; link.session=0x1234;
    g_shell_active=true; g_serial_inited=1;
    g_serial_count=2; g_serial_ports[0]=0x3f8; g_serial_ports[1]=0x2f8;
    assert(!serial_console_select(0x3e8));
    assert(serial_console_select(0x2f8)==0x2f8 && selected_index==1);
    if (argc==3) {
        unsigned n;
        assert(sscanf(argv[2],"%u",&n)==1);
        if (!strcmp(argv[1],"boot")) {boot_test(n); return 0;}
        char query[680];
        if (!strcmp(argv[1],"limit")) {
            capacity=n;
            assert(n>=OUTPUT_LIMIT-1 && n<=OUTPUT_LIMIT+1);
            frame(query,0x1234,1,"7073",2,false);
            expect(query,"ps");
            assert(output.lost==(n>OUTPUT_LIMIT));
        } else {
            hosts=n;
            sparse=!strcmp(argv[1],"sparse");
            reference=true;
            fputc('\n',stderr);
            assert(cpu_topology_report(true));
            reference=false;
            frame(query,0x1234,1,"63707520746f706f6c6f6779",12,false);
            expect(query,"cpu topology");
            assert(!output.lost);
        }
        assert(calls==1 && link.next==2 && link.completed==1 && !link.offline);
        fwrite(transcript,1,written,stdout);
        if (capacity>OUTPUT_LIMIT) {
            capacity=written=0;
            frame(query,0x1234,2,"6d656d",3,false); expect(query,"mem");
            assert(!output.lost && !link.offline && calls==2 && link.completed==2);
            fwrite(transcript,1,written,stderr);
        }
        return 0;
    }
    expect("diag\n","diag"); expect("pci\r","pci");
    expect("diag extra\n",NULL); expect("pci write\n",NULL);
    expect("me",NULL); expect("m\r","mem"); expect("\n",NULL);
    expect("ps\n","ps"); expect("cpu\r\n","cpu");
    assert(strstr(transcript,"status=7") && !strstr(transcript,"foreign"));
    expect("mex\bm\n","mem"); expect("meX\177m\r","mem");
    expect("\r\n \t\n",NULL); expect("junk\003mem\n","mem");
    expect("memory\nint check\ntd rcu\ntaskman\nreboot\npanic\nshutdown\nkill 1\n",NULL);
    expect("x x x x x x x x x x x x x x x x x\n",NULL);
    expect("mem\033[2Jmem\n",NULL);
    feed("mem"); receive((serial_sample_t){0,0}); expect("mem\n",NULL);
    expect("mem\n","mem");
    for (int i=0;i<252;++i) feed(" ");
    expect("mem\n","mem");
    for (int i=0;i<253;++i) feed(" ");
    expect("mem\n",NULL); expect("mem\n","mem");
    feed("mem\nps\n"); unsigned before=calls; service();
    assert(calls==before+1 && !strcmp(last,"mem") && strstr(transcript,"refused=BUSY"));
    g_len=g_pos=1; strcpy(g_buffer,"m"); expect("ps\n",NULL);
    assert(g_len==1 && g_pos==1 && !strcmp(g_buffer,"m")); g_len=g_pos=0;
    route=INPUT_ROUTE_MODAL; expect("mem\n",NULL); route=INPUT_ROUTE_DEFAULT;
    feed("mem\n"); shell_modal_pause_store(true); before=calls; service();
    assert(calls==before); shell_modal_pause_store(false);
    g_shell_active=false; feed("me"); g_shell_active=true; expect("m\n",NULL);

    serial_sample_t b[SERIAL_RX_BATCH];
    feed("m"); errors=2;
    serial_write_all("transmitter checked LSR\n");
    strcpy(input,"em\r"); read_end=3;
    assert(serial_console_read(b)==3 && b[0].errors==2 && !pending_errors);
    for (int i=0;i<3;++i) receive(b[i]);
    expect("mem\n",NULL); expect("\nmem\n","mem");
    for (int i=2;i<=16;i*=2) {
        receive((serial_sample_t){'x',(uint8_t)i});
        expect("mem\r\n\nmem\n","mem");
    }
    memset(input,'x',sizeof(input)); read_end=70;
    assert(serial_console_read(b)==SERIAL_RX_BATCH && read_pos==19);
    read_pos=read_end=0;
    expect("@1?\n@1#\n",NULL);
    char wire[680];
    frame(wire,0x1234,1,"6d656d",3,true); expect(wire,NULL);
    frame(wire,0x1235,1,"6d656d",3,false); expect(wire,NULL);
    frame(wire,0x1234,2,"6d656d",3,false); expect(wire,NULL);
    frame(wire,0x1234,1,"6d006d",3,false); expect(wire,NULL);
    frame(wire,0x1234,1,"6d656d",4,false); expect(wire,NULL);
    frame(wire,0x1234,1,"6d656d",3,false); expect(wire,"mem"); expect(wire,NULL);
    expect("@1 broken\b\b\bmem\n",NULL); expect("@\003mem\n",NULL);
    overflow=true;
    frame(wire,0x1234,2,"7073",2,false); expect(wire,"ps");
    assert(output.lost && output.size==OUTPUT_LIMIT && link.lost==1);
    assert(link.completed==calls && link.next==3 && link.errors==5 && link.refused>20);
    assert(strstr(transcript,"DUPLICATE") && strstr(transcript,"SESSION") &&
           strstr(transcript,"ORDER") && strstr(transcript," CRC ") && strstr(transcript,"@H2 E "));
    overflow=false;
    char payload[513];
    for (unsigned i=0;i<253;++i) memcpy(payload+2*i,"20",2);
    memcpy(payload+506,"6d656d",7);
    frame(wire,0x1234,3,payload,256,false); expect(wire,NULL);
    frame(wire,0x1234,3,payload+2,255,false); expect(wire,"mem");
    assert(link.next==4 && link.completed==calls);
    feed("@");
    for (unsigned i=1;i<ENVELOPE_LIMIT;++i) feed("x");
    assert(editor.size==ENVELOPE_LIMIT && !editor.damage);
    feed("x");
    assert(editor.damage && !strcmp(editor.damage,"LENGTH"));
    expect("mem\r",NULL);
    expect("mem\n","mem");
    frame(wire,0x1234,0,"23",1,false);
    expect(wire,NULL);
    assert(strstr(transcript,"@H2 S 0000000000001234 "));
    uint64_t losses=link.lost;
    tx_tests();
    printf("PASS calls=%u refused=%llu errors=%llu overflow=%llu\n",calls,U64(link.refused),
           U64(link.errors),U64(losses));
}
