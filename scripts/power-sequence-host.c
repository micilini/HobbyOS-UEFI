/* The real state machine runs with a simulated platform. This translation
 * unit resets the terminal claim between independent virtual boots. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../kernel/src/power/power_sequence.c"

typedef struct {
    uint16_t address, value;
    unsigned width;
} write_t;

static acpi_power_plan_t plan;
static const power_operations_t ops;
static unsigned cases, turns, stopped, drained, parked, restored, waiting, halted;
static unsigned out_count, polls, status_reads, missing, disabled, busy, busy_after;
static unsigned sleep_delay, mode_sent, fail_at, invalid_ack, changed, duplicate;
static unsigned firmware_available, probes, calls, sleep_reads, final_reads, wake_acks;
static unsigned ready_count, write_count, register_fault, validations;
static uint16_t control_a, control_b;
static unsigned delays, lost_delay, cpu_resets, chipset, chipset_reads;
static unsigned spacings, lost_spacing;
static power_record_t records[32];
static write_t output[32];

static void reset(void)
{
    ++cases;
    power_claim = 0;
    plan = (acpi_power_plan_t){
        .reset = ACPI_POWER_OK, .control = ACPI_POWER_OK, .sleep = AML_STATIC_OK,
        .reset_port = 0xcf9, .reset_value = 6, .pm1a = 0x604, .pm1b = 0x704,
        .type_a = 5, .type_b = 6, .smi = ACPI_POWER_OK,
        .smi_port = 0xb2, .acpi_enable = 0xa1, .i8042 = ACPI_POWER_NOT_ADVERTISED
    };
    control_a = 0x8323;
    control_b = 0x4270;
    turns = stopped = drained = parked = restored = waiting = halted = 0;
    out_count = polls = status_reads = missing = disabled = busy = busy_after = 0;
    sleep_delay = mode_sent = fail_at = invalid_ack = changed = duplicate = 0;
    firmware_available = probes = calls = sleep_reads = final_reads = wake_acks = 0;
    ready_count = write_count = register_fault = validations = 0;
    delays = lost_delay = cpu_resets = chipset = chipset_reads = 0;
    spacings = lost_spacing = 0;
    memset(records, 0, sizeof(records));
    memset(output, 0, sizeof(output));
}

static uint8_t read8(uint16_t port)
{
    if (port == 0xcf9) {
        assert(chipset && !chipset_reads++ && parked && plan.reset_port == 0xcf9);
        return chipset;
    }
    assert(plan.i8042 == ACPI_POWER_OK && port == 0x64);
    ++polls;
    if (missing) return 0xff;
    if (busy_after && parked) return 2;
    return polls <= busy ? 2 : 0;
}

static uint16_t read16(uint16_t port)
{
    ++sleep_reads;
    if (parked) ++final_reads;
    assert(plan.control == ACPI_POWER_OK && plan.sleep == AML_STATIC_OK);
    if (port == 0x704) return control_b;
    assert(port == 0x604);
    if (mode_sent && ++status_reads > sleep_delay) control_a |= 1u;
    if (parked && changed) return changed == 1 ? UINT16_MAX : 0;
    return control_a;
}

static void write8(uint16_t port, uint8_t value)
{
    assert(out_count < 32);
    if (port == 0xb2) {
        assert(value == 0xa1 && !stopped && !parked && !(control_a & 1u));
        assert(!mode_sent && plan.smi == ACPI_POWER_OK);
        mode_sent = 1;
    } else {
        assert(parked && stopped && drained && !restored && !invalid_ack);
        if (port == 0xa40 || port == 0xa41) {
            assert(plan.reduced && turns && records[turns-1].method == POWER_ACPI_REDUCED);
            assert(records[turns-1].event == POWER_EXECUTE && !wake_acks && !sleep_reads);
            assert((!out_count && port == 0xa41 && value == 0x80) ||
                   (out_count == 1 && port == 0xa40 && value == 0x20 + 4 * plan.type_a));
        } else if (port == 0x64) {
            assert(plan.i8042 == ACPI_POWER_OK && value == 0xfe);
            assert(!missing && !busy_after && polls > busy);
        } else if (chipset && records[turns-1].method == POWER_CHIPSET_RESET) {
            assert(port == 0xcf9 && chipset_reads == 1 && out_count < 2);
            assert(value == ((chipset & ~14u) | (out_count ? plan.reset_value : 2u)));
        } else {
            assert(port == 0xcf9 && value == 6 && plan.reset == ACPI_POWER_OK);
        }
    }
    output[out_count++] = (write_t){port, value, 1};
}

static void write16(uint16_t port, uint16_t value)
{
    assert(stopped && drained && parked && !restored && !invalid_ack);
    assert(out_count < 8 && (port == 0x604 || port == 0x704));
    assert(!changed && (control_a & 1u) && wake_acks == 1);
    output[out_count++] = (write_t){port, value, 2};
}

static bool ready(uint32_t *online)
{
    *online = 4;
    return !disabled;
}

static bool stop(void)
{
    assert(!stopped && !parked);
    ++stopped;
    if (duplicate) power_transition(POWER_SHUTDOWN, &plan, &ops);
    return fail_at != 1;
}

static bool drain(void)
{
    assert(stopped == 1 && !drained && !parked);
    ++drained;
    return fail_at != 2;
}

static bool park(uint32_t *online, uint32_t *peers)
{
    assert(stopped == 1 && drained == 1 && !parked && !restored);
    assert(*online == 4);
    *peers = invalid_ack || fail_at == 3 ? 2 : 3;
    if (fail_at == 3) return false;
    ++parked;
    return true;
}

static bool restore(void)
{
    assert(stopped && drained && !parked && !restored);
    ++restored;
    return !missing;
}

static void emit(const power_record_t *r)
{
    assert(turns < 32);
    bool uefi = r->method == POWER_UEFI_RESET || r->method == POWER_UEFI_WARM || r->method == POWER_UEFI_SHUTDOWN;
    if (uefi) {
        assert(firmware_available && probes == 1 && !r->port && !r->polls);
        assert((r->method == POWER_UEFI_SHUTDOWN) == (r->request == POWER_SHUTDOWN));
    }
    if (r->event == POWER_PLAN) assert(!stopped && !drained && !parked);
    if (r->event == POWER_EXECUTE) assert(parked && (uefi || r->method == POWER_CPU_RESET ||
                                                   r->method == POWER_LEGACY_RESET ||
                                                   r->polls == 1000000u));
    if (r->event == POWER_FALLBACK) assert(parked);
    if (r->event == POWER_MODE) assert(!stopped && r->polls == 200000u);
    if (r->event == POWER_DRAINED) assert(stopped && drained && !parked);
    if (r->event == POWER_PARKED) assert(parked && r->online == 4 && r->parked == 3);
    if (r->event == POWER_EMERGENCY) assert(parked);
    records[turns++] = *r;
}

static void wait_effect(uint32_t budget)
{
    assert(parked && (out_count || (write_count && !register_fault)) && budget == 1000000u);
    ++waiting;
}

static void halt(void)
{
    assert(parked && !halted && turns && records[turns-1].event == POWER_EMERGENCY);
    ++halted;
}

static bool firmware_ready(void)
{
    assert(power_claim && !stopped && !drained && !parked && !out_count);
    ++probes;
    return firmware_available;
}

static void firmware_reset(efi_reset_kind_t kind)
{
    assert(power_claim && firmware_available && probes == 1 && !calls);
    assert(stopped && drained && parked && !restored && !invalid_ack && !halted);
    assert(turns && records[turns-1].event == POWER_EXECUTE);
    power_method_t method = records[turns-1].method;
    assert(kind == (method == POWER_UEFI_SHUTDOWN ? 2u : method == POWER_UEFI_WARM ? 1u : 0u));
    assert(method == POWER_UEFI_WARM || method == POWER_UEFI_SHUTDOWN || method == POWER_UEFI_RESET);
    ++calls;
    /* Deliberately return. A real ResetSystem that returns failed. */
}

