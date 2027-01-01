#include "power_sequence.h"
#include <stddef.h>

#define POWER_MODE_POLLS 200000u
#define POWER_INPUT_POLLS 100000u
#define POWER_EFFECT_POLLS 1000000u
#define PM1_TYPE_MASK (7u << 10)
#define PM1_ENABLE (1u << 13)
#define SLEEP_STATUS_WAKE (1u << 7)
#define SLEEP_CONTROL_ENABLE (1u << 5)
#define SLEEP_CONTROL_TYPE_SHIFT 2u
#define KBC_COMMAND 0x64u
#define KBC_RESET 0xfeu
#define KBC_PULSES 10u

static unsigned power_claim;

static void record(const power_operations_t *ops, power_record_t *r,
                   power_event_t event, uint32_t polls)
{
    r->event = event;
    r->polls = polls;
    ops->report(r);
}

static bool keyboard_input_ready(const acpi_power_plan_t *plan, uint8_t (*read8)(uint16_t),
                                 bool (*delay)(void))
{
    if (!plan || plan->i8042 != ACPI_POWER_OK || !read8) return false;
    for (unsigned i = 0; i < POWER_INPUT_POLLS; ++i) {
        uint8_t status = read8(KBC_COMMAND);
        if (status == UINT8_MAX) return false;
        if (!(status & 2u)) return true;
        /* Pace only busy samples. A lost clock leaves a finite read budget
         * and can never substitute for a clear input buffer. */
        if (delay && i + 1 < POWER_INPUT_POLLS && !delay()) delay = NULL;
    }
    return false;
}

bool power_keyboard_reset_ready(const acpi_power_plan_t *plan, uint8_t (*read8)(uint16_t))
{
    /* Panic must not depend on an operational HPET. */
    return keyboard_input_ready(plan, read8, NULL);
}

static bool keyboard_ready(const power_operations_t *ops, const acpi_power_plan_t *p)
{
    return keyboard_input_ready(p, ops->read8, ops->keyboard_delay);
}

static bool has_reset(const acpi_power_plan_t *p)
{
    if (p->reset != ACPI_POWER_OK) return false;
    if (p->reset_kind == ACPI_RESET_PORT)
        return !p->reset_address && p->reset_port && p->reset_port != 0x60u;
    return (p->reset_kind == ACPI_RESET_MMIO || p->reset_kind == ACPI_RESET_PCI) &&
           p->reset_address && !p->reset_port;
}

static power_method_t reset_method(const acpi_power_plan_t *p)
{
    if (p->reset_kind == ACPI_RESET_MMIO) return POWER_RESET_MMIO;
    if (p->reset_kind == ACPI_RESET_PCI) return POWER_RESET_PCI;
    return POWER_ACPI_RESET;
}

/* A model rule can only select a CF9 sequence if the firmware itself
 * advertises this exact register and a recognized hard reset value. */
static bool chipset_route(const power_operations_t *ops, const acpi_power_plan_t *p)
{
    return ops->prefer_cf9 && ops->pulse_delay && ops->revalidate &&
           power_cf9_advertised(p);
}

static bool select_reset(const power_operations_t *ops, power_record_t *r,
                         const acpi_power_plan_t *p)
{
    if (has_reset(p) && p->reset_port != KBC_COMMAND) {
        if (ops->prefer_keyboard && keyboard_ready(ops, p)) {
            r->method = POWER_I8042;
            r->port = KBC_COMMAND;
            return true;
        }
        r->method = chipset_route(ops, p) ? POWER_CHIPSET_RESET : reset_method(p);
        r->port = p->reset_port;
        return true;
    }
    if (p->i8042 != ACPI_POWER_OK) {
        r->reason = POWER_NO_RESET;
        return false;
    }
    r->method = POWER_I8042;
    r->port = KBC_COMMAND;
    if (!keyboard_ready(ops, p)) {
        r->reason = POWER_KEYBOARD_BUSY;
        return false;
    }
    return true;
}

