#!/usr/bin/env python3
"""Run the power transition and terminal UART writer against scripted hardware."""
import argparse
import hashlib
import json
from pathlib import Path
import os
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', required=True, type=Path)
out = parser.parse_args().output.resolve()
os.umask(0o077)
out.mkdir(parents=True)
resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
inputs = ['kernel/src/power/power_sequence.c', 'kernel/src/power/power_sequence.h',
          'kernel/src/acpi/sleep.h', 'kernel/src/acpi/acpi.h', 'kernel/src/acpi/aml_static.h',
          'kernel/src/drivers/serial.c', 'scripts/power-sequence-host.c',
          'scripts/power-serial-host.c', 'scripts/test-power-sequence.py', 'kernel/src/power/efi_reset.h']


def hashes():
    return {name: hashlib.sha256((ROOT/name).read_bytes()).hexdigest() for name in inputs}


commands = []
sequence_cases = 482


def run(name, argv, reject=False):
    result = subprocess.run(argv, text=True, capture_output=True, timeout=25, cwd=ROOT,
                            env={**os.environ, 'ASAN_OPTIONS':'abort_on_error=1:detect_leaks=1',
                                 'UBSAN_OPTIONS':'halt_on_error=1'})
    (out/(name+'.out')).write_text(result.stdout)
    (out/(name+'.err')).write_text(result.stderr)
    commands.append(dict(name=name, argv=argv, exit=result.returncode))
    (out/'commands.json').write_text(json.dumps(commands, indent=2)+'\n')
    if reject:
        if result.returncode != -6 or 'Assertion' not in result.stderr:
            raise ValueError(name+' did not reach the expected assertion')
    elif result.returncode or result.stderr:
        raise ValueError(name+' failed '+result.stderr[:300])
    return result.stdout


initial = hashes()
serial = (ROOT/inputs[5]).read_text()
regs = serial[serial.index('enum\n{\n    UART_RBR_THR_DLL'):serial.index('#ifdef HOBBYOS_SERIAL_WORKLOAD_CONTROL',
              serial.index('#define UART_LSR_TEMT'))]
body = serial[serial.index('void serial_terminal_write('):serial.index('void serial_write_all(')]
writer = out/'terminal.actual.c'
writer.write_text(regs+body)
flags = ['gcc','-std=gnu11','-Wall','-Wextra','-Werror','-O2','-g','-fno-pie','-no-pie']
for mode, extra in [('normal', []), ('ubsan', ['-fsanitize=undefined','-fno-sanitize-recover=all']),
                    ('asan', ['-fsanitize=address','-fno-omit-frame-pointer'])]:
    for role, expected in [('sequence', f'POWER_SEQUENCE cases={sequence_cases} status=PASS'),
                           ('serial', 'POWER_TERMINAL status=PASS')]:
        label = mode+'-'+role
        binary = str(out/label)
        run(label+'-compile', flags+extra+['-DSERIAL_TERMINAL_SOURCE="'+str(writer)+'"',
                                         'scripts/power-'+role+'-host.c','-o',binary])
        if run(label, [binary]) != expected+'\n':
            raise ValueError('unexpected result '+label)