static void clear_wake(void)
{
    assert(stopped && drained && parked && !restored && !invalid_ack);
    assert(!changed && (control_a & 1u) && !wake_acks && out_count == mode_sent);
    assert(final_reads == 1u + !!plan.pm1b);
    assert(turns && records[turns-1].event == POWER_EXECUTE &&
           records[turns-1].method == POWER_ACPI_S5);
    ++wake_acks;
}

static const power_operations_t ops = {
    .read8 = read8, .read16 = read16, .write8 = write8, .write16 = write16,
    .ready = ready, .stop_devices = stop, .drain_work = drain, .restore = restore,
    .park = park, .report = emit, .await_effect = wait_effect, .halt = halt,
    .firmware_ready = firmware_ready, .firmware_reset = firmware_reset, .clear_wake = clear_wake
};

static void refused(power_reason_t reason, unsigned writes)
{
    assert(turns && records[turns-1].event == POWER_REFUSE && records[turns-1].reason == reason);
    assert(!parked && !halted && !waiting && !calls && out_count == writes && !power_claim);
}

static void word(unsigned i, uint16_t port, uint16_t value)
{
    assert(output[i].width == 2 && output[i].address == port && output[i].value == value);
}

static void sleep_cases(void)
{
    for (unsigned a = 0; a < 8; ++a)
        for (unsigned b = 0; b < 8; ++b)
            for (unsigned pair = 0; pair < 2; ++pair) {
                reset();
                plan.type_a = a;
                plan.type_b = b;
                if (!pair) plan.pm1b = 0;
                control_a |= 0x1c00;
                control_b |= 0x1c00;
                power_transition(POWER_SHUTDOWN, &plan, &ops);
                assert(halted && waiting == 1 && out_count == 2 + 2 * pair);
                assert(turns == 5 && records[0].event == POWER_PLAN && records[0].method == POWER_ACPI_S5);
                assert(records[1].event == POWER_DRAINED && records[2].event == POWER_PARKED);
                assert(records[3].event == POWER_EXECUTE && records[4].reason == POWER_NO_EFFECT);
                word(0, 0x604, 0x8323 | (a << 10));
                if (pair) word(1, 0x704, 0x4270 | (b << 10));
                word(1+pair, 0x604, 0xa323 | (a << 10));
                if (pair) word(3, 0x704, 0x6270 | (b << 10));
            }
    for (unsigned flag = 0; flag < 7; ++flag) {
        reset();
        if (!flag) plan.control = ACPI_POWER_TRUNCATED;
        if (flag == 1) plan.sleep = AML_STATIC_ABSENT;
        if (flag == 2) plan.type_b = 8;
        if (flag == 3) plan.pm1a = 0;
        if (flag == 4) plan.pm1a = 0xffff;
        if (flag == 5) plan.pm1b = 0xffff;
        if (flag == 6) plan.type_a = 255;
        power_transition(POWER_SHUTDOWN, &plan, &ops);
        refused(POWER_NO_S5, 0);
        assert(!stopped);
    }
    reset(); control_b = 0xffff;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    refused(POWER_BAD_CONTROL, 0);
    reset(); changed = 1;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    assert(halted && !out_count && !waiting && records[turns-1].reason == POWER_INPUT_CHANGED);
    reset(); control_a &= ~1u; plan.smi = ACPI_POWER_ABSENT;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    refused(POWER_NO_MODE, 0);
    reset(); control_a &= ~1u; sleep_delay = 200000;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    refused(POWER_MODE_TIMEOUT, 1);
    assert(!stopped && status_reads == 200000);
    reset(); control_a &= ~1u; sleep_delay = 199999;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    assert(mode_sent && halted && status_reads == 200001 && out_count == 5);
    assert(output[0].address == 0xb2 && output[0].value == 0xa1);
}

static void restart_cases(void)
{
    reset();
    power_transition(POWER_RESTART, NULL, &ops);
    refused(POWER_NO_PLAN, 0);
    reset(); plan.reset = ACPI_POWER_ABSENT;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_NO_RESET, 0);
    assert(!polls && !stopped);
    reset(); plan.reset_port = 0x64;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_NO_RESET, 0);
    assert(!polls && !stopped);
    reset(); plan.i8042 = ACPI_POWER_OK; plan.reset = ACPI_POWER_CONFLICT; missing = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_KEYBOARD_BUSY, 0);
    assert(polls == 1 && !stopped);
    reset(); plan.reset_port = 0x64; plan.i8042 = ACPI_POWER_OK; busy = 100000;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_KEYBOARD_BUSY, 0);
    assert(polls == 100000 && !stopped);
    reset(); plan.reset_port = 0x64; plan.i8042 = ACPI_POWER_OK; busy = 99999;
    power_transition(POWER_RESTART, &plan, &ops);
    assert(halted && polls == 100001 && out_count == 1 && output[0].address == 0x64);
    reset(); plan.reset_port = 0x64; plan.i8042 = ACPI_POWER_OK; busy_after = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    assert(halted && polls == 100001 && !out_count && !waiting);
    reset(); plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &ops);
    assert(halted && waiting == 2 && out_count == 2 && polls == 2);
    assert(output[0].address == 0xcf9 && output[1].address == 0x64);
    assert(records[4].event == POWER_FALLBACK && records[4].reason == POWER_NO_EFFECT);
    reset(); plan.i8042 = ACPI_POWER_OK; busy_after = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    assert(halted && waiting == 1 && out_count == 1 && polls == 100000);
    assert(records[turns-1].reason == POWER_KEYBOARD_BUSY);
    reset(); duplicate = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    assert(halted && waiting == 1 && out_count == 1 && !polls);
    assert(records[1].event == POWER_REFUSE && records[1].reason == POWER_BUSY);
    assert(records[1].request == POWER_SHUTDOWN);
    power_transition(POWER_RESTART, &plan, &ops);
    assert(out_count == 1 && records[turns-1].reason == POWER_BUSY);
}