static bool pm1_layout(const acpi_power_plan_t *p)
{
    if ((!p->pm1a && !p->pm1.address[0]) || (p->pm1a && p->pm1.address[0]) ||
        (p->pm1b && p->pm1.address[1]) || p->pm1a == UINT16_MAX || p->pm1b == UINT16_MAX)
        return false;
    for (unsigned i = 0; i < PM1_WORDS; ++i) {
        uint64_t target = p->pm1.address[i];
        if (!target) continue;
        if (target >> 52 || (target & (i < PM1_STATUS_A ? 1u : 3u))) return false;
        if (i >= PM1_STATUS_A && p->pm1.event_port[i - PM1_STATUS_A]) return false;
        for (unsigned j = 0; j < i; ++j)
            if (p->pm1.address[j] == target) return false;
    }
    return true;
}

static bool pm1_has_b(const acpi_power_plan_t *p)
{
    return p->pm1b || p->pm1.address[PM1_CONTROL_B];
}

static uint16_t read_control(const power_operations_t *ops, const acpi_power_plan_t *p,
                             unsigned bank)
{
    if (p->pm1.address[bank]) return ops->pm1_read(bank);
    return ops->read16(bank ? p->pm1b : p->pm1a);
}

static void write_control(const power_operations_t *ops, const acpi_power_plan_t *p,
                          unsigned bank, uint16_t value)
{
    if (p->pm1.address[bank]) ops->pm1_write(bank, value);
    else ops->write16(bank ? p->pm1b : p->pm1a, value);
}

static bool controls(const power_operations_t *ops, const acpi_power_plan_t *p,
                     uint16_t *a, uint16_t *b)
{
    *a = read_control(ops, p, PM1_CONTROL_A);
    *b = pm1_has_b(p) ? read_control(ops, p, PM1_CONTROL_B) : 0;
    return !((*a | *b) & PM1_ENABLE);
}

static bool prepare_sleep(const power_operations_t *ops, power_record_t *r,
                          const acpi_power_plan_t *p)
{
    uint16_t a, b;
    if (!controls(ops, p, &a, &b)) {
        r->reason = POWER_BAD_CONTROL;
        return false;
    }
    if (a & ACPI_PM1_SCI_EN) return true;
    if (p->smi != ACPI_POWER_OK || !p->smi_port || !p->acpi_enable) {
        r->reason = POWER_NO_MODE;
        return false;
    }
    r->port = p->smi_port;
    record(ops, r, POWER_MODE, POWER_MODE_POLLS);
    ops->write8(p->smi_port, p->acpi_enable);
    r->port = p->pm1a;
    for (unsigned i = 0; i < POWER_MODE_POLLS; ++i) {
        uint16_t value = read_control(ops, p, PM1_CONTROL_A);
        if (value & PM1_ENABLE) {
            r->reason = POWER_BAD_CONTROL;
            return false;
        }
        if (value & ACPI_PM1_SCI_EN) return true;
    }
    r->reason = POWER_MODE_TIMEOUT;
    return false;
}

static bool unavailable(acpi_power_status_t status)
{
    return status == ACPI_POWER_ABSENT || status == ACPI_POWER_NOT_ADVERTISED ||
           status == ACPI_POWER_UNSUPPORTED;
}

static void select_firmware(power_record_t *r)
{
    r->method = r->request == POWER_SHUTDOWN ? POWER_UEFI_SHUTDOWN : POWER_UEFI_RESET;
    r->port = 0;
}

/* Hardware-reduced ACPI replaces both PM1 controls with a single byte.
 * Each byte independently names a memory address or an I/O port. */
static bool reduced_plan_valid(const acpi_power_plan_t *p)
{
    if (p->pm1a || p->pm1b || p->smi_port || p->acpi_enable || p->smi == ACPI_POWER_OK)
        return false;
    uint64_t control = p->sleep_control_address, status = p->sleep_status_address;
    if (!!control == !!p->sleep_control || !!status == !!p->sleep_status)
        return false;
    if ((control || status) &&
        !(control != status && !((control | status) >> 52))) return false;
    if (p->reset_kind == ACPI_RESET_MMIO && p->reset_address &&
        (control == p->reset_address || status == p->reset_address)) return false;
    return (!p->sleep_control && !p->sleep_status) ||
           (p->sleep_control != p->sleep_status &&
            p->sleep_control != 0x60 && p->sleep_status != 0x60 &&
            p->sleep_control != KBC_COMMAND && p->sleep_status != KBC_COMMAND &&
            (!p->reset_port || (p->sleep_control != p->reset_port && p->sleep_status != p->reset_port)));
}

