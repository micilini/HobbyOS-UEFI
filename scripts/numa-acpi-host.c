#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/acpi/acpi.c"

static unsigned held, locks;
irq_flags_t spin_lock_irqsave(spinlock_t *lock)
{ assert(lock==&g_acpi_view_lock && !held);held=1;++locks;return 0x246; }
void spin_unlock_irqrestore(spinlock_t *lock,irq_flags_t flags)
{ assert(lock==&g_acpi_view_lock && held && flags==0x246);held=0; }
int main(void)
{
    AcpiSdtHeader tables[3]={0};
    memcpy(tables[0].signature,"SRAT",4);memcpy(tables[1].signature,"SLIT",4);memcpy(tables[2].signature,"SRAT",4);
    for(unsigned i=0;i<3;i++)g_acpi_views[i]=(mapping_view_t){.cpu=&tables[i],.physical=4096u*(i+1),.bytes=sizeof(tables[i])};
    const void *address=(void *)1;uint64_t physical=1,bytes=1;
    assert(!acpi_retained_observe("SRAT",&address,&physical,&bytes) && !address && !physical && !bytes);
    g_acpi_view_count=1;
    assert(acpi_retained_observe("SRAT",&address,&physical,&bytes)==1 && address==&tables[0] && physical==4096 && bytes==sizeof(tables[0]));
    g_acpi_view_count=3;
    assert(acpi_retained_observe("SRAT",&address,&physical,&bytes)==2 && address==&tables[0]);
    assert(acpi_retained_observe("SLIT",&address,&physical,&bytes)==1 && address==&tables[1]);
    g_acpi_views[0].bytes=3;
    assert(acpi_retained_observe("SRAT",&address,&physical,&bytes)==1 && address==&tables[2]);
    assert(!acpi_retained_observe("APIC",&address,&physical,&bytes) && !address);
    assert(!acpi_retained_observe(NULL,&address,&physical,&bytes));
    assert(locks==6 && !held);
    puts("PASS actual_acpi_retained_observe checks=7 duplicates_counted=1 bounded_mappings=1");
    return 0;
}