static void cancellation_cases(void)
{
    reset(); disabled = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_NO_CPUS, 0);
    assert(!stopped);
    reset(); fail_at = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_DEVICE_BUSY, 0);
    assert(stopped && !drained && !restored);
    for (unsigned fault = 2; fault <= 3; ++fault) {
        reset(); fail_at = fault;
        power_transition(POWER_SHUTDOWN, &plan, &ops);
        refused(fault == 2 ? POWER_QUEUE_BUSY : POWER_CPUS_BUSY, 0);
        assert(stopped && restored && drained);
        /* A refusal must leave the caller free to make a second request. */
        stopped = drained = restored = turns = fail_at = 0;
        power_transition(POWER_RESTART, &plan, &ops);
        assert(halted && out_count == 1);
    }
    reset(); fail_at = 3; missing = 1;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    refused(POWER_RESTORE_FAILED, 0);
    reset(); invalid_ack = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    assert(halted && parked && !waiting && !out_count && !restored);
    assert(records[turns-1].reason == POWER_CPUS_BUSY);
}

static void firmware_boot(void)
{
    reset();
    firmware_available = 1;
}

static void check_firmware(power_request_t request, unsigned index, power_reason_t reason)
{
    assert(calls == 1 && probes == 1 && halted && power_claim);
    power_method_t method = request == POWER_SHUTDOWN ? POWER_UEFI_SHUTDOWN :
                            plan.warm_restart ? POWER_UEFI_WARM : POWER_UEFI_RESET;
    const power_record_t *selection = &records[index];
    assert(selection->method == method && selection->reason == reason);
    if (selection->event == POWER_PLAN) {
        assert(turns == index + 5);
        assert(records[index+1].event == POWER_DRAINED && records[index+2].event == POWER_PARKED);
    } else {
        assert(selection->event == POWER_FALLBACK && turns == index + 3);
    }
    assert(records[turns-2].event == POWER_EXECUTE && records[turns-2].method == method);
    assert(records[turns-1].event == POWER_EMERGENCY && records[turns-1].reason == POWER_NO_EFFECT);
    assert(records[turns-1].method == method);
}

static void firmware_sleep_cases(void)
{
    const aml_static_status_t unavailable_sleep[] = {
        AML_STATIC_ABSENT, AML_STATIC_UNSUPPORTED, AML_STATIC_INCOMPLETE
    };
    for (unsigned i = 0; i < sizeof(unavailable_sleep)/sizeof(*unavailable_sleep); ++i) {
        firmware_boot();
        plan.sleep = unavailable_sleep[i];
        plan.pm1a = 0x1804;
        plan.pm1b = plan.type_a = plan.type_b = 0;
        power_transition(POWER_SHUTDOWN, &plan, &ops);
        check_firmware(POWER_SHUTDOWN, 0, POWER_NO_S5);
        assert(!out_count && !sleep_reads && !polls && !waiting);
    }
    firmware_boot(); control_a &= ~1u; plan.smi = ACPI_POWER_ABSENT;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    check_firmware(POWER_SHUTDOWN, 1, POWER_NO_MODE);
    assert(!out_count && !waiting && sleep_reads == 2);
    firmware_boot(); control_a &= ~1u; sleep_delay = 200000;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    check_firmware(POWER_SHUTDOWN, 2, POWER_MODE_TIMEOUT);
    assert(status_reads == 200000 && out_count == 1 && mode_sent && !waiting);
    firmware_boot();
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    check_firmware(POWER_SHUTDOWN, 4, POWER_NO_EFFECT);
    assert(out_count == 4 && waiting == 1 && records[3].method == POWER_ACPI_S5);

    firmware_boot(); control_a &= ~1u; plan.smi = ACPI_POWER_CONFLICT;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    refused(POWER_NO_MODE, 0);
    firmware_boot(); control_a = UINT16_MAX;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    refused(POWER_BAD_CONTROL, 0);
    for (unsigned change = 1; change <= 2; ++change) {
        firmware_boot(); changed = change;
        power_transition(POWER_SHUTDOWN, &plan, &ops);
        assert(halted && !calls && !out_count && records[turns-1].reason == POWER_INPUT_CHANGED);
    }
    for (unsigned bad = 0; bad < 6; ++bad) {
        firmware_boot();
        if (bad == 0) plan.sleep = AML_STATIC_CONFLICT;
        if (bad == 1) plan.sleep = AML_STATIC_INVALID;
        if (bad == 2) plan.pm1a = 0;
        if (bad == 3) plan.pm1b = UINT16_MAX;
        if (bad == 4) plan.type_a = 8;
        if (bad == 5) plan.type_b = 8;
        power_transition(POWER_SHUTDOWN, &plan, &ops);
        refused(POWER_NO_S5, 0);
        assert(!stopped && !sleep_reads);
    }
}

static void firmware_reset_cases(void)
{
    firmware_boot(); plan.sleep = AML_STATIC_INCOMPLETE;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 4, POWER_NO_EFFECT);
    assert(out_count == 1 && output[0].address == 0xcf9 && waiting == 1);
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    assert(records[turns-1].reason == POWER_BUSY && calls == 1 && probes == 1);
    firmware_boot(); plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 6, POWER_NO_EFFECT);
    assert(out_count == 2 && waiting == 2 && output[0].address == 0xcf9 && output[1].address == 0x64);
    firmware_boot(); plan.i8042 = ACPI_POWER_OK; busy_after = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 5, POWER_KEYBOARD_BUSY);
    assert(out_count == 1 && waiting == 1 && polls == 100000);
    firmware_boot(); plan.reset_port = 0x64; plan.i8042 = ACPI_POWER_OK; missing = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 0, POWER_KEYBOARD_BUSY);
    assert(!out_count && !waiting && polls == 1);
    firmware_boot(); plan.reset_port = 0x64; plan.i8042 = ACPI_POWER_OK; busy_after = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 4, POWER_KEYBOARD_BUSY);
    assert(!out_count && !waiting && polls == 100001);
    firmware_boot(); plan.reset = ACPI_POWER_NOT_ADVERTISED; plan.reset_port = 0;
    plan.i8042 = ACPI_POWER_OK; busy_after = 1;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 4, POWER_KEYBOARD_BUSY);
    assert(!out_count && !waiting && polls == 100001);
    firmware_boot(); plan.reset_port = 0x60;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_NO_RESET, 0);
    firmware_boot(); plan.reset = ACPI_POWER_ABSENT; plan.i8042 = ACPI_POWER_CONFLICT;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_NO_RESET, 0);
}