static power_method_t sleep_method(const acpi_power_plan_t *p)
{
    if (!p->reduced) return POWER_ACPI_S5;
    return (p->sleep_control_address || p->sleep_status_address) ? POWER_SLEEP_MMIO : POWER_ACPI_REDUCED;
}

/* Missing capabilities can use the independently validated firmware path.
 * Explicit conflicts, malformed registers and unexpected live control bits
 * still veto the request. No PM1 access is made for an incomplete S5. */
static bool prepare_action(const power_operations_t *ops, power_record_t *r,
                           const acpi_power_plan_t *p, bool firmware, bool legacy)
{
    if (legacy && ops->prefer_legacy &&
        (has_reset(p) || (unavailable(p->reset) &&
                         (unavailable(p->i8042) || p->i8042 == ACPI_POWER_OK)))) {
        r->method = POWER_LEGACY_RESET;
        record(ops, r, POWER_PLAN, 0);
        return true;
    }
    /* Hardware-reduced machines may not implement legacy reset paths.
     * Ask the firmware for a warm reboot when available. The model rule
     * may also prefer firmware on classic machines, which use cold reset.
     * A damaged reset descriptor is never an implicit permission. */
    if (firmware && r->request == POWER_RESTART &&
        (ops->prefer_firmware || (p->reduced && p->warm_restart &&
                                  !ops->prefer_keyboard && !ops->prefer_acpi && !chipset_route(ops, p))) &&
        (has_reset(p) ||
         (unavailable(p->reset) && (unavailable(p->i8042) || p->i8042 == ACPI_POWER_OK)))) {
        r->reason = POWER_PLATFORM_PREFERENCE;
        r->method = p->reduced && p->warm_restart && !ops->require_cold_reset && !ops->prefer_firmware ?
                    POWER_UEFI_WARM : POWER_UEFI_RESET;
        record(ops, r, POWER_PLAN, 0);
        return true;
    }
    if (r->request == POWER_RESTART) {
        if (select_reset(ops, r, p)) {
            record(ops, r, POWER_PLAN, 0);
            return true;
        }
        if (!unavailable(p->reset) &&
            !(p->reset == ACPI_POWER_OK && p->reset_port == KBC_COMMAND &&
              p->i8042 == ACPI_POWER_OK)) return false;
        if (p->i8042 != ACPI_POWER_OK && !unavailable(p->i8042)) return false;
        if (!firmware && (legacy || (ops->reset_cpu && ops->revalidate))) {
            r->method = legacy ? POWER_LEGACY_RESET : POWER_CPU_RESET;
            r->port = 0;
            record(ops, r, POWER_PLAN, 0);
            return true;
        }
    } else {
        r->reason = POWER_NO_S5;
        if (p->type_a > 7u || p->type_b > 7u) return false;
        if (p->control == ACPI_POWER_OK) {
            if (p->reduced) {
                if (acpi_pm1_uses_memory(&p->pm1) || !reduced_plan_valid(p)) return false;
            } else if (!pm1_layout(p) ||
                       p->sleep_control || p->sleep_status ||
                       p->sleep_control_address || p->sleep_status_address) {
                return false;
            }
        } else if (!unavailable(p->control)) {
            return false;
        }
        if (p->sleep == AML_STATIC_OK && p->control == ACPI_POWER_OK) {
            bool pm1_missing = acpi_pm1_uses_memory(&p->pm1) &&
                (!ops->pm1_ready || !ops->pm1_read || !ops->pm1_write || !ops->revalidate ||
                 !ops->pm1_ready(p));
            bool reduced_missing = (p->sleep_control_address || p->sleep_status_address) &&
                (!ops->sleep_ready || !ops->sleep_write || !ops->revalidate ||
                 !ops->sleep_ready(p->sleep_control_address, p->sleep_status_address));
            if (pm1_missing || reduced_missing) {
                r->reason = POWER_TARGET_UNAVAILABLE;
                if (!firmware) return false;
                select_firmware(r);
                record(ops, r, POWER_PLAN, 0);
                return true;
            }
            if (firmware && ops->prefer_firmware) {
                r->reason = POWER_PLATFORM_PREFERENCE;
                select_firmware(r);
                record(ops, r, POWER_PLAN, 0);
                return true;
            }
            if (p->reduced) {
                r->method = sleep_method(p);
                r->port = p->sleep_control;
                record(ops, r, POWER_PLAN, 0);
                return true;
            }
            r->method = POWER_ACPI_S5;
            r->port = p->pm1a;
            record(ops, r, POWER_PLAN, 0);
            if (prepare_sleep(ops, r, p)) return true;
            if (r->reason != POWER_MODE_TIMEOUT &&
                !(r->reason == POWER_NO_MODE && unavailable(p->smi))) return false;
        } else if (p->sleep != AML_STATIC_OK && p->sleep != AML_STATIC_ABSENT &&
                   p->sleep != AML_STATIC_INCOMPLETE && p->sleep != AML_STATIC_UNSUPPORTED) {
            return false;
        }
    }
    if (!firmware) return false;
    select_firmware(r);
    record(ops, r, POWER_PLAN, 0);
    return true;
}

