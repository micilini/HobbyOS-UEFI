/* Drive the terminal WAK_STS helper with retained bytes and a write recorder. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../kernel/src/power/wake_status.h"

static unsigned cases, writes;
static uint16_t ports[2];

static void capture(uint16_t port, uint16_t word)
{
    assert(writes < 2 && word == 0x8000);
    ports[writes++] = port;
}

static void check(const AcpiFadt *f, uint16_t a, uint16_t b)
{
    ++cases;
    writes = 0;
    uint16_t actual_a = 0, actual_b = 0;
    assert(power_wake_ports(f, &actual_a, &actual_b) == (a != 0));
    assert(actual_a == a && actual_b == b);
    power_clear_wake(f, actual_a, actual_b, capture);
    assert(writes == (unsigned)!!a + !!b);
    if (a) assert(ports[0] == a);
    if (b) assert(ports[1] == b);
}

static const AcpiFadt base = {
    .header = {.signature = "FACP", .length = sizeof(AcpiFadt), .revision = 3},
    .flags = 1u << 10, .reset_reg = {1, 8, 0, 1, 0xcf9}, .smi_cmd = 0xb2,
    .pm1_evt_len = 4, .pm1a_evt_blk = 0x600, .pm1b_evt_blk = 0x700,
    .x_pm1a_evt_blk = {1, 32, 0, 0, 0x600}, .x_pm1b_evt_blk = {1, 32, 0, 2, 0x700},
    .pm1_cnt_len = 2, .pm1a_cnt_blk = 0x604, .pm1b_cnt_blk = 0x704,
    .x_pm1a_cnt_blk = {1, 16, 0, 0, 0x604}, .x_pm1b_cnt_blk = {1, 16, 0, 2, 0x704}
};

static void lengths(void)
{
    /* Exact allocations make an out-of-range extension read visible to ASan. */
    for (unsigned bytes = sizeof(AcpiSdtHeader); bytes <= sizeof(base); ++bytes) {
        AcpiFadt f = base;
        f.header.length = bytes;
        void *memory = malloc(bytes);
        assert(memory);
        memcpy(memory, &f, bytes);
        /* The legacy wake helper ends at X_GPE1 and ignores the optional
         * hardware-reduced register pair, including a partial extension. */
        bool ok = bytes >= 129 && (bytes <= 148 || bytes >= 244 || (bytes - 148) % 12 == 0);
        check(memory, ok ? 0x600 : 0, ok ? 0x700 : 0);
        assert(!memcmp(memory, &f, bytes));
        free(memory);
    }
    AcpiFadt legacy = base;
    legacy.header.revision = 1;
    legacy.header.length = 116;
    legacy.flags = 0;
    check(&legacy, 0x600, 0x700);
    legacy.header.length = 117;
    check(&legacy, 0, 0);
}

static void ports_and_widths(void)
{
    check(NULL, 0, 0);
    power_clear_wake(&base, 0x600, 0x700, NULL);
    power_clear_wake(&base, 0x800, 0x700, capture);
    power_clear_wake(&base, 0x600, 0x800, capture);
    power_clear_wake(&base, 0, 0, capture);
    assert(!writes);
    check(&base, 0x600, 0x700);
    AcpiFadt f = base;
    f.pm1a_evt_blk = f.pm1b_evt_blk = f.pm1a_cnt_blk = f.pm1b_cnt_blk = 0;
    check(&f, 0x600, 0x700);
    f = base;
    f.x_pm1a_evt_blk.address = f.x_pm1b_evt_blk.address = 0;
    f.x_pm1a_cnt_blk.address = f.x_pm1b_cnt_blk.address = 0;
    check(&f, 0x600, 0x700);
    f = base;
    f.pm1b_evt_blk = f.x_pm1b_evt_blk.address = 0;
    f.pm1b_cnt_blk = f.x_pm1b_cnt_blk.address = 0;
    for (uint32_t port = 0; port <= UINT16_MAX; ++port) {
        f.pm1a_evt_blk = f.x_pm1a_evt_blk.address = port;
        bool ok = port && !(port % 4) && port != 0x60 && port != 0x64 &&
                  port != 0xb0 && port != 0x604 && port != 0xcf8;
        check(&f, ok ? port : 0, 0);
    }
    for (unsigned value = 0; value <= UINT8_MAX; ++value) {
        f = base;
        f.pm1_evt_len = value;
        check(&f, value == 4 ? 0x600 : 0, value == 4 ? 0x700 : 0);
        f = base;
        f.x_pm1b_evt_blk.access_size = value;
        bool ok = value == 0 || value == 2;
        check(&f, ok ? 0x600 : 0, ok ? 0x700 : 0);
    }
}