static void firmware_boundary_cases(void)
{
    const acpi_power_status_t omitted[] = {
        ACPI_POWER_ABSENT, ACPI_POWER_UNSUPPORTED, ACPI_POWER_NOT_ADVERTISED
    };
    const acpi_power_status_t corrupt[] = {
        ACPI_POWER_TRUNCATED, ACPI_POWER_CONFLICT, ACPI_POWER_BAD_PORT,
        ACPI_POWER_BAD_WIDTH, ACPI_POWER_BAD_ACCESS
    };
    for (unsigned i = 0; i < 2; ++i) {
        power_request_t request = i ? POWER_SHUTDOWN : POWER_RESTART;
        power_reason_t reason = i ? POWER_NO_S5 : POWER_NO_RESET;
        for (unsigned j = 0; j < sizeof(omitted)/sizeof(*omitted); ++j) {
            firmware_boot(); plan.control = plan.reset = omitted[j];
            power_transition(request, &plan, &ops);
            check_firmware(request, 0, reason);
            assert(!out_count && !sleep_reads && !polls && !waiting);
        }
        for (unsigned j = 0; j < sizeof(corrupt)/sizeof(*corrupt); ++j) {
            firmware_boot(); plan.control = plan.reset = corrupt[j];
            power_transition(request, &plan, &ops);
            refused(reason, 0);
            assert(!stopped && !sleep_reads);
        }
        firmware_boot();
        power_transition(request, NULL, &ops);
        refused(POWER_NO_PLAN, 0);
        assert(!probes);
        for (unsigned fault = 0; fault < 3; ++fault) {
            firmware_boot(); plan.sleep = AML_STATIC_INCOMPLETE; plan.reset = ACPI_POWER_ABSENT;
            power_operations_t local = ops;
            if (!fault) firmware_available = 0;
            if (fault == 1) local.firmware_ready = NULL;
            if (fault == 2) local.firmware_reset = NULL;
            power_transition(request, &plan, &local);
            refused(reason, 0);
            assert(!stopped && !sleep_reads && !polls);
        }
        for (unsigned fault = 0; fault < 5; ++fault) {
            firmware_boot(); plan.sleep = AML_STATIC_INCOMPLETE; plan.reset = ACPI_POWER_ABSENT;
            disabled = fault == 0;
            fail_at = fault;
            invalid_ack = fault == 4;
            power_transition(request, &plan, &ops);
            if (fault == 4) {
                assert(halted && parked && !calls && records[turns-1].reason == POWER_CPUS_BUSY);
            } else {
                const power_reason_t failures[] = {
                    POWER_NO_CPUS, POWER_DEVICE_BUSY, POWER_QUEUE_BUSY, POWER_CPUS_BUSY
                };
                refused(failures[fault], 0);
                assert(restored == (fault >= 2));
            }
        }
    }
}

static void preference_cases(void)
{
    power_operations_t model = ops;
    model.prefer_firmware = true;
    firmware_boot();
    power_transition(POWER_RESTART, &plan, &model);
    check_firmware(POWER_RESTART, 0, POWER_PLATFORM_PREFERENCE);
    assert(!out_count && !polls);
    reset();
    power_transition(POWER_RESTART, &plan, &model);
    assert(out_count == 1 && output[0].address == 0xcf9 && !calls);
    model.prefer_firmware = false;
    model.prefer_keyboard = true;
    firmware_boot(); plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &model);
    check_firmware(POWER_RESTART, 6, POWER_NO_EFFECT);
    assert(out_count == 2 && output[0].address == 0x64 && output[1].address == 0xcf9);
    firmware_boot(); plan.i8042 = ACPI_POWER_OK; busy_after = 1;
    power_transition(POWER_RESTART, &plan, &model);
    check_firmware(POWER_RESTART, 6, POWER_NO_EFFECT);
    assert(out_count == 1 && output[0].address == 0xcf9);
    firmware_boot();
    power_transition(POWER_RESTART, &plan, &model);
    assert(out_count == 1 && output[0].address == 0xcf9 && !polls);
    firmware_boot(); plan.i8042 = ACPI_POWER_OK; missing = 1;
    power_transition(POWER_RESTART, &plan, &model);
    assert(out_count == 1 && output[0].address == 0xcf9 && calls == 1);
}

static void reduced_setup(void)
{
    firmware_boot();
    plan.reduced = plan.warm_restart = true;
    plan.sleep_control = 0xa40;
    plan.sleep_status = 0xa41;
    plan.pm1a = plan.pm1b = plan.smi_port = plan.acpi_enable = 0;
    plan.smi = ACPI_POWER_UNSUPPORTED;
}

static void reduced_cases(void)
{
    for (unsigned a = 0; a < 8; ++a) {
        for (unsigned b = 0; b < 8; ++b) {
            reduced_setup();
            plan.type_a = a;
            plan.type_b = b;
            firmware_available = a != b;
            power_transition(POWER_SHUTDOWN, &plan, &ops);
            assert(halted && waiting == 1 && out_count == 2 && !polls && !sleep_reads);
            assert(records[0].event == POWER_PLAN && records[0].method == POWER_ACPI_REDUCED);
            assert(records[0].port == 0xa40 && records[3].event == POWER_EXECUTE);
            assert(output[0].width == 1 && output[1].width == 1 && !mode_sent && !wake_acks);
            if (firmware_available) check_firmware(POWER_SHUTDOWN, 4, POWER_NO_EFFECT);
            else assert(turns == 5 && !calls && records[4].reason == POWER_NO_EFFECT);
        }
    }
#define DENY(change) do { reduced_setup(); change; \
    power_transition(POWER_SHUTDOWN, &plan, &ops); refused(POWER_NO_S5, 0); \
    assert(!sleep_reads && !polls && !stopped); } while (0)
    DENY(plan.sleep_control = 0);
    DENY(plan.sleep_status = 0);
    DENY(plan.sleep_control = plan.sleep_status);
    DENY(plan.sleep_control = plan.reset_port);
    DENY(plan.sleep_status = plan.reset_port);
    DENY(plan.sleep_control = 0x60);
    DENY(plan.sleep_status = 0x64);
    DENY(plan.pm1a = 0x604);
    DENY(plan.pm1b = 0x704);
    DENY(plan.smi_port = 0xb2);
    DENY(plan.acpi_enable = 0xa0);
    DENY(plan.smi = ACPI_POWER_OK);
    DENY(plan.type_a = 8);
    DENY(plan.sleep = AML_STATIC_CONFLICT);
    DENY(plan.control = ACPI_POWER_CONFLICT);
    DENY(plan.reduced = false; plan.pm1a = 0x604);
