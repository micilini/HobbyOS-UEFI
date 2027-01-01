/* Exercise the terminal writer with a scripted line status register. */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static unsigned polls[4], writes[4], delay[4], limit[4];
static uint8_t data[4][512], flags[4];
static int g_serial_inited;
static uint32_t g_serial_count = 4;
static uint16_t g_serial_ports[4] = {0x3f8, 0x2f8, 0x3e8, 0x2e8};

static int slot(uint16_t base)
{
    for (unsigned i = 0; i < 4; ++i)
        if (base == g_serial_ports[i]) return (int)i;
    assert(0);
    return -1;
}

static uint8_t inb_u8(uint16_t port)
{
    unsigned i = slot(port - 5u);
    ++polls[i];
    assert(polls[i] <= 1000000);
    if (polls[i] <= delay[i]) return 0;
    if (limit[i] && polls[i] >= limit[i]) return 0x60;
    return flags[i];
}

static void outb_u8(uint16_t port, uint8_t val)
{
    unsigned i = slot(port);
    assert(writes[i] < sizeof(data[i]));
    assert(polls[i] > delay[i] && flags[i] != 0xff && (flags[i] & 0x20));
    data[i][writes[i]++] = val;
}

#include SERIAL_TERMINAL_SOURCE

int main(void)
{
    serial_terminal_write("disabled");
    assert(!polls[0] && !polls[3]);
    g_serial_inited = 1;
    serial_terminal_write(NULL);
    assert(!polls[0] && !polls[3]);
    flags[0] = 0xff;
    flags[1] = 0;
    flags[2] = 0x20;
    flags[3] = 0x60;
    delay[2] = 40;
    limit[2] = 110;
    serial_terminal_write("x\ny\n");
    assert(polls[0] == 1 && !writes[0]);
    assert(polls[1] == 1000000 && !writes[1]);
    assert(polls[2] == 110 && polls[3] == 7);
    for (int i = 2; i < 4; ++i)
        assert(writes[i] == 6 && !memcmp(data[i], "x\r\ny\r\n", 6));

    memset(polls, 0, sizeof(polls));
    memset(writes, 0, sizeof(writes));
    limit[2] = 0;
    char long_line[300];
    memset(long_line,'a',sizeof(long_line));
    serial_terminal_write(long_line);
    assert(polls[2] == 1000000 && writes[2] == 256);
    assert(polls[3] == 257 && writes[3] == 256);
    puts("POWER_TERMINAL status=PASS");
    return 0;
}
