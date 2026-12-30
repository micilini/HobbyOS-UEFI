#include "cmd_clockdiag.h"
#include "../../core/tsc_clocksource.h"
#include "../../core/idt.h"
#include "../../core/panic.h"
#include "../../smp/cpu_local.h"
#include "../../drivers/serial.h"
#include "../../libc/string.h"

static void emit_point(const tsc_reference_t *p, unsigned index, unsigned result)
{
    char line[512];
    ksnprintf(line,sizeof(line),"[TSC_RUNTIME_POINT] version=1 index=%u result=%u before=%llu after=%llu ticks=%llu ns=%llu period=%llu mode=%u retries=%u valid=%u\n",
        index,result,(unsigned long long)p->before,(unsigned long long)p->after,
        (unsigned long long)p->ticks,(unsigned long long)p->ns,(unsigned long long)p->period_fs,
        p->mode,p->retries,p->valid);
    serial_write_all(line);
}

int cmd_clockdiag(int argc, char **argv)
{
    const char *name=argc>1 ? argv[1] : "check";
    uint32_t kind=!strcmp(name,"counter-regression") ? 1 : !strcmp(name,"configuration") ? 2 :
                  !strcmp(name,"recursive") ? 3 : !strcmp(name,"reference-drift") ? 4 : 0;
    if (kind) panic_config(PANIC_ACTION_HALT,0);
    else if (strcmp(name,"check")) return 1;
    tsc_diagnostic_t snapshot;
    uint64_t flags=irq_save();cpu_slot_t slot;
    if (!cpu_local_current_slot(&slot)) {irq_restore(flags);return 1;}
    clocksource_id_t provider=clocksource_current();uint64_t epoch=clocksource_epoch();
    if (kind) {
        char line[256];
        ksnprintf(line,sizeof(line),"[TSC_FAULT_ARM] version=1 kind=%u cpu=%u source=%u epoch=%llu\n",
            kind,slot,provider,(unsigned long long)epoch);
        serial_write_all(line);
        uint32_t reason=0;bool passed=tsc_clocksource_fault(slot,kind,&reason,&snapshot);
        ksnprintf(line,sizeof(line),"[TSC_FAULT] version=1 kind=%u cpu=%u before_source=%u source=%u epoch=%llu reason=%u unchanged=%u permanent=%u\n",
            kind,slot,provider,clocksource_current(),(unsigned long long)clocksource_epoch(),reason,passed,passed);
        serial_write_all(line);
        if (passed && kind==4) {
            emit_point(&snapshot.previous,0,0);
            for (unsigned i=0;i<snapshot.count;++i)
                emit_point(&snapshot.references[i],i+1,snapshot.result[i]);
        }
        kpanic(passed ? "TSC: controlled provider failure" : "TSC: fixture did not prove rejection");
    }
    bool valid=provider==CLOCKSOURCE_TSC ? tsc_clocksource_diagnostic(slot,&snapshot) :
               (provider==CLOCKSOURCE_HPET || provider==CLOCKSOURCE_KVM);
    irq_restore(flags);
    char line[512];
    ksnprintf(line,sizeof(line),"[TSC_RUNTIME] version=1 cpu=%u source=%u epoch=%llu valid=%u native=%u\n",
        slot,provider,(unsigned long long)epoch,valid,provider==CLOCKSOURCE_TSC);
    serial_write_all(line);
    if (!valid || provider!=CLOCKSOURCE_TSC) return valid ? 0 : 1;
    ksnprintf(line,sizeof(line),"[TSC_RUNTIME_STATE] version=1 cpu=%u apic=%u counter=%llu ns=%llu reads=%llu windows=%llu reference_ns=%llu points=%u\n",
        snapshot.sample.cpu,snapshot.apic,(unsigned long long)snapshot.sample.counter,
        (unsigned long long)snapshot.sample.ns,(unsigned long long)snapshot.reads,
        (unsigned long long)snapshot.windows,(unsigned long long)snapshot.last_reference_ns,snapshot.count);
    serial_write_all(line);
    if (snapshot.count) emit_point(&snapshot.previous,0,0);
    for (unsigned i=0;i<snapshot.count;++i) emit_point(&snapshot.references[i],i+1,snapshot.result[i]);
    return 0;
}