#undef DENY
    reduced_setup();
    plan.sleep = AML_STATIC_INCOMPLETE;
    power_transition(POWER_SHUTDOWN, &plan, &ops);
    check_firmware(POWER_SHUTDOWN, 0, POWER_NO_S5);
    assert(!out_count && !sleep_reads && !polls);
    reduced_setup();
    power_operations_t prefer = ops;
    prefer.prefer_firmware = true;
    power_transition(POWER_SHUTDOWN, &plan, &prefer);
    check_firmware(POWER_SHUTDOWN, 0, POWER_PLATFORM_PREFERENCE);
    assert(!out_count && !sleep_reads && !polls);
    for (unsigned fault = 1; fault <= 3; ++fault) {
        reduced_setup();
        fail_at = fault;
        power_transition(POWER_SHUTDOWN, &plan, &ops);
        assert(!out_count && !calls && !parked && !halted && !power_claim);
        assert(restored == (fault > 1));
    }
    reduced_setup();
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 0, POWER_PLATFORM_PREFERENCE);
    assert(!out_count && !polls && !sleep_reads);
    reduced_setup();
    plan.reset = ACPI_POWER_NOT_ADVERTISED;
    plan.reset_port = plan.reset_value = 0;
    plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 0, POWER_PLATFORM_PREFERENCE);
    assert(!polls && !out_count);
    reduced_setup();
    plan.reset = ACPI_POWER_CONFLICT;
    power_transition(POWER_RESTART, &plan, &ops);
    refused(POWER_NO_RESET, 0);
    reduced_setup();
    firmware_available = 0;
    power_transition(POWER_RESTART, &plan, &ops);
    assert(!calls && halted && out_count == 1 && output[0].address == 0xcf9);
    reduced_setup();
    power_operations_t cold = ops;
    cold.require_cold_reset = true;
    power_transition(POWER_RESTART, &plan, &cold);
    assert(!polls && !out_count && calls == 1 && halted && turns == 5);
    assert(records[0].event == POWER_PLAN && records[0].method == POWER_UEFI_RESET &&
           records[0].reason == POWER_PLATFORM_PREFERENCE);
    assert(records[3].event == POWER_EXECUTE && records[3].method == POWER_UEFI_RESET);
    reduced_setup();
    power_transition(POWER_SHUTDOWN, &plan, &cold);
    check_firmware(POWER_SHUTDOWN, 4, POWER_NO_EFFECT);
    assert(out_count == 2 && output[0].address == 0xa41 && output[1].address == 0xa40);
    reduced_setup();
    firmware_available = 0;
    power_transition(POWER_RESTART, &plan, &cold);
    assert(!calls && halted && out_count == 1 && output[0].address == 0xcf9);
    reduced_setup();
    plan.warm_restart = false;
    power_transition(POWER_RESTART, &plan, &ops);
    check_firmware(POWER_RESTART, 4, POWER_NO_EFFECT);
    assert(out_count == 1 && output[0].address == 0xcf9);
    firmware_boot();
    plan.reset = ACPI_POWER_NOT_ADVERTISED;
    plan.reset_port = plan.reset_value = 0;
    plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &prefer);
    check_firmware(POWER_RESTART, 0, POWER_PLATFORM_PREFERENCE);
    assert(!polls && !out_count);
}

static bool revalidate(power_request_t request)
{
    assert(parked && stopped && drained && !halted);
    assert(request == records[0].request);
    ++validations;
    return register_fault != 2;
}

static bool register_ready(const acpi_power_plan_t *p)
{
    assert(!stopped && !parked && !out_count && !ready_count);
    assert(p == &plan && p->reset_kind != ACPI_RESET_PORT && !p->reset_port);
    ++ready_count;
    return register_fault != 1;
}

static bool register_write(const acpi_power_plan_t *p)
{
    assert(parked && stopped && drained && !halted && !write_count && ready_count == 1);
    assert(p == &plan && p->reset_value == 6 && validations);
    assert(records[turns-1].event == POWER_EXECUTE && !records[turns-1].port);
    assert(records[turns-1].method == (p->reset_kind == ACPI_RESET_MMIO ?
           POWER_RESET_MMIO : POWER_RESET_PCI));
    ++write_count;
    return register_fault != 3;
}

static void external_reset(acpi_reset_kind_t kind)
{
    firmware_boot();
    plan.reset_kind = kind;
    plan.reset_port = 0;
    plan.reset_address = kind == ACPI_RESET_MMIO ? 0xff002050 : 0x100020084ULL;
}

static void register_cases(void)
{
    power_operations_t local = ops;
    local.revalidate = revalidate;
    local.register_ready = register_ready;
    local.register_write = register_write;
    for (unsigned kind = ACPI_RESET_MMIO; kind <= ACPI_RESET_PCI; ++kind) {
        for (unsigned kbd = 0; kbd <= 1; ++kbd) {
            for (unsigned fault = 0; fault <= 3; ++fault) {
                external_reset(kind);
                if (kbd) plan.i8042 = ACPI_POWER_OK;
                register_fault = fault;
                power_transition(POWER_RESTART, &plan, &local);
                assert(ready_count == 1 && parked && halted && plan.reset == ACPI_POWER_OK);
                assert(write_count == (!fault || fault == 3));
                assert(out_count == (kbd && fault != 2));
                if (out_count) assert(output[0].address == 0x64);
                assert(calls == (fault != 2));
                assert(waiting == out_count + (fault == 0));
                if (fault == 2) assert(records[turns-1].reason == POWER_INPUT_CHANGED);
                if (fault == 3) assert(records[4].reason == POWER_TARGET_UNAVAILABLE);
            }
        }
        external_reset(kind);
        local.prefer_firmware = true;
        power_transition(POWER_RESTART, &plan, &local);
        assert(calls == 1 && write_count == 1 && validations == 2 && !out_count && halted);
        external_reset(kind);
        plan.i8042 = ACPI_POWER_OK;
        register_fault = 1;
        power_transition(POWER_RESTART, &plan, &local);
        assert(calls == 1 && !write_count && out_count == 1 && output[0].address == 0x64);
        local.prefer_firmware = false;
        external_reset(kind);
        local.prefer_keyboard = true;
        plan.i8042 = ACPI_POWER_OK;
        power_transition(POWER_RESTART, &plan, &local);
        assert(records[0].method == POWER_I8042 && calls == 1 && write_count == 1);
        local.prefer_keyboard = false;
        external_reset(kind);
        plan.reset_port = 0xcf9;
        power_transition(POWER_RESTART, &plan, &local);
        refused(POWER_NO_RESET, 0);
        external_reset(kind);
        plan.reset_address = 0;
        power_transition(POWER_RESTART, &plan, &local);
        refused(POWER_NO_RESET, 0);
        external_reset(kind);
        power_transition(POWER_SHUTDOWN, &plan, &local);
        assert(!ready_count && !write_count && out_count == 4 && calls == 1);
    }
    local.prefer_firmware = true;
    firmware_boot();
    power_transition(POWER_RESTART, &plan, &local);
    assert(calls == 1 && out_count == 1 && output[0].address == 0xcf9 && validations == 2);
    assert(records[4].event == POWER_FALLBACK && records[4].method == POWER_ACPI_RESET);
    firmware_boot();
    register_fault = 2;
    power_transition(POWER_RESTART, &plan, &local);
    assert(calls == 1 && !out_count && records[turns-1].reason == POWER_INPUT_CHANGED);
    firmware_boot();
    power_transition(POWER_SHUTDOWN, &plan, &local);
    assert(calls == 1 && out_count == 4 && wake_acks == 1 && validations == 2);
    firmware_boot();
    control_a &= ~1u;
    power_transition(POWER_SHUTDOWN, &plan, &local);
    assert(calls == 1 && !mode_sent && !out_count && records[turns-1].reason == POWER_INPUT_CHANGED);
    reduced_setup();
    power_transition(POWER_SHUTDOWN, &plan, &local);
    assert(calls == 1 && out_count == 2 && output[0].address == 0xa41 && output[1].address == 0xa40);
    reduced_setup();
    power_transition(POWER_RESTART, &plan, &local);
    assert(records[0].method == POWER_UEFI_RESET && calls == 1 && out_count == 1);
    local.prefer_firmware = false;
    local.prefer_keyboard = true;
    reduced_setup();
    plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &local);
    assert(records[0].method == POWER_I8042 && calls == 1 && out_count == 2);
    local.prefer_keyboard = false;
    local.prefer_acpi = true;
    reduced_setup();
    power_transition(POWER_RESTART, &plan, &local);
    assert(records[0].method == POWER_ACPI_RESET && calls == 1 && out_count == 1);
}

