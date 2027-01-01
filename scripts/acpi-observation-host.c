/* Exercise actual discovery and memmap. Refuse fresh mappings after publication. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/acpi/acpi.c"
#include "../kernel/src/acpi/madt.h"
#include "../kernel/src/memory/memory_observation.h"
#include "../kernel/src/memory/physical_translation.h"
#include "../kernel/src/shell/commands/cmd_memory_observation.h"
#include "../kernel/src/shell/diagnostic_result.h"
#include "../kernel/src/drivers/serial.h"
#include "../kernel/src/drivers/pci_ecam.h"
#include "../kernel/src/memory/physical_internal.h"

static uint8_t image[0x10000], saved[sizeof(image)];
static const memory_boot_observation_t boot = {
    .base=0x1000, .bytes=80, .stride=40, .count=2, .valid=true,
    .framebuffer=0xd0000000, .framebuffer_bytes=0x100000, .rsdp=0x2000
};
static bool frozen;
static boot_physical_objects_t objects;
static unsigned mappings;
static const char *fault;

const boot_physical_objects_t *physical_boot_objects(void) { return &objects; }
mapping_status_t firmware_mapping_acquire(uint64_t physical, size_t bytes, mapping_view_t *out)
{
    assert(!frozen);
    if (physical >= sizeof(image) || bytes > sizeof(image)-physical) return MAPPING_INVALID;
    *out = (mapping_view_t){.cpu=image+physical, .physical=physical, .bytes=bytes,
                           .handle={.generation=++mappings}};
    return MAPPING_OK;
}
mapping_status_t owned_mapping_release(mapping_handle_t handle)
{
    assert(!frozen && handle.generation && handle.generation <= mappings);
    return MAPPING_OK;
}

void console_write(const char *text) { assert(fputs(text,stdout) >= 0); }
void console_print_dec(uint64_t n) { printf("%llu",(unsigned long long)n); }
void console_print_hex(uint64_t n) { printf("%016llX",(unsigned long long)n); }
void console_write_debug(const char *text) { console_write(text); }
void console_print_dec_debug(uint64_t n) { console_print_dec(n); }
void console_print_hex_debug(uint64_t n) { console_print_hex(n); }

/* Only discovery may ask for physical admission. The fixture has two RAM
 * descriptors and no mapped devices, so an overlap with either is enough. */
bool physical_device_extent_allowed(uint64_t first, uint64_t bytes)
{
    assert(!frozen && bytes && first <= UINT64_MAX-bytes);
    for (unsigned i = 0; i < boot.count; ++i) {
        memory_descriptor_t d;
        assert(memory_observation_descriptor(i, &d) && d.range_valid);
        if (first < d.end && d.physical < first + bytes) return false;
    }
    return true;
}

static void load_inventory(void)
{
    objects.rsdp = boot.rsdp;
    objects.rsdp_bytes = image[boot.rsdp+15] >= 2 ? 36 : 20;
    init_acpi(image+boot.rsdp);
    if (strcmp(fault,"missing-ecam")) pci_ecam_init();
    frozen = true;
    assert(acpi_inventory_count() && g_acpi.entries[0].table);
    /* Isolate the consumer's checks with one inconsistent published fact. */
    AcpiTableEntry *first = &g_acpi.entries[0];
    if (!strcmp(fault,"bad-index")) first->index++;
    if (!strcmp(fault,"bad-length")) first->length++;
    if (!strcmp(fault,"bad-revision")) first->revision++;
    if (!strcmp(fault,"bad-signature")) first->signature[0] ^= 1;
    if (!strcmp(fault,"bad-state")) first->status = ACPI_TABLE_INVALID;
    if (!strcmp(fault,"bad-physical")) first->physical++;
    if (!strcmp(fault,"missing")) first->table = NULL;
    if (!strcmp(fault,"excess")) g_acpi.count = ACPI_ROOT_ENTRY_LIMIT+1;
}

bool physical_address_range(const void *p, size_t n, uint64_t *physical)
{
    uintptr_t offset = (uintptr_t)p - (uintptr_t)image;
    if (offset >= sizeof(image) || n > sizeof(image)-offset) return false;
    *physical=offset;
    return true;
}
const memory_boot_observation_t *memory_observation_boot(void) { return &boot; }
bool memory_observation_bytes(uint64_t index, uint32_t offset,uint8_t *out,uint32_t size)
{
    (void)index; (void)offset; (void)out; (void)size;
    assert(0); /* no extension in this 40-byte map */
}
bool memory_observation_descriptor(uint64_t index,memory_descriptor_t *out)
{
    return memory_descriptor_decode(image+boot.base,boot.bytes,boot.stride,index,out);
}
void memory_observation_mtrr(memory_mtrr_observation_t *out)
{
    *out = (memory_mtrr_observation_t){.supported=true, .capability=1, .defaults=0x806,
        .capability_valid=true, .defaults_valid=true, .count=1,
        .pairs={{.base=6, .mask=UINT64_C(0xfffffff00800), .base_valid=true, .mask_valid=true}}};
    out->cpu.cpuid1_edx = (1u<<12) | (1u<<5);
    out->cpu.paging.physical_bits=48;
}
uint64_t get_lapic_base(void) { return 0xfee00000; }
uint32_t madt_get_ioapic_count(void) { return 0; }
bool madt_ioapic_at(uint32_t index,madt_ioapic_t *out)
{ (void)index; (void)out; assert(0); }
void serial_write_all(const char *s) { assert(fputs(s,stdout) >= 0); }
int diagnostic_result_complete(const char *command,int status)
{ assert(!strcmp(command,"memmap")); return status; }

int main(int argc,char **argv)
{
    assert(argc == 3);
    FILE *f = fopen(argv[1],"rb");
    assert(f && fread(image,1,sizeof(image),f) == sizeof(image) && fgetc(f)==EOF && !fclose(f));
    memcpy(saved,image,sizeof(saved));
    fault = argv[2];
    load_inventory();
    for (unsigned run=0; run<2; ++run) {
        int status = cmd_memmap(1,NULL);
        assert(status == (strcmp(fault,"ok") != 0));
        assert(!memcmp(saved,image,sizeof(saved)));
        if (!run) {
            puts("===listing===");
            if (!status) acpi_list_tables_debug();
            puts("===repeat===");
        }
    }
}
