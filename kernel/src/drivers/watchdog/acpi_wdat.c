#include "acpi_wdat.h"

#include "../../acpi/acpi.h"
#include "../../graphics/console.h"
#include "../../memory/mmio_mapping.h"
#include "../../memory/physical_translation.h"

#define ACPI_SIG_WDAT "WDAT"

typedef struct
{
    uint8_t address_space_id;
    uint8_t register_bit_width;
    uint8_t register_bit_offset;
    uint8_t access_size;
    uint64_t address;
} __attribute__((packed)) AcpiGenericAddress;

typedef struct
{
    AcpiSdtHeader header;
    uint32_t header_length;
    uint16_t pci_segment;
    uint8_t pci_bus;
    uint8_t pci_device;
    uint8_t pci_function;
    uint8_t reserved[3];
    uint32_t timer_period;
    uint32_t max_count;
    uint32_t min_count;
    uint8_t flags;
    uint8_t reserved2[3];
    uint32_t entries;
} __attribute__((packed)) AcpiTableWdat;

typedef struct
{
    uint8_t action;
    uint8_t instruction;
    uint16_t reserved;
    AcpiGenericAddress register_region;
    uint32_t value;
    uint32_t mask;
} __attribute__((packed)) AcpiWdatEntry;

#define ACPI_WDAT_ENABLED (1)
#define ACPI_WDAT_STOPPED (0x80)

enum
{
    ACPI_WDAT_RESET = 1,
    ACPI_WDAT_GET_CURRENT_COUNTDOWN = 4,
    ACPI_WDAT_GET_COUNTDOWN = 5,
    ACPI_WDAT_SET_COUNTDOWN = 6,
    ACPI_WDAT_GET_RUNNING_STATE = 8,
    ACPI_WDAT_SET_RUNNING_STATE = 9,
    ACPI_WDAT_GET_STOPPED_STATE = 10,
    ACPI_WDAT_SET_STOPPED_STATE = 11,
    ACPI_WDAT_GET_REBOOT = 16,
    ACPI_WDAT_SET_REBOOT = 17,
    ACPI_WDAT_GET_SHUTDOWN = 18,
    ACPI_WDAT_SET_SHUTDOWN = 19,
    ACPI_WDAT_GET_STATUS = 32,
    ACPI_WDAT_SET_STATUS = 33,
};

enum
{
    ACPI_WDAT_READ_VALUE = 0,
    ACPI_WDAT_READ_COUNTDOWN = 1,
    ACPI_WDAT_WRITE_VALUE = 2,
    ACPI_WDAT_WRITE_COUNTDOWN = 3,
    ACPI_WDAT_PRESERVE_REGISTER = 0x80
};

#define ACPI_ADR_SPACE_SYSTEM_MEMORY 0
#define ACPI_ADR_SPACE_SYSTEM_IO 1