static bool pulse_delay(void)
{
    assert(parked && stopped && drained && !halted);
    return ++delays != lost_delay;
}

static void cpu_reset(void)
{
    assert(parked && stopped && drained && !invalid_ack && !cpu_resets);
    assert(records[turns-1].request == POWER_RESTART && validations);
    assert(records[turns-1].event == POWER_EXECUTE && records[turns-1].method == POWER_CPU_RESET);
    assert(!records[turns-1].port && !records[turns-1].polls);
    ++cpu_resets;
}

static void terminal_cases(void)
{
    power_operations_t local = ops;
    local.pulse_delay = pulse_delay;
    local.revalidate = revalidate;
    local.reset_cpu = cpu_reset;
    firmware_boot();
    plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &local);
    assert(out_count == 22 && calls == 1 && delays == 41 && cpu_resets == 1 && halted);
    for (unsigned i = 0; i < out_count; ++i)
        assert(output[i].address == (i % 11 ? 0x64 : 0xcf9));
    assert(records[turns-5].method == POWER_UEFI_RESET);
    assert(records[turns-3].event == POWER_FALLBACK && records[turns-3].method == POWER_CPU_RESET);
    firmware_boot();
    power_transition(POWER_RESTART, &plan, &local);
    assert(out_count == 2 && delays == 1 && !polls && calls == 1 && cpu_resets == 1);
    firmware_boot();
    lost_delay = 1;
    power_transition(POWER_RESTART, &plan, &local);
    assert(out_count == 1 && delays == 1 && calls == 1 && cpu_resets == 1);
    firmware_boot();
    local.prefer_keyboard = true;
    plan.i8042 = ACPI_POWER_OK;
    lost_delay = 1;
    power_transition(POWER_RESTART, &plan, &local);
    assert(delays == 1 && out_count == 2 && calls == 1 && cpu_resets == 1);
    assert(output[0].address == 0x64 && output[1].address == 0xcf9);
    local.prefer_keyboard = false;
    firmware_boot();
    plan.i8042 = ACPI_POWER_OK;
    missing = 1;
    power_transition(POWER_RESTART, &plan, &local);
    assert(out_count == 2 && delays == 1 && polls == 2 && calls == 1 && cpu_resets == 1);
    reset();
    plan.reset = ACPI_POWER_ABSENT;
    plan.reset_port = plan.reset_value = 0;
    power_transition(POWER_RESTART, &plan, &local);
    assert(records[0].method == POWER_CPU_RESET && !out_count && !calls && cpu_resets == 1);
    firmware_boot();
    plan.reset = ACPI_POWER_CONFLICT;
    power_transition(POWER_RESTART, &plan, &local);
    refused(POWER_NO_RESET, 0);
    assert(!cpu_resets);
    firmware_boot();
    register_fault = 2;
    power_transition(POWER_RESTART, &plan, &local);
    assert(!out_count && !calls && !cpu_resets && records[turns-1].reason == POWER_INPUT_CHANGED);
    firmware_boot();
    plan.i8042 = ACPI_POWER_OK;
    local.prefer_keyboard = true;
    register_fault = 2;
    power_transition(POWER_RESTART, &plan, &local);
    assert(polls == 1 && !out_count && !calls && !cpu_resets && halted);
    local.prefer_keyboard = false;
    for (unsigned reduced = 0; reduced < 2; ++reduced) {
        if (reduced) reduced_setup();
        else firmware_boot();
        register_fault = 2;
        power_transition(POWER_SHUTDOWN, &plan, &local);
        assert(!out_count && !calls && !final_reads && !wake_acks && !cpu_resets && halted);
        assert(records[turns-1].reason == POWER_INPUT_CHANGED);
    }
    firmware_boot();
    invalid_ack = 1;
    power_transition(POWER_RESTART, &plan, &local);
    assert(!out_count && !calls && !cpu_resets && halted);
    firmware_boot();
    power_transition(POWER_SHUTDOWN, &plan, &local);
    assert(!cpu_resets && !delays && !polls && calls == 1 && out_count == 4);
    local.prefer_cf9 = true;
    firmware_boot();
    chipset = 0x0e;
    lost_delay = 2;
    power_transition(POWER_RESTART, &plan, &local);
    assert(out_count == 1 && output[0].value == 2 && calls == 1 && cpu_resets == 1);
    assert(records[4].method == POWER_UEFI_RESET && records[4].reason == POWER_TARGET_UNAVAILABLE);
    for (unsigned pass = 0; pass < 3; ++pass) {
        firmware_boot();
        chipset = pass == 1 ? 0xff : 0xbe;
        lost_delay = pass == 2 ? 1 : 0;
        power_transition(POWER_RESTART, &plan, &local);
        assert(records[0].method == POWER_CHIPSET_RESET && chipset_reads == 1);
        assert(out_count == (pass ? 1 : 3) && calls == 1 && cpu_resets == 1);
        assert(output[out_count-1].address == 0xcf9 && output[out_count-1].value == 6);
    }
    firmware_boot();
    plan.reset = ACPI_POWER_NOT_ADVERTISED;
    plan.reset_port = plan.reset_value = 0;
    power_transition(POWER_RESTART, &plan, &local);
    assert(!chipset_reads && !out_count && calls == 1 && cpu_resets == 1);
}

static bool sleep_retry_clock(void)
{
    assert(parked && wake_acks == 1 && waiting == 1 && !delays++);
    if (register_fault == 1) return false;
    if (register_fault == 3) control_a ^= 4;
    if (register_fault == 4) control_b ^= 8;
    if (register_fault == 5) control_a |= 1u << 13;
    if (register_fault == 6) control_a &= ~1u;
    if (register_fault == 7) register_fault = 2;
    return true;
}