/* Change only the sleep fields in the validated controls. Do not acknowledge
 * unrelated fixed events or clear GPE bytes owned by another subsystem. */
typedef struct { uint16_t a, b; } sleep_request_t;

static bool enter_sleep(const power_operations_t *ops, const acpi_power_plan_t *p,
                        sleep_request_t *request)
{
    uint16_t a, b;
    if (!controls(ops, p, &a, &b) || !(a & ACPI_PM1_SCI_EN)) return false;
    if (acpi_pm1_uses_memory(&p->pm1)) {
        for (unsigned i = 0; i < 2; ++i) {
            if (p->pm1.address[PM1_STATUS_A + i])
                ops->pm1_write(PM1_STATUS_A + i, 1u << 15);
            else if (p->pm1.event_port[i])
                ops->write16(p->pm1.event_port[i], 1u << 15);
        }
    } else if (ops->clear_wake) ops->clear_wake();
    a = (a & ~PM1_TYPE_MASK) | ((uint16_t)p->type_a << 10);
    b = (b & ~PM1_TYPE_MASK) | ((uint16_t)p->type_b << 10);
    *request = (sleep_request_t){a, b};
    write_control(ops, p, PM1_CONTROL_A, a);
    if (pm1_has_b(p)) write_control(ops, p, PM1_CONTROL_B, b);
    write_control(ops, p, PM1_CONTROL_A, a | PM1_ENABLE);
    if (pm1_has_b(p)) write_control(ops, p, PM1_CONTROL_B, b | PM1_ENABLE);
    return true;
}

/* Only repeat the final enable write. Recheck the live controls and
 * preserve unrelated bits. Never acknowledge wake events twice. */
static bool retry_sleep(const power_operations_t *ops, const acpi_power_plan_t *p,
                        const sleep_request_t *request)
{
    uint16_t a, b;
    if (!controls(ops, p, &a, &b) || !(a & ACPI_PM1_SCI_EN) ||
        ((a ^ request->a) & ~PM1_TYPE_MASK) ||
        (pm1_has_b(p) && ((b ^ request->b) & ~PM1_TYPE_MASK))) return false;
    write_control(ops, p, PM1_CONTROL_A, request->a | PM1_ENABLE);
    if (pm1_has_b(p)) write_control(ops, p, PM1_CONTROL_B, request->b | PM1_ENABLE);
    return true;
}

static bool keyboard_pulses(const power_operations_t *ops, const acpi_power_plan_t *p)
{
    unsigned issued = 0;
    while (issued < KBC_PULSES && keyboard_ready(ops, p)) {
        /* Losing the clock disables repetition. A controller that is
         * still ready can receive the original single reset pulse. */
        bool timed = ops->pulse_delay && ops->pulse_delay();
        if (!timed && issued) break;
        if (ops->pulse_delay && !keyboard_ready(ops, p)) break;
        ops->write8(KBC_COMMAND, KBC_RESET);
        ++issued;
        if (!timed || !ops->pulse_delay()) break;
    }
    return issued != 0;
}