static inline uint8_t io_in8(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline uint16_t io_in16(uint16_t port)
{
    uint16_t ret;
    __asm__ volatile("inw %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline uint32_t io_in32(uint16_t port)
{
    uint32_t ret;
    __asm__ volatile("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void io_out8(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" ::"a"(val), "Nd"(port));
}
static inline void io_out16(uint16_t port, uint16_t val)
{
    __asm__ volatile("outw %0, %1" ::"a"(val), "Nd"(port));
}
static inline void io_out32(uint16_t port, uint32_t val)
{
    __asm__ volatile("outl %0, %1" ::"a"(val), "Nd"(port));
}

static uint8_t wdat_access_size(const AcpiGenericAddress *gas)
{

    if (gas->access_size)
        return gas->access_size;

    if (gas->register_bit_width <= 8)
        return 1;
    if (gas->register_bit_width <= 16)
        return 2;
    if (gas->register_bit_width <= 32)
        return 3;
    return 4;
}

/* Validate the complete fixed header before reading its private length or
 * entry count. All consumers use the same extent and register geometry. */
static const AcpiWdatEntry *wdat_entries(const AcpiTableWdat *table)
{
    if (!table || table->header.length < sizeof(*table) ||
        table->header_length < sizeof(*table) || table->header_length > table->header.length ||
        table->entries > (table->header.length - table->header_length) / sizeof(AcpiWdatEntry))
        return NULL;
    return (const void *)((const uint8_t *)table + table->header_length);
}

static bool wdat_register_valid(const AcpiGenericAddress *gas)
{
    uint8_t access = wdat_access_size(gas);
    if (!gas->address || !gas->register_bit_width || !access || access > 4) return false;
    unsigned bytes = 1u << (access-1);
    if (gas->register_bit_offset + gas->register_bit_width > bytes * 8u ||
        (gas->address & (bytes - 1))) return false;
    if (gas->address_space_id == ACPI_ADR_SPACE_SYSTEM_IO)
        return bytes <= 4 && gas->address <= 0x10000u - bytes;
    return gas->address_space_id == ACPI_ADR_SPACE_SYSTEM_MEMORY &&
           gas->address <= (UINT64_C(1) << 48) - bytes;
}

static mapping_view_t g_wdat_views[64];
static unsigned g_wdat_view_count;
static bool wdat_pointer(uint64_t physical, size_t bytes, void **out)
{
    for (unsigned i = 0; i < g_wdat_view_count; ++i) {
        const mapping_view_t *v = &g_wdat_views[i];
        if (physical >= v->physical && physical - v->physical < v->bytes &&
            bytes <= v->bytes - (physical - v->physical))
            return owned_mapping_subview(v->handle, physical - v->physical, bytes, out);
    }
    return false;
}

bool acpi_wdat_discovered_extent(uint64_t source, uint64_t *physical, uint64_t *bytes)
{
    uint64_t table_physical;
    const AcpiTableWdat *wdat = (const void *)acpi_retained_table(ACPI_SIG_WDAT, &table_physical);
    const AcpiWdatEntry *entries = wdat_entries(wdat);
    if (!entries || !physical || !bytes) return false;
    for (unsigned i=0; i<wdat->entries; ++i) {
        const AcpiGenericAddress *gas = &entries[i].register_region;
        uint64_t identity = table_physical + wdat->header_length + i*sizeof(AcpiWdatEntry) + offsetof(AcpiWdatEntry, register_region);
        if (source != identity) continue;
        uint8_t access = wdat_access_size(gas);
        if (gas->address_space_id != ACPI_ADR_SPACE_SYSTEM_MEMORY || !wdat_register_valid(gas)) return false;
        *physical = gas->address; *bytes = 1u << (access-1); return true;
    }
    return false;
}

static bool wdat_prepare_views(const AcpiTableWdat *wdat)
{
    const AcpiWdatEntry *entries = wdat_entries(wdat);
    if (!entries) return false;
    /* A bad tail must not leave mappings from earlier entries behind. */
    for (unsigned i = 0; i < wdat->entries; ++i)
        if (!wdat_register_valid(&entries[i].register_region)) return false;
    for (unsigned i = 0; i < wdat->entries; ++i) {
        const AcpiGenericAddress *gas = &entries[i].register_region;
        if (gas->address_space_id != ACPI_ADR_SPACE_SYSTEM_MEMORY) continue;
        uint8_t access = wdat_access_size(gas);
        if (access < 1 || access > 4) return false;
        void *cpu;
        size_t bytes = 1u << (access - 1);
        if (wdat_pointer(gas->address, bytes, &cpu)) continue;
        if (g_wdat_view_count == 64) return false;
        mmio_origin_t origin;
        if (!mmio_origin_resolve(MMIO_WATCHDOG, physical_require_address(gas, sizeof(*gas)), &origin)) return false;
        if (mmio_mapping_acquire(&origin, CACHE_UNCACHED_MINUS, &g_wdat_views[g_wdat_view_count]) != MAPPING_OK)
            return false;
        ++g_wdat_view_count;
    }
    return true;
}

static int wdat_read_reg(const AcpiGenericAddress *gas, uint64_t *out_val)
{
    if (!gas || !out_val)
        return -1;

    uint8_t as = wdat_access_size(gas);

    if (gas->address_space_id == ACPI_ADR_SPACE_SYSTEM_MEMORY)
    {

        void *cpu_pointer;
        if (as < 1 || as > 4 ||
            !wdat_pointer(gas->address, 1u << (as - 1), &cpu_pointer))
            return -2;
        volatile void *p = cpu_pointer;

        switch (as)
        {
        case 1:
            *out_val = *(volatile uint8_t *)p;
            return 0;
        case 2:
            *out_val = *(volatile uint16_t *)p;
            return 0;
        case 3:
            *out_val = *(volatile uint32_t *)p;
            return 0;
        case 4:
            *out_val = *(volatile uint64_t *)p;
            return 0;
        default:
            return -2;
        }
    }
    else if (gas->address_space_id == ACPI_ADR_SPACE_SYSTEM_IO)
    {
        uint16_t port = (uint16_t)gas->address;

        switch (as)
        {
        case 1:
            *out_val = io_in8(port);
            return 0;
        case 2:
            *out_val = io_in16(port);
            return 0;
        case 3:
            *out_val = io_in32(port);
            return 0;
        default:
            return -2;
        }
    }

    return -3;
}

static int wdat_write_reg(const AcpiGenericAddress *gas, uint64_t val)
{
    if (!gas)
        return -1;

    uint8_t as = wdat_access_size(gas);

    if (gas->address_space_id == ACPI_ADR_SPACE_SYSTEM_MEMORY)
    {

        void *cpu_pointer;
        if (as < 1 || as > 4 ||
            !wdat_pointer(gas->address, 1u << (as - 1), &cpu_pointer))
            return -2;
        volatile void *p = cpu_pointer;

        switch (as)
        {
        case 1:
            *(volatile uint8_t *)p = (uint8_t)val;
            return 0;
        case 2:
            *(volatile uint16_t *)p = (uint16_t)val;
            return 0;
        case 3:
            *(volatile uint32_t *)p = (uint32_t)val;
            return 0;
        case 4:
            *(volatile uint64_t *)p = (uint64_t)val;
            return 0;
        default:
            return -2;
        }
    }
    else if (gas->address_space_id == ACPI_ADR_SPACE_SYSTEM_IO)
    {
        uint16_t port = (uint16_t)gas->address;

        switch (as)
        {
        case 1:
            io_out8(port, (uint8_t)val);
            return 0;
        case 2:
            io_out16(port, (uint16_t)val);
            return 0;
        case 3:
            io_out32(port, (uint32_t)val);
            return 0;
        default:
            return -2;
        }
    }

    return -3;
}

static int wdat_exec_entry(const AcpiWdatEntry *e, uint32_t param, uint64_t *opt_readback)
{
    const AcpiGenericAddress *gas = &e->register_region;

    if (!wdat_register_valid(gas)) return -1;
    uint32_t mask = e->mask;
    if (mask == 0)
        mask = 0xFFFFFFFFu;

    uint8_t preserve = (e->instruction & ACPI_WDAT_PRESERVE_REGISTER) ? 1 : 0;
    uint8_t instr = (uint8_t)(e->instruction & ~ACPI_WDAT_PRESERVE_REGISTER);

    uint64_t y = 0;
    uint64_t x = 0;

    switch (instr)
    {
    case ACPI_WDAT_READ_VALUE:
    case ACPI_WDAT_READ_COUNTDOWN:
    {
        uint64_t raw = 0;
        if (wdat_read_reg(gas, &raw) != 0)
            return -10;

        uint8_t shift = gas->register_bit_offset;
        x = (raw >> shift) & mask;

        if (opt_readback)
            *opt_readback = x;
        return 0;
    }

    case ACPI_WDAT_WRITE_VALUE:
    case ACPI_WDAT_WRITE_COUNTDOWN:
    {
        uint32_t v = (instr == ACPI_WDAT_WRITE_COUNTDOWN) ? param : e->value;

        x = (uint64_t)(v & mask);
        x <<= gas->register_bit_offset;

        if (preserve)
        {
            if (wdat_read_reg(gas, &y) != 0)
                return -11;
            y = y & ~((uint64_t)mask << gas->register_bit_offset);
            x |= y;
        }

        if (wdat_write_reg(gas, x) != 0)
            return -12;
        return 0;
    }

    default:
        return -20;
    }
}

static int wdat_run_action(const AcpiTableWdat *wdat, uint8_t action, uint32_t param)
{
    const AcpiWdatEntry *entries = wdat_entries(wdat);
    if (!entries) return -1;

    uint32_t count = wdat->entries;
    int ran_any = 0;

    for (uint32_t i = 0; i < count; i++)
    {
        const AcpiWdatEntry *e = &entries[i];
        if (e->action != action)
            continue;

        ran_any = 1;

        int r = wdat_exec_entry(e, param, NULL);
        if (r != 0)
            return r;
    }

    return ran_any ? 0 : 1;
}

int acpi_wdat_disable(void)
{
    AcpiTableWdat *wdat = (AcpiTableWdat *)acpi_find_table(ACPI_SIG_WDAT);
    if (!wdat)
    {
        return 1;
    }

    console_write_debug("[WATCHDOG][WDAT] Table found. Trying SET_STOPPED_STATE...\n");

    if (!wdat_prepare_views(wdat)) return -1;
    int r = wdat_run_action(wdat, ACPI_WDAT_SET_STOPPED_STATE, 0);
    if (r == 0)
    {
        console_write_debug("[WATCHDOG][WDAT] SET_STOPPED_STATE executed.\n");
        return 0;
    }

    console_write_debug("[WATCHDOG][WDAT] SET_STOPPED_STATE not available/failed. Trying fallbacks...\n");

    (void)wdat_run_action(wdat, ACPI_WDAT_SET_REBOOT, 0);
    (void)wdat_run_action(wdat, ACPI_WDAT_SET_SHUTDOWN, 0);
    (void)wdat_run_action(wdat, ACPI_WDAT_SET_STATUS, 0);

    console_write_debug("[WATCHDOG][WDAT] Fallbacks attempted.\n");
    return -1;
}