static void retry_cases(void)
{
    power_operations_t local = ops;
    local.revalidate = revalidate;
    local.sleep_retry_delay = sleep_retry_clock;
    for (unsigned pair = 0; pair < 2; ++pair)
        for (unsigned fault = 0; fault <= 7; ++fault) {
            firmware_boot();
            if (!pair) plan.pm1b = 0;
            register_fault = fault;
            power_transition(POWER_SHUTDOWN, &plan, &local);
            bool again = !fault || (fault == 4 && !pair);
            unsigned n = pair + 1;
            assert(halted && parked && delays == (fault != 2) && wake_acks == delays);
            assert(waiting == delays + again && calls == (again || fault == 1));
            assert(out_count == (2 * delays + again) * n);
            if (again) {
                assert(records[4].method == POWER_ACPI_S5 && records[4].event == POWER_FALLBACK);
                assert(records[5].method == POWER_ACPI_S5 && records[5].event == POWER_EXECUTE);
                for (unsigned i = 0; i < n; ++i)
                    word(2 * n + i, output[n + i].address, output[n + i].value);
            } else if (fault != 1) {
                assert(records[turns-1].reason == POWER_INPUT_CHANGED);
            }
        }
}

static bool sleep_ready(uint64_t control, uint64_t status)
{
    assert(!stopped && !parked && !ready_count && plan.sleep == AML_STATIC_OK);
    assert(control == (plan.sleep_control ? 0 : UINT64_C(0x110000041)));
    assert(status == (plan.sleep_status ? 0 : UINT64_C(0x220000041)));
    ++ready_count;
    return register_fault != 1;
}

static bool sleep_write(uint64_t control, uint64_t status, uint8_t value)
{
    assert(stopped && parked && drained && ready_count == 1 && !write_count && validations);
    assert(control == (plan.sleep_control ? 0 : UINT64_C(0x110000041)));
    assert(status == (plan.sleep_status ? 0 : UINT64_C(0x220000041)));
    assert(value == (0x20 | (plan.type_a << 2)) && register_fault != 1);
    assert(records[turns-1].method == POWER_SLEEP_MMIO && records[turns-1].event == POWER_EXECUTE);
    ++write_count;
    return register_fault != 3;
}

static void memory_setup(void)
{
    reduced_setup();
    plan.sleep_control = plan.sleep_status = 0;
    plan.sleep_control_address = UINT64_C(0x110000041);
    plan.sleep_status_address = UINT64_C(0x220000041);
}

static void memory_sleep_cases(void)
{
    power_operations_t local = ops;
    local.sleep_ready = sleep_ready;
    local.sleep_write = sleep_write;
    local.revalidate = revalidate;
    for (unsigned layout = 0; layout < 3; ++layout) {
        for (unsigned preferred = 0; preferred < 2; ++preferred)
            for (unsigned available = 0; available < 2; ++available)
                for (unsigned fault = 0; fault < 4; ++fault) {
                    memory_setup();
                    if (layout == 1) {
                        plan.sleep_control = 0xa40;
                        plan.sleep_control_address = 0;
                    } else if (layout == 2) {
                        plan.sleep_status = 0xa41;
                        plan.sleep_status_address = 0;
                    }
                    local.prefer_firmware = preferred;
                    firmware_available = available;
                    register_fault = fault;
                    power_transition(POWER_SHUTDOWN, &plan, &local);
                    assert(ready_count == 1 && !out_count && !wake_acks && !sleep_reads);
                    if (!available && fault == 1) {
                        refused(POWER_TARGET_UNAVAILABLE, 0);
                        continue;
                    }
                    assert(parked && halted && calls == (available && (preferred || fault != 2)));
                    assert(write_count == (!fault || fault == 3) && waiting == !fault);
                    assert(records[0].method == (available && (preferred || fault == 1) ?
                           POWER_UEFI_SHUTDOWN : POWER_SLEEP_MMIO));
                    if (fault == 2) assert(records[turns-1].reason == POWER_INPUT_CHANGED);
                }
    }
#define REJECT_PAIR(change) do { memory_setup(); change; \
    power_transition(POWER_SHUTDOWN, &plan, &local); refused(POWER_NO_S5, 0); \
    assert(!ready_count && !write_count && !sleep_reads); } while (0)
    REJECT_PAIR(plan.sleep_control_address = 0);
    REJECT_PAIR(plan.sleep_status_address = 0);
    REJECT_PAIR(plan.sleep_status_address = plan.sleep_control_address);
    REJECT_PAIR(plan.sleep_control_address = UINT64_C(1) << 52);
    REJECT_PAIR(plan.sleep_control = 0xa40);
    REJECT_PAIR(plan.sleep_status = 0xa41);
    REJECT_PAIR(plan.reduced = false; plan.pm1a = 0x604);
    REJECT_PAIR(plan.reset_kind = ACPI_RESET_MMIO; plan.reset_address = plan.sleep_status_address);
    REJECT_PAIR(plan.sleep_control_address = 0; plan.sleep_control = 0x60);
    REJECT_PAIR(plan.sleep_status_address = 0; plan.sleep_status = 0x64);
    REJECT_PAIR(plan.sleep_control_address = 0; plan.sleep_control = plan.reset_port);
    REJECT_PAIR(plan.sleep_status_address = 0; plan.sleep_status = plan.reset_port);
#undef REJECT_PAIR
    memory_setup();
    plan.sleep = AML_STATIC_INCOMPLETE;
    power_transition(POWER_SHUTDOWN, &plan, &local);
    assert(calls == 1 && !ready_count && !write_count);
    memory_setup();
    local.sleep_write = NULL;
    power_transition(POWER_SHUTDOWN, &plan, &local);
    assert(calls == 1 && !ready_count && !write_count);
    memory_setup();
    power_transition(POWER_RESTART, &plan, &local);
    assert(!ready_count && !write_count && calls == 1);
}

static bool legacy_ready(void)
{
    assert(!halted && ready_count == parked);
    ++ready_count;
    return register_fault != 1 && (!parked || register_fault != 3);
}

static void legacy_reset(void)
{
    assert(ready_count == 2 && validations && parked && drained && !write_count);
    assert(records[turns-1].method == POWER_LEGACY_RESET && records[turns-1].event == POWER_EXECUTE);
    ++write_count;
}

static void legacy_cases(void)
{
    power_operations_t local = ops;
    local.revalidate = revalidate;
    local.legacy_ready = legacy_ready;
    local.legacy_reset = legacy_reset;
    local.reset_cpu = cpu_reset;
    for (unsigned preferred = 0; preferred < 2; ++preferred)
        for (unsigned fault = 0; fault < 4; ++fault) {
            firmware_boot();
            local.prefer_legacy = preferred;
            register_fault = fault;
            power_transition(POWER_RESTART, &plan, &local);
            assert(records[0].method == (preferred && fault != 1 ? POWER_LEGACY_RESET : POWER_ACPI_RESET));
            assert(halted && ready_count == 1u + (fault == 0 || fault == 3));
            assert(write_count == !fault && out_count == (fault != 2) && cpu_resets == (fault != 2));
            assert(calls == (fault != 2));
        }
    firmware_boot();
    power_transition(POWER_SHUTDOWN, &plan, &local);
    assert(!ready_count && !write_count && !cpu_resets && calls == 1);
}

static bool keyboard_delay(void)
{
    assert(plan.i8042 == ACPI_POWER_OK && !missing && !halted);
    assert((busy_after && parked) || polls <= busy);
    assert(!lost_spacing || spacings < lost_spacing);
    return ++spacings != lost_spacing;
}

