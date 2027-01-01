/* Exercise the real transition reporter and kernel formatter. Only the
 * three output sinks are replaced. Newlines are checked before UART framing. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/power/power.c"

static char screen[384], normal[384], terminal[384];
static unsigned cases;
static unsigned clock_fault, clock_reads, clock_us;
static uint32_t counter;

bool hpet_duration_ms_to_ticks(uint64_t ms, uint64_t *ticks)
{
    assert(ms == 10000 && !clock_reads);
    *ticks = clock_fault == 1 ? UINT64_MAX : clock_fault == 2 ? 0 : UINT64_C(5000000000);
    return clock_fault != 3;
}

bool hpet_duration_us_to_ticks(uint64_t us, uint64_t *ticks)
{
    assert(clock_us && us == clock_us && !clock_reads);
    *ticks = clock_fault == 1 ? INT32_MAX : clock_fault == 2 ? 0 : us * 10;
    return clock_fault != 3;
}

bool hpet_counter_low32(uint32_t *now)
{
    assert(clock_reads < (clock_us == 50 ? 100001 : clock_us ? 1025 : 65537));
    if (clock_fault == 4 || (clock_fault == 5 && clock_reads == 2)) return false;
    if (clock_reads && clock_fault != 6) {
        if (clock_fault == 7 || (clock_fault == 8 && clock_reads == 2)) --counter;
        else counter += clock_us ? clock_us * 10 : 1000000000u;
    }
    *now = counter;
    ++clock_reads;
    return true;
}

static void clock_cases(void)
{
    for (clock_fault = 0; clock_fault <= 7; ++clock_fault) {
        clock_reads = 0;
        counter = UINT32_MAX - 1000;
        assert(sleep_retry_delay() == !clock_fault);
        if (!clock_fault) assert(clock_reads == 7);
        if (clock_fault == 6) assert(clock_reads == 65537);
        ++cases;
    }
    /* Both short waits must round up, cross a low-word wrap, stop on
     * counter loss or reversal, and bound even a permanently frozen HPET. */
    for (unsigned pulse = 0; pulse <= 1; ++pulse) {
        clock_us = pulse ? 50 : 2;
        for (clock_fault = 0; clock_fault <= 8; ++clock_fault) {
            clock_reads = 0;
            counter = UINT32_MAX - 8;
            bool completed = pulse ? pulse_delay() : keyboard_delay();
            assert(completed == !clock_fault);
            if (!clock_fault) assert(clock_reads == 3);
            if (clock_fault <= 4 && clock_fault) assert(!clock_reads);
            if (clock_fault == 6) assert(clock_reads == (pulse ? 100001 : 1025));
            ++cases;
        }
    }
}

static void capture(char *dst, const char *text)
{
    assert(text && *text && strlen(dst) + strlen(text) < sizeof(screen));
    strcat(dst, text);
}

void console_write(const char *text) { capture(screen, text); }
void serial_write_all(const char *text) { capture(normal, text); }
void serial_terminal_write(const char *text) { capture(terminal, text); }

static void check(power_record_t r, const char *display, const char *serial, const char *late)
{
    r.online = 24;
    r.parked = r.event == POWER_REFUSE ? 0 : 23;
    report_transition(&r);
    ++cases;
    if (strcmp(screen, display) || strcmp(normal, serial) || strcmp(terminal, late)) {
        fprintf(stderr, "case=%u console=[%s] serial=[%s] terminal=[%s]\n", cases, screen, normal, terminal);
        assert(0 && "unexpected transition output");
    }
    screen[0] = normal[0] = terminal[0] = 0;
}

#define DOWN "[POWER] request=shutdown stage="
#define RESET "[POWER] request=restart stage="

static void plan(power_request_t request, power_method_t method, uint16_t port,
                 power_reason_t reason, const char *serial)
{
    power_record_t r = {.event=POWER_PLAN, .request=request, .method=method, .port=port, .reason=reason};
    check(r, request == POWER_RESTART ? "Restarting...\n" : "Shutting down...\n", serial, "");
}

/* An admitted PM1 plan may be replaced before any device is stopped.
 * Preserve the whole transcript across the two reports of one request. */
static void second_plan(power_reason_t reason, const char *serial)
{
    power_record_t r = {.request=POWER_SHUTDOWN, .method=POWER_ACPI_S5,
                        .event=POWER_PLAN, .port=0x1804};
    report_transition(&r);
    assert(!strcmp(screen, "Shutting down...\n"));
    if (reason == POWER_MODE_TIMEOUT) {
        r.event = POWER_MODE;
        r.port = 0xb2;
        r.polls = 200000;
        report_transition(&r);
    }
    r = (power_record_t){.request=POWER_SHUTDOWN, .method=POWER_UEFI_SHUTDOWN,
                         .event=POWER_PLAN, .reason=reason};
    check(r, "Shutting down...\n", serial, "");
}

