/* Exercise the kernel reporter and formatter with controlled observation
 * points. No dynamic or device operation is linked into this fixture. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifndef REPORT_UNIT
#define REPORT_UNIT "../kernel/src/core/diagnostics.c"
#endif
#include REPORT_UNIT

static char tx[8192], screen[8192], framed[8192];
static boot_error_snapshot_t previous = {.status=BOOT_ERROR_ABSENT};
static xhci_diagnostic_t controllers[XHCI_CONTROLLER_LIMIT];
static pci_summary_t inventory = {.status="COMPLETE", .functions=7};
static unsigned ps2, usb=1, blocked=XHCI_CONTROLLER_LIMIT;
static bool pci_present=true, pmm_busy, nested, lab;

static void append(char *sink, const char *line)
{
    assert(strlen(sink)+strlen(line)<sizeof(tx));
    strcat(sink,line);
}
void serial_write_all(const char *s)
{
    append(tx,s);
    if (nested) {
        nested=false;
        assert(cmd_diag(1,NULL)==1);
    }
}
void console_write(const char *s) { append(screen,s); }
const char *serial_console_rx_status(void) { return lab ? "lab" : "off"; }
void serial_console_capture(const char *s,unsigned n,bool log)
{
    assert(!log && n==strlen(s));
    if (lab) append(framed,s);
}
bool pci_inventory_summary(pci_summary_t *out) { *out=inventory; return pci_present; }
bool keyboard_diagnostics_snapshot(keyboard_diagnostics_t *out) { out->ps2_events=ps2; return true; }
unsigned keyboard_usb_connected(void) { return usb; }
bool xhci_diagnostic_snapshot(unsigned n,xhci_diagnostic_t *d)
{
    assert(n<XHCI_CONTROLLER_LIMIT);
    if (n==blocked) return false;
    *d=controllers[n];
    return true;
}
const boot_error_snapshot_t *boot_error_snapshot(void) { return &previous; }
const char *boot_error_status_name(boot_error_status_t s)
{
    switch (s) {
    case BOOT_ERROR_ABSENT: return "absent";
    case BOOT_ERROR_VALID: return "valid";
    case BOOT_ERROR_TRUNCATED: return "truncated";
    default: assert(0);
    }
}
const char *boot_error_reason_name(boot_error_reason_t r)
{
    return r==BOOT_ERROR_ENTRY_LENGTH ? "entry_length" : "none";
}
uint64_t pmm_get_total_memory(void) { return UINT64_C(68719476736); }
bool pmm_try_global_free_bytes(uint64_t *out)
{
    if (pmm_busy) return false;
    *out=UINT64_C(32768);
    return true;
}
uint32_t smp_online_cpu_count(void) { return 24; }
uint32_t smp_failed_cpu_count(void) { return 0; }
static void reset_output(void) { tx[0]=screen[0]=framed[0]=0; }
static void complete(void)
{
    const char *tail=strstr(tx,"[DIAG][END] status=complete\n");
    assert(tail && !strcmp(tail,"[DIAG][END] status=complete\n"));
    assert(strstr(tx,"[DIAG][CPU] online=24 failed=0\n"));
    assert(!in_use);
}
static void ordinary(void)
{
    assert(cmd_diag(2,NULL)==64 && !*tx);
    assert(cmd_diag(1,NULL)==1 && !strcmp(tx,"[DIAG][END] status=not-ready\n"));
    reset_output();
    diagnostics_boot_publish(true,true);
    diagnostics_boot_publish(false,false);
    assert(!*tx && !*screen);
    assert(!cmd_diag(1,NULL));
    assert(!strcmp(tx,screen));
    assert(strstr(tx,"mode=normal reason=none video=1 ps2=0 usb=1 rx=off"));
    assert(strstr(tx,"global_free=32768 cached=excluded"));
    assert(strstr(tx,"source=current cause=unknown"));
    assert(strstr(tx,"type=xhci state=unbound"));
}
static void previous_error(bool truncated)
{
    previous.status=truncated ? BOOT_ERROR_TRUNCATED : BOOT_ERROR_VALID;
    previous.entries=!truncated;
    if (truncated) previous.reason=BOOT_ERROR_ENTRY_LENGTH;
    diagnostics_boot_publish(true,true);
    assert(!*screen);
    assert(strstr(tx,"mode=normal reason=none"));
    assert(strstr(tx,"source=current cause=unknown"));
    if (truncated) assert(strstr(tx,"source=firmware status=truncated reason=entry_length entries=0"));
    else assert(strstr(tx,"source=firmware status=valid reason=none entries=1"));
}
static void driver_error(void)
{
    controllers[0]=(xhci_diagnostic_t){.owner=71,.generation=8,.error=2,.failure_generation=6,
        .failure_ns=735,.state="ready",.failure="timeout",.step="halt",.available=true};
    controllers[1]=(xhci_diagnostic_t){.owner=29,.generation=3,.error=1,.failure_generation=3,
        .failure_ns=741,.state="stopped",.failure="driver",.step="reset"};
    diagnostics_boot_publish(true,true);
    assert(strstr(tx,"mode=limited reason=driver-unavailable"));
    assert(strstr(tx,"source=current owner=29 generation=3 failure=driver step=reset error=1"));
    assert(strstr(tx,"hc=0 owner=71 generation=8 state=ready available=1"));
    assert(strstr(tx,"hc=1 owner=29 generation=3 state=stopped available=0"));
    reset_output();
    controllers[1].available=true;
    controllers[1].state="ready";
    controllers[1].generation=4;
    assert(!cmd_diag(1,NULL));
    assert(strstr(tx,"mode=normal reason=none"));
    assert(strstr(tx,"owner=29 generation=3 failure=driver"));
    assert(strstr(tx,"owner=29 generation=4 state=ready"));
}
int main(int argc,char **argv)
{
    assert(argc==2);
    const char *name=argv[1];
    if (!strcmp(name,"normal")) ordinary();
    else if (!strcmp(name,"valid")) previous_error(false);
    else if (!strcmp(name,"truncated")) previous_error(true);
    else if (!strcmp(name,"driver")) driver_error();
    else if (!strcmp(name,"display")) {
        lab=true;
        diagnostics_boot_publish(true,false);
        assert(strstr(tx,"reason=text-unavailable video=0 ps2=0 usb=1 rx=lab"));
        reset_output();
        assert(!cmd_diag(1,NULL));
        assert(!*screen && !strcmp(tx,framed));
    } else if (!strcmp(name,"keyboard")) {
        usb=0;
        diagnostics_boot_publish(true,true);
        assert(strstr(tx,"mode=limited reason=input-unconfirmed"));
        ps2=1;
        reset_output();
        assert(!cmd_diag(1,NULL));
        assert(strstr(tx,"mode=normal reason=none video=1 ps2=1 usb=0"));
    } else if (!strcmp(name,"busy")) {
        blocked=1;
        pmm_busy=true;
        diagnostics_boot_publish(true,true);
        assert(strstr(tx,"mode=limited reason=driver-busy"));
        assert(strstr(tx,"hc=1 state=busy"));
        assert(!strstr(tx,"unbound"));
        assert(strstr(tx,"total=68719476736 global_free=busy cached=excluded"));
    } else if (!strcmp(name,"incomplete") || !strcmp(name,"tie")) {
        bool changing=!strcmp(name,"incomplete");
        controllers[0]=(xhci_diagnostic_t){.owner=1,.generation=2,.failure_generation=1,
            .failure_ns=100,.state="stopped",.failure="timeout",.step="halt"};
        controllers[1]=controllers[0];
        controllers[1].owner=2;
        if (changing) blocked=1;
        diagnostics_boot_publish(true,true);
        assert(!strstr(tx,"[DIAG][LAST] source=current owner="));
        if (changing) assert(strstr(tx,"cause=unknown reason=driver-busy"));
        else assert(strstr(tx,"cause=unknown reason=equal-timestamps"));
    } else if (!strcmp(name,"runtime")) {
        lab=true;
        pci_present=false;
        diagnostics_boot_publish(false,false);
        assert(strstr(tx,"reason=runtime-incomplete video=0 ps2=0 usb=1 rx=off"));
        assert(strstr(tx,"[DIAG][PCI] status=unavailable"));
    } else if (!strcmp(name,"pci")) {
        inventory.omitted=3;
        diagnostics_boot_publish(true,true);
        assert(strstr(tx,"reason=pci-incomplete"));
        assert(strstr(tx,"omitted=3 errors=0"));
    } else if (!strcmp(name,"reentry")) {
        diagnostics_boot_publish(true,true);
        nested=true;
        assert(!cmd_diag(1,NULL) && !nested);
        assert(strstr(tx,"status=busy\n"));
        complete();
        reset_output();
        assert(!cmd_diag(1,NULL) && !strstr(tx,"busy"));
    } else if (!strcmp(name,"format")) {
        static char big[400];
        memset(big,'X',sizeof(big)-1);
        inventory.status=big;
        diagnostics_boot_publish(true,true);
        assert(cmd_diag(1,NULL)==1 && !in_use);
        assert(!strstr(tx,"XXXX") && strstr(tx,"[DIAG][END] status=format-error\n"));
        inventory.status="COMPLETE";
        reset_output();
        assert(!cmd_diag(1,NULL));
    } else assert(0);
    complete();
    printf("DIAGNOSTICS case=%s PASS\n",name);
}