static bool busy_before_pulse(void)
{
    assert(polls == 2 && !delays);
    busy = UINT32_MAX;
    return pulse_delay();
}

static void keyboard_clock_cases(void)
{
    power_operations_t local = ops;
    local.keyboard_delay = keyboard_delay;
    local.pulse_delay = pulse_delay;
    local.revalidate = revalidate;
    local.prefer_keyboard = true;
    for (unsigned last = 0; last < 2; ++last) {
        reset();
        plan.i8042 = ACPI_POWER_OK;
        busy = last ? 99999 : 0;
        power_transition(POWER_RESTART, &plan, &local);
        assert(spacings == busy && polls == busy + 21 && delays == 20);
        assert(out_count == 11 && output[0].address == 0x64 && output[10].address == 0xcf9);
    }
    for (unsigned loss = 0; loss <= 1; ++loss) {
        reset();
        plan.reset_port = 0x64;
        plan.i8042 = ACPI_POWER_OK;
        busy = 100000;
        lost_spacing = loss;
        power_transition(POWER_RESTART, &plan, &local);
        refused(POWER_KEYBOARD_BUSY, 0);
        assert(polls == 100000 && spacings == (loss ? 1 : 99999) && !delays);
    }
    reset();
    plan.reset_port = 0x64;
    plan.i8042 = ACPI_POWER_OK;
    busy = 6;
    lost_spacing = 2;
    lost_delay = 1;
    power_transition(POWER_RESTART, &plan, &local);
    assert(spacings == 2 && polls == 9 && delays == 1 && out_count == 1);
    assert(output[0].address == 0x64);

    reset();
    plan.reset_port = 0x64;
    plan.i8042 = ACPI_POWER_OK;
    missing = 1;
    power_transition(POWER_RESTART, &plan, &local);
    refused(POWER_KEYBOARD_BUSY, 0);
    assert(polls == 1 && !spacings && !delays);

    for (unsigned late = 0; late <= 1; ++late) {
        firmware_boot();
        plan.reset_port = 0x64;
        plan.i8042 = ACPI_POWER_OK;
        busy_after = !late;
        local.pulse_delay = late ? busy_before_pulse : pulse_delay;
        power_transition(POWER_RESTART, &plan, &local);
        assert(spacings == 99999 && polls == 100001 + late && delays == late);
        assert(!out_count && calls == 1 && halted && records[4].reason == POWER_KEYBOARD_BUSY);
    }
    firmware_boot();
    plan.i8042 = ACPI_POWER_OK;
    busy = 5;
    local.prefer_keyboard = false;
    local.pulse_delay = NULL;
    power_transition(POWER_RESTART, &plan, &local);
    assert(spacings == 5 && polls == 7 && !delays && out_count == 2);
    assert(output[0].address == 0xcf9 && output[1].address == 0x64);

    /* The panic entry keeps its original finite, clock-independent probe. */
    for (unsigned timeout = 0; timeout <= 1; ++timeout) {
        reset();
        assert(!power_keyboard_reset_ready(&plan, read8) && !polls);
        plan.i8042 = ACPI_POWER_OK;
        busy = 99999 + timeout;
        assert(power_keyboard_reset_ready(&plan, read8) == !timeout);
        assert(polls == 100000 && !spacings && !delays && !out_count);
    }
}

static bool invalidate_during_delay(void)
{
    assert(out_count == 1 && output[0].address == 0xcf9);
    register_fault = 2;
    return pulse_delay();
}

static void fallback_retry_cases(void)
{
    for (unsigned route = 0; route < 4; ++route) {
        bool legacy = route >= 2;
        for (unsigned fault = 0; fault < 3; ++fault) {
            firmware_boot();
            power_operations_t local = ops;
            local.pulse_delay = fault == 2 ? invalidate_during_delay : pulse_delay;
            local.revalidate = revalidate;
            local.reset_cpu = cpu_reset;
            if (legacy) {
                local.prefer_legacy = true;
                local.legacy_ready = legacy_ready;
                local.legacy_reset = legacy_reset;
                if (route == 3) register_fault = 3;
            } else if (route == 1) {
                plan.reduced = plan.warm_restart = true;
            } else {
                local.prefer_firmware = true;
            }
            if (fault == 1) lost_delay = 1;
            power_transition(POWER_RESTART, &plan, &local);
            assert(records[0].method == (legacy ? POWER_LEGACY_RESET :
                                         route ? POWER_UEFI_WARM : POWER_UEFI_RESET));
            assert(halted && ready_count == 2u * legacy && write_count == (route == 2));
            assert(calls == (!legacy || fault != 2) && cpu_resets == (fault != 2));
            assert(!polls && delays == 1 && out_count == (fault ? 1 : 2) && waiting == out_count);
            unsigned first = route == 3 ? 3 : 4;
            assert(records[first].event == POWER_FALLBACK && records[first].method == POWER_ACPI_RESET);
            assert(records[first].reason == (legacy ? POWER_TARGET_UNAVAILABLE : POWER_NO_EFFECT));
            for (unsigned i = 0; i < out_count; ++i) {
                unsigned at = first + 2 * i;
                assert(records[at].event == POWER_FALLBACK && records[at].method == POWER_ACPI_RESET);
                assert(records[at+1].event == POWER_EXECUTE && records[at+1].method == POWER_ACPI_RESET);
                assert(output[i].address == 0xcf9 && output[i].value == 6);
            }
            if (fault == 2) assert(records[turns-1].reason == POWER_INPUT_CHANGED);
        }
    }
    power_operations_t local = ops;
    local.prefer_firmware = true;
    local.pulse_delay = pulse_delay;
    local.revalidate = revalidate;
    local.reset_cpu = cpu_reset;
    firmware_boot();
    plan.i8042 = ACPI_POWER_OK;
    power_transition(POWER_RESTART, &plan, &local);
    assert(calls == 1 && out_count == 22 && delays == 41 && cpu_resets == 1);
    for (unsigned i = 0; i < out_count; ++i)
        assert(output[i].address == (i % 11 ? 0x64 : 0xcf9));
    local.register_ready = register_ready;
    local.register_write = register_write;
    for (unsigned kind = ACPI_RESET_MMIO; kind <= ACPI_RESET_PCI; ++kind) {
        external_reset(kind);
        power_transition(POWER_RESTART, &plan, &local);
        assert(calls == 1 && write_count == 1 && !out_count && !delays && cpu_resets == 1);
    }
}

int main(void)
{
    keyboard_clock_cases();
    fallback_retry_cases();
    memory_sleep_cases();
    retry_cases();
    legacy_cases();
    reduced_cases();
    preference_cases();
    sleep_cases();
    restart_cases();
    cancellation_cases();
    firmware_sleep_cases();
    firmware_reset_cases();
    firmware_boundary_cases();
    register_cases();
    terminal_cases();
    printf("POWER_SEQUENCE cases=%u status=PASS\n", cases);
    return 0;
}