changes = {
    'pulse-bound': ('issued < KBC_PULSES', 'issued <= KBC_PULSES'),
    'pulse-timing': ('if (!timed && issued) break;', 'if (!timed && ops->pulse_delay) break;'),
    'spacing-last': ('i + 1 < POWER_INPUT_POLLS', 'i < POWER_INPUT_POLLS'),
    'spacing-clock': ('!delay()) delay = NULL;', '!delay()) return true;'),
    'spacing-omitted': ('p, ops->read8, ops->keyboard_delay', 'p, ops->read8, NULL'),
    'spacing-late': ('if (ops->pulse_delay && !keyboard_ready(ops, p)) break;', ''),
    'retry-after-uefi': ('if (!tried_reset && !tried_keyboard)',
                         'if (!tried_reset && !tried_keyboard && r->reason != POWER_NO_EFFECT)'),
    'retry-after-csm': ('if (!tried_reset && !tried_keyboard)',
                        'if (!tried_reset && !tried_keyboard && r->reason != POWER_TARGET_UNAVAILABLE)'),
    'retry-after-keyboard': ('if (!tried_reset && !tried_keyboard)', 'if (!tried_reset)'),
    'retry-after-chipset': ('tried_reset = true;\n            uint8_t state',
                            'tried_reset = false;\n            uint8_t state'),
    'retry-without-clock': ('if (ops->pulse_delay()) {\n                tried_keyboard',
                            'if (true) {\n                tried_keyboard'),
    'restart-only': ('r->request == POWER_RESTART && r->reason != POWER_INPUT_CHANGED',
                     'r->reason != POWER_INPUT_CHANGED'),
    'cf9-stage': ('base | 2u', 'base | 4u'),
    'register-unready': ('!ops->register_ready(plan)', '(!ops->register_ready(plan) && false)'),
    'register-changed': ('ops->revalidate && !ops->revalidate(r->request)',
                         'ops->revalidate && !ops->revalidate(r->request) && false'),
    'register-no-write': ('written = ops->register_write(p);', 'written = false;'),
    'firmware-first-return': ('if (!first_choice || !ops->revalidate) break;',
                              'if (first_choice || !ops->revalidate) break;'),
    'reduced-wake': ('write8(p->sleep_status, SLEEP_STATUS_WAKE)', 'write8(p->sleep_status, 0xff)'),
    'reduced-enable': ('SLEEP_CONTROL_ENABLE |', '0u |'),
    'reduced-type': ('p->type_a << SLEEP_CONTROL_TYPE_SHIFT', 'p->type_b << SLEEP_CONTROL_TYPE_SHIFT'),
    'reduced-ports': ('p->sleep_control != p->sleep_status', 'true'),
    'mixed-method': ('(p->sleep_control_address || p->sleep_status_address) ? POWER_SLEEP_MMIO',
                     'p->sleep_control_address ? POWER_SLEEP_MMIO'),
    'mixed-preflight': ('reduced_missing = (p->sleep_control_address || p->sleep_status_address) &&',
                        'reduced_missing = p->sleep_control_address &&'),
    'memory-pair': ('control != status &&', 'true &&'),
    'memory-truncation': ('sleep_write(p->sleep_control_address,', 'sleep_write((uint32_t)p->sleep_control_address,'),
    'memory-admission': ('!ops->sleep_ready(p->sleep_control_address,', 'ops->sleep_ready(p->sleep_control_address,'),
    'legacy-preference': ('legacy && ops->prefer_legacy &&', 'legacy && !ops->prefer_legacy &&'),
    'legacy-changed': ('if (ops->legacy_ready()) {', 'if (true) {'),
    'legacy-shutdown': ('request == POWER_RESTART && ops->legacy_reset', 'ops->legacy_reset'),
    'reduced-mixed': ('p->pm1a || p->pm1b || p->smi_port', 'p->pm1a || p->smi_port'),
    'mode-bound': ('i < POWER_MODE_POLLS', 'i <= POWER_MODE_POLLS'),
    'busy-input': ('if (!(status & 2u)) return true;', 'if (status & 2u) return true;'),
    'late-input': ('issued < KBC_PULSES && keyboard_ready(ops, p)',
                   'issued < KBC_PULSES && p != NULL'),
    'acpi-without-enable': ('if (a & ACPI_PM1_SCI_EN) return true;', 'if (a) return true;'),
    'sleep-bit': ('PM1_CONTROL_A, a | PM1_ENABLE', 'PM1_CONTROL_A, a & ~PM1_ENABLE'),
    'sleep-retry-enable': ('request->a | PM1_ENABLE', 'request->a'),
    'sleep-retry-drift': ('((b ^ request->b) & ~PM1_TYPE_MASK)', 'false'),
    'sleep-retry-clock': ('&& ops->sleep_retry_delay())', '&& !ops->sleep_retry_delay())'),
    'peer-count': ('r.parked != r.online - 1u', 'false'),
    'drain': ('if (!ops->drain_work())', 'if (false)'),
    'restore': ('if (!ops->restore())', 'if (false)'),
    'consumed': ('terminal_action(ops, &r, plan, firmware, legacy);',
                 'terminal_action(ops, &r, plan, firmware, legacy); power_claim = 0;'),
    'unrelated-bits': ('a & ~PM1_TYPE_MASK','a & 0u'),
    'wake-omitted': ('else if (ops->clear_wake) ops->clear_wake();', ''),
    'wake-before-sci': ('|| !(a & ACPI_PM1_SCI_EN)) return false;', ') return false;'),
    'firmware-unready': ('&& ops->firmware_ready();', '&& (ops->firmware_ready() || true);'),
    'firmware-kind': ('? EFI_RESET_SHUTDOWN :', '? EFI_RESET_COLD :'),
    'firmware-warm': ('? EFI_RESET_WARM :', '? EFI_RESET_COLD :'),
    'warm-ignore-cold': ('&& !ops->require_cold_reset', ''),
    'warm-no-quirk': ('ops->prefer_firmware || (p->reduced && p->warm_restart &&',
                      'ops->prefer_firmware || (false && p->warm_restart &&'),
    'firmware-conflict': ('p->sleep != AML_STATIC_ABSENT &&',
                          'p->sleep != AML_STATIC_ABSENT && p->sleep != AML_STATIC_CONFLICT &&'),
    'firmware-skipped': ('if (!firmware || r->reason == POWER_INPUT_CHANGED) break;',
                         'if (firmware || !firmware) break;'),
    'firmware-return': ('ops->firmware_reset(kind);\n            r->reason = POWER_NO_EFFECT;',
                        'ops->firmware_reset(kind);\n            r->reason = POWER_BUSY;'),
    'late-keyboard': ('else if (r->method == POWER_I8042)\n            r->reason = POWER_KEYBOARD_BUSY;',
                      'else if (r->method == POWER_I8042)\n            r->reason = POWER_INPUT_CHANGED;'),
}
sequence = (ROOT/inputs[0]).read_text()
host = (ROOT/inputs[6]).read_text()
for label, (old, new) in changes.items():
    if sequence.count(old) != 1:
        raise ValueError('source mismatch '+label)
    source = out/(label+'.c')
    source.write_text(host.replace('#include "../kernel/src/power/power_sequence.c"',
                                  sequence.replace(old, new)))
    binary = str(out/label)
    run(label+'-compile', flags+['-Ikernel/src/power',str(source),'-o',binary])
    run(label, [binary], reject=True)
if initial != hashes():
    raise RuntimeError('source changed')
receipt = dict(status='PASS_POWER_SEQUENCE', inputs=initial, executions=6, cases_per_mode=sequence_cases,
               mutations=list(changes), commands=len(commands))
(out/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
print(receipt['status'], receipt['commands'], 'commands')