static void terminal_action(const power_operations_t *ops, power_record_t *r,
                            const acpi_power_plan_t *p, bool firmware, bool legacy)
{
    bool tried_reset = false, tried_keyboard = false;
    sleep_request_t sleep = {0};
    bool second_sleep = false;
    bool retry = false;
    for (;;) {
        if (r->method == POWER_CPU_RESET) break;
        if (r->method == POWER_UEFI_RESET || r->method == POWER_UEFI_SHUTDOWN ||
            r->method == POWER_UEFI_WARM) {
            record(ops, r, POWER_EXECUTE, 0);
            efi_reset_kind_t kind = r->method == POWER_UEFI_SHUTDOWN ? EFI_RESET_SHUTDOWN :
                                    r->method == POWER_UEFI_WARM ? EFI_RESET_WARM : EFI_RESET_COLD;
            bool first_choice = r->reason == POWER_PLATFORM_PREFERENCE;
            ops->firmware_reset(kind);
            r->reason = POWER_NO_EFFECT;
            /* A returned preferred firmware call may still have a distinct
             * validated hardware route. Never call the firmware twice. */
            if (!first_choice || !ops->revalidate) break;
            if (!ops->revalidate(r->request)) {
                r->reason = POWER_INPUT_CHANGED;
                break;
            }
            firmware = false;
            if (r->request == POWER_RESTART) {
                if (!select_reset(ops, r, p)) break;
            } else {
                /* Only a complete sleep plan can prefer firmware over
                 * hardware. Never send SMI_CMD with peers parked. */
                if (p->sleep != AML_STATIC_OK || p->control != ACPI_POWER_OK) break;
                r->method = sleep_method(p);
                r->port = p->reduced ? p->sleep_control : p->pm1a;
            }
            record(ops, r, POWER_FALLBACK, POWER_EFFECT_POLLS);
            continue;
        }
        /* Device shutdown and CPU parking separate discovery from use.
         * Recheck the live table before each hardware attempt. */
        if (ops->revalidate && !ops->revalidate(r->request)) {
            r->reason = POWER_INPUT_CHANGED;
            break;
        }
        if (r->method == POWER_LEGACY_RESET) {
            legacy = false;
            if (ops->legacy_ready()) {
                record(ops, r, POWER_EXECUTE, 0);
                ops->legacy_reset();
            }
            /* A return means the final firmware check declined entry. */
            r->reason = POWER_TARGET_UNAVAILABLE;
            if (!ops->revalidate(POWER_RESTART)) {
                r->reason = POWER_INPUT_CHANGED;
                break;
            }
            if (!select_reset(ops, r, p)) {
                if (!firmware) break;
                select_firmware(r);
            }
            record(ops, r, POWER_FALLBACK, 0);
            continue;
        }
        bool written = false;
        record(ops, r, POWER_EXECUTE, POWER_EFFECT_POLLS);
        if (r->method == POWER_ACPI_S5) {
            written = second_sleep ? retry_sleep(ops, p, &sleep) : enter_sleep(ops, p, &sleep);
        } else if (r->method == POWER_SLEEP_MMIO || r->method == POWER_ACPI_REDUCED) {
            uint8_t request = (uint8_t)(SLEEP_CONTROL_ENABLE |
                                        (p->type_a << SLEEP_CONTROL_TYPE_SHIFT));
            /* No SCI_EN, SMI or PM1. WAK_STS is write-one-to-clear.
             * Reserved bits in the sleep request must stay zero. */
            if (r->method == POWER_SLEEP_MMIO) {
                written = ops->sleep_write(p->sleep_control_address, p->sleep_status_address, request);
                if (!written && !ops->revalidate(POWER_SHUTDOWN)) {
                    r->reason = POWER_INPUT_CHANGED;
                    break;
                }
            } else {
                ops->write8(p->sleep_status, SLEEP_STATUS_WAKE);
                ops->write8(p->sleep_control, request);
                written = true;
            }
        } else if (r->method == POWER_ACPI_RESET) {
            /* The first hardware attempt may follow a declined legacy
             * entry or a returned firmware call. Do not rearm a retry
             * after a chipset sequence, a keyboard pulse or a prior pass. */
            if (!tried_reset && !tried_keyboard)
                retry = ops->pulse_delay && ops->revalidate;
            tried_reset = true;
            ops->write8(r->port, p->reset_value);
            written = true;
        } else if (r->method == POWER_CHIPSET_RESET) {
            tried_reset = true;
            uint8_t state = ops->read8(p->reset_port);
            bool armed = false;
            if (state != UINT8_MAX && ops->pulse_delay()) {
                uint8_t base = state & (uint8_t)~0x0eu;
                ops->write8(p->reset_port, base | 2u);
                armed = true;
                if (ops->pulse_delay()) {
                    ops->write8(p->reset_port, base | p->reset_value);
                    written = true;
                }
            }
            /* After arming, a lost clock forbids an immediate second
             * write through the ACPI alias. Try only independent routes. */
            if (!armed || written) {
                if (written) ops->await_effect(POWER_EFFECT_POLLS);
                r->reason = POWER_NO_EFFECT;
                r->method = POWER_ACPI_RESET;
                record(ops, r, POWER_FALLBACK, POWER_EFFECT_POLLS);
                continue;
            }
        } else if (r->method == POWER_RESET_MMIO || r->method == POWER_RESET_PCI) {
            tried_reset = true;
            written = ops->register_write(p);
            if (!written && !ops->revalidate(r->request)) {
                r->reason = POWER_INPUT_CHANGED;
                break;
            }
        } else if (r->method == POWER_I8042) {
            tried_keyboard = true;
            written = keyboard_pulses(ops, p);
        }
        if (written) ops->await_effect(POWER_EFFECT_POLLS);
        if (written && r->method == POWER_ACPI_S5 && !second_sleep &&
            ops->revalidate && ops->sleep_retry_delay && ops->sleep_retry_delay()) {
            second_sleep = true;
            r->reason = POWER_NO_EFFECT;
            record(ops, r, POWER_FALLBACK, POWER_EFFECT_POLLS);
            continue;
        }
        /* A busy keyboard has received no command. Other admitted reset
         * methods remain independent. A changed PM1 control still vetoes
         * all further writes, including a firmware power-off request. */
        if (written)
            r->reason = POWER_NO_EFFECT;
        else if (r->method == POWER_I8042)
            r->reason = POWER_KEYBOARD_BUSY;
        else if (r->method == POWER_RESET_MMIO || r->method == POWER_RESET_PCI ||
                 r->method == POWER_CHIPSET_RESET || r->method == POWER_SLEEP_MMIO)
            r->reason = POWER_TARGET_UNAVAILABLE;
        else
            r->reason = POWER_INPUT_CHANGED;
        if (r->method == POWER_I8042 && !tried_reset && ops->prefer_keyboard &&
            has_reset(p) &&
            p->reset_port != KBC_COMMAND) {
            r->port = p->reset_port;
            r->method = reset_method(p);
            record(ops, r, POWER_FALLBACK, POWER_EFFECT_POLLS);
            continue;
        }
        if (tried_reset && !tried_keyboard && p->i8042 == ACPI_POWER_OK) {
            if (ops->revalidate && !ops->revalidate(POWER_RESTART)) {
                r->reason = POWER_INPUT_CHANGED;
                break;
            }
            r->port = KBC_COMMAND;
            r->method = POWER_I8042;
            record(ops, r, POWER_FALLBACK, POWER_INPUT_POLLS);
            if (keyboard_ready(ops, p)) continue;
            r->reason = POWER_KEYBOARD_BUSY;
        }
        /* Some controllers respond only on a second pass. Revalidate the
         * port and clock first. Do not repeat MMIO, PCI or sleep writes. */
        if (retry && tried_reset) {
            retry = false;
            if (ops->pulse_delay()) {
                tried_keyboard = false;
                r->port = p->reset_port;
                r->method = POWER_ACPI_RESET;
                record(ops, r, POWER_FALLBACK, POWER_EFFECT_POLLS);
                continue;
            }
        }
        if (!firmware || r->reason == POWER_INPUT_CHANGED) break;
        select_firmware(r);
        record(ops, r, POWER_FALLBACK, 0);
    }
    if (legacy && r->reason != POWER_INPUT_CHANGED && !ops->revalidate(POWER_RESTART))
        r->reason = POWER_INPUT_CHANGED;
    if (legacy && r->reason != POWER_INPUT_CHANGED && ops->legacy_ready()) {
        r->method = POWER_LEGACY_RESET;
        r->port = 0;
        record(ops, r, POWER_FALLBACK, 0);
        record(ops, r, POWER_EXECUTE, 0);
        ops->legacy_reset();
        r->reason = POWER_TARGET_UNAVAILABLE;
    }
    if (r->request == POWER_RESTART && r->reason != POWER_INPUT_CHANGED &&
        ops->reset_cpu && ops->revalidate && ops->revalidate(POWER_RESTART)) {
        if (r->method != POWER_CPU_RESET) {
            r->method = POWER_CPU_RESET;
            r->port = 0;
            record(ops, r, POWER_FALLBACK, 0);
        }
        record(ops, r, POWER_EXECUTE, 0);
        ops->reset_cpu();
        r->reason = POWER_NO_EFFECT;
    }
    record(ops, r, POWER_EMERGENCY, 0);
    ops->halt();
}