int main(void)
{
    clock_cases();
    plan(POWER_SHUTDOWN, POWER_UEFI_SHUTDOWN, 0, POWER_NO_S5,
         DOWN "plan method=uefi-shutdown port=0x0 reason=s5-unavailable\n");
    plan(POWER_SHUTDOWN, POWER_UEFI_SHUTDOWN, 0, POWER_PLATFORM_PREFERENCE,
         DOWN "plan method=uefi-shutdown port=0x0 reason=platform-preference\n");
    plan(POWER_SHUTDOWN, POWER_ACPI_S5, 0x1804, POWER_NO_S5,
         DOWN "plan method=acpi-s5 port=0x1804\n");
    plan(POWER_SHUTDOWN, POWER_ACPI_REDUCED, 0xa40, POWER_NO_S5,
         DOWN "plan method=acpi-reduced-s5 port=0xa40\n");
    plan(POWER_RESTART, POWER_ACPI_RESET, 0xcf9, POWER_BUSY,
         RESET "plan method=acpi-reset port=0xcf9\n");
    plan(POWER_RESTART, POWER_I8042, 0x64, POWER_BUSY,
         RESET "plan method=8042 port=0x64\n");
    plan(POWER_SHUTDOWN, POWER_SLEEP_MMIO, 0, POWER_NO_S5,
         DOWN "plan method=acpi-sleep-mmio port=0x0\n");
    plan(POWER_RESTART, POWER_RESET_MMIO, 0, POWER_BUSY,
         RESET "plan method=acpi-reset-mmio port=0x0\n");
    plan(POWER_RESTART, POWER_RESET_PCI, 0, POWER_BUSY,
         RESET "plan method=acpi-reset-pci port=0x0\n");
    plan(POWER_RESTART, POWER_CPU_RESET, 0, POWER_BUSY,
         RESET "plan method=x86-triple-fault port=0x0\n");
    plan(POWER_RESTART, POWER_CHIPSET_RESET, 0xcf9, POWER_BUSY,
         RESET "plan method=chipset-cf9 port=0xcf9\n");
    plan(POWER_RESTART, POWER_LEGACY_RESET, 0, POWER_BUSY,
         RESET "plan method=legacy-bios port=0x0\n");
    plan(POWER_RESTART, POWER_UEFI_RESET, 0, POWER_NO_RESET,
         RESET "plan method=uefi-reset port=0x0 reason=reset-unavailable\n");
    plan(POWER_RESTART, POWER_UEFI_WARM, 0, POWER_PLATFORM_PREFERENCE,
         RESET "plan method=uefi-warm port=0x0 reason=platform-preference\n");
    second_plan(POWER_NO_MODE, DOWN "plan method=acpi-s5 port=0x1804\n"
                DOWN "plan method=uefi-shutdown port=0x0 reason=smi-unavailable\n");
    second_plan(POWER_MODE_TIMEOUT, DOWN "plan method=acpi-s5 port=0x1804\n"
                DOWN "mode method=smi port=0xb2 polls=200000\n"
                DOWN "plan method=uefi-shutdown port=0x0 reason=sci-timeout\n");

    power_record_t r = {.request=POWER_SHUTDOWN, .method=POWER_NO_METHOD,
                        .event=POWER_REFUSE, .reason=POWER_NO_S5};
    check(r, "Cannot shutdown (s5-unavailable). See acpi power for available routes.\n",
          DOWN "refused reason=s5-unavailable online=24 peers=0\n", "");
    r.request = POWER_RESTART;
    r.reason = POWER_NO_RESET;
    check(r, "Cannot restart (reset-unavailable). See acpi power for available routes.\n",
          RESET "refused reason=reset-unavailable online=24 peers=0\n", "");

    r = (power_record_t){.request=POWER_SHUTDOWN, .method=POWER_ACPI_S5,
                         .event=POWER_MODE, .port=0xb2, .polls=200000};
    check(r, "", DOWN "mode method=smi port=0xb2 polls=200000\n", "");
    r.event = POWER_DRAINED;
    check(r, "", DOWN "drained usb=stopped\n", "");
    r.event = POWER_PARKED;
    check(r, "", "", DOWN "parked online=24 peers=23\n");
    r.event = POWER_EXECUTE;
    r.port = 0x1804;
    r.polls = 1000000;
    check(r, "", "", DOWN "execute method=acpi-s5 port=0x1804 polls=1000000\n");
    r = (power_record_t){.request=POWER_SHUTDOWN, .method=POWER_UEFI_SHUTDOWN,
                         .event=POWER_FALLBACK, .reason=POWER_NO_EFFECT};
    check(r, "", "", DOWN "fallback method=uefi-shutdown reason=no-effect polls=0\n");
    r.event = POWER_EXECUTE;
    check(r, "", "", DOWN "execute method=uefi-shutdown port=0x0 polls=0\n");
    r.event = POWER_EMERGENCY;
    check(r, "", "", DOWN "emergency method=halt reason=no-effect action-unconfirmed=1\n");
    r.request = POWER_RESTART;
    r.method = POWER_UEFI_WARM;
    check(r, "", "", RESET "emergency method=halt reason=no-effect action-unconfirmed=1\n");
    printf("POWER_OUTPUT cases=%u status=PASS\n", cases);
}