static void malformed(void)
{
#define REFUSE(change) do { AcpiFadt f = base; change; check(&f, 0, 0); } while (0)
    REFUSE(f.header.signature[1] = 'X');
    REFUSE(f.header.length = ACPI_TABLE_BYTE_LIMIT + 1u);
    REFUSE(f.flags |= 1u << 20);
    REFUSE(f.pm1_cnt_len = 3);
    REFUSE(f.pm1a_evt_blk = f.x_pm1a_evt_blk.address = 0);
    REFUSE(f.pm1a_cnt_blk = f.x_pm1a_cnt_blk.address = 0);
    REFUSE(f.pm1b_evt_blk = f.x_pm1b_evt_blk.address = 0x600);
    REFUSE(f.pm1b_cnt_blk = f.x_pm1b_cnt_blk.address = 0x604);
    REFUSE(f.pm1a_evt_blk = 0x500);
    REFUSE(f.pm1b_evt_blk = 0x800);
    REFUSE(f.x_pm1a_cnt_blk.address = 0x602);
    REFUSE(f.pm1b_cnt_blk = 0x602);
    REFUSE(f.x_pm1b_evt_blk.register_bit_offset = 1);
    REFUSE(f.x_pm1a_evt_blk.register_bit_width = 16);
    REFUSE(f.x_pm1b_evt_blk.address_space_id = 0);
    REFUSE(f.x_pm1b_cnt_blk.access_size = 3);
    REFUSE(f.x_pm1b_cnt_blk.register_bit_width = 32);
    REFUSE(f.pm1a_evt_blk = 0x10600; f.x_pm1a_evt_blk.address = 0);
    REFUSE(f.pm1b_evt_blk = 0; f.x_pm1b_evt_blk.address = UINT64_C(0x100000700));
    REFUSE(f.pm1b_evt_blk = f.x_pm1b_evt_blk.address = 0x702);
    REFUSE(f.pm1b_cnt_blk = f.x_pm1b_cnt_blk.address = 0x605);
    for (unsigned port = 0x600; port <= 0x700; port += 0x100) {
        for (unsigned i = 0; i < 4; ++i) {
            REFUSE(f.smi_cmd = port + i);
            REFUSE(f.reset_reg.address = port + i);
            REFUSE(f.pm2_cnt_blk = port + i; f.pm2_cnt_len = 1);
            REFUSE(f.x_pm2_cnt_blk = ((AcpiGas){1, 8, 0, 1, port + i}));
        }
        REFUSE(f.pm1a_cnt_blk = f.x_pm1a_cnt_blk.address = port + 2);
        REFUSE(f.pm1b_cnt_blk = f.x_pm1b_cnt_blk.address = port);
        REFUSE(f.reset_reg = ((AcpiGas){1,32,0,0,port - 2}));
        REFUSE(f.reset_reg = ((AcpiGas){1,8,8,0,port - 1}));
        REFUSE(f.reset_reg = ((AcpiGas){1,8,0,4,port - 7}));
        REFUSE(f.pm_tmr_blk = port - 2; f.pm_tmr_len = 0);
        REFUSE(f.x_gpe0_blk = ((AcpiGas){1,32,0,0,port - 2}));
        REFUSE(f.gpe1_blk = port - 1);
        REFUSE(f.pm_tmr_blk = port - 2; f.pm_tmr_len = 4);
        REFUSE(f.gpe0_blk = port - 8; f.gpe0_blk_len = 16);
        REFUSE(f.gpe1_blk = port - 8; f.gpe1_blk_len = 16);
    }
#undef REFUSE
}

static void replay(const char *path, const char *port)
{
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long bytes = ftell(file);
    assert(bytes >= 116 && bytes <= ACPI_TABLE_BYTE_LIMIT);
    rewind(file);
    uint8_t *data = malloc(bytes);
    assert(data && fread(data, 1, bytes, file) == (size_t)bytes && fclose(file) == 0);
    uint8_t sum = 0;
    for (long i = 0; i < bytes; ++i) sum += data[i];
    const AcpiFadt *f = (const void *)data;
    assert(!sum && f->header.length == (uint32_t)bytes);
    char *end;
    unsigned long expected = strtoul(port, &end, 0);
    assert(!*end && expected && expected <= UINT16_MAX);
    check(f, expected, 0);
    free(data);
}

int main(int argc, char **argv)
{
    lengths();
    ports_and_widths();
    malformed();
    assert(argc % 2 == 1);
    for (int i = 1; i < argc; i += 2) replay(argv[i], argv[i+1]);
    printf("POWER_WAKE cases=%u replays=%d status=PASS\n", cases, (argc - 1) / 2);
    return 0;
}