void power_transition(power_request_t request, const acpi_power_plan_t *plan,
                      const power_operations_t *ops)
{
    power_record_t r = { .request = request, .method = POWER_NO_METHOD, .reason = POWER_BUSY };
    unsigned idle = 0;
    if (!__atomic_compare_exchange_n(&power_claim, &idle, 1u, false,
                                     __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
        record(ops, &r, POWER_REFUSE, 0);
        return;
    }
    if (!plan || (request != POWER_RESTART && request != POWER_SHUTDOWN)) {
        r.reason = POWER_NO_PLAN;
        goto refuse;
    }
    if (!ops->ready(&r.online) || !r.online) {
        r.reason = POWER_NO_CPUS;
        goto refuse;
    }
    bool firmware = ops->firmware_reset && ops->firmware_ready && ops->firmware_ready();
    acpi_power_plan_t local;
    if (request == POWER_RESTART && plan->reset == ACPI_POWER_OK &&
        plan->reset_kind != ACPI_RESET_PORT) {
        if (!has_reset(plan)) {
            r.reason = POWER_NO_RESET;
            goto refuse;
        }
        if (!ops->register_ready || !ops->register_write || !ops->revalidate ||
            !ops->register_ready(plan)) {
            /* Keep the immutable capability for diagnostics. Only this
             * request falls back to independent keyboard/firmware routes. */
            local = *plan;
            local.reset = ACPI_POWER_UNSUPPORTED;
            plan = &local;
        }
    }
    bool legacy = request == POWER_RESTART && ops->legacy_reset && ops->legacy_ready &&
                  ops->revalidate && ops->legacy_ready();
    if (!prepare_action(ops, &r, plan, firmware, legacy)) goto refuse;
    if (!ops->stop_devices()) {
        r.reason = POWER_DEVICE_BUSY;
        goto refuse;
    }
    if (!ops->drain_work()) {
        r.reason = POWER_QUEUE_BUSY;
        goto restore;
    }
    record(ops, &r, POWER_DRAINED, 0);
    if (!ops->park(&r.online, &r.parked)) {
        r.reason = POWER_CPUS_BUSY;
        goto restore;
    }
    /* No sleep, scheduler, normal console, locks or allocation from here. */
    if (!r.online || r.parked != r.online - 1u) {
        r.reason = POWER_CPUS_BUSY;
        record(ops, &r, POWER_EMERGENCY, 0);
        ops->halt();
        return;
    }
    record(ops, &r, POWER_PARKED, 0);
    terminal_action(ops, &r, plan, firmware, legacy);
    return;

restore:
    if (!ops->restore()) r.reason = POWER_RESTORE_FAILED;
refuse:
    record(ops, &r, POWER_REFUSE, 0);
    __atomic_store_n(&power_claim, 0, __ATOMIC_RELEASE);
}
