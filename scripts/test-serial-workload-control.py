#!/usr/bin/env python3
"""Actual C transport, genuine shell dispatch and independent byte-stream replay."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
from serial_workload_control import records, streams

ROOT = Path(__file__).resolve().parents[1]


def run(output):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    driver = (ROOT / 'kernel/src/drivers/serial.c').read_text()
    for old, new in [
        ('__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));', 'host_outb(port,val);'),
        ('__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));', 'ret=host_inb(port);'),
    ]:
        assert driver.count(old) == 1
        driver = driver.replace(old, new)
    actual = output / 'serial.actual.c'
    actual.write_text(driver)
    receiver = ROOT / 'kernel/src/shell/serial_workload_control.c'
    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
              '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_LOCK_VALIDATOR=1',
              '-DHOBBYOS_CONCURRENCY_MEASURE=1', '-DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32',
              '-DHOBBYOS_SERIAL_WORKLOAD_CONTROL=1', '-DHOBBYOS_SERIAL_WORKLOAD_IO=0x2f8',
              '-DHOBBYOS_WORKLOAD_BUILD=0x5678ULL', '-Ikernel/src/drivers', '-Ikernel/src/shell',
              'scripts/serial-workload-control-host.c', 'kernel/src/shell/commands/cmd_tasktest.c']
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')

    def execute(label, argv, expected=True):
        result = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=45)
        (output / (label + '.out')).write_bytes(result.stdout)
        (output / (label + '.err')).write_bytes(result.stderr)
        (output / (label + '.json')).write_text(json.dumps(dict(argv=argv, exit=result.returncode)) + '\n')
        assert (result.returncode == 0) == expected, (label, result.stderr.decode()[-3000:])
        print(label, 'PASS' if expected else 'REJECTED', flush=True)
        return result

    def compile_one(name, flags, source=receiver, uart=actual, shell=None):
        binary = output / name
        if shell is not None:
            flags = [*flags, f'-DSHELL_ACTUAL_SOURCE="{shell}"']
        execute(name + '-compile', [*common, *flags, f'-DSERIAL_ACTUAL_SOURCE="{uart}"',
                                   f'-DWORKLOAD_ACTUAL_SOURCE="{source}"', '-o', str(binary)])
        return binary

    rows = []
    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        binary = compile_one(mode, flags)
        for scenario in range(14):
            result = execute(f'{mode}-{scenario}', [str(binary), str(scenario)])
            assert not result.stderr
            observed = streams(result.stdout)
            expected = 0 if scenario in (5, 10) else 1 if scenario in (6, 7, 8) else 3
            assert len(observed) == expected
            assert all(row['status'] == (7 if scenario == 7 else 0) and
                       row['same_owner'] == (0 if scenario == 8 else 1) for row in observed)
            if scenario == 0:
                assert observed[0]['bytes'] > 1048576
            rows.append(dict(mode=mode, scenario=scenario, streams=observed,
                             sha256=hashlib.sha256(result.stdout).hexdigest()))

    controls = [
        ('crc', 'crc != tasktest_transport_crc32(line, 55)', 'false', 1),
        ('order', 'r->sequence != workload.next', 'false', 2),
        ('session', 'r->session != workload.session', 'false', 3),
        ('owner', '!owner ||', 'false ||', 5),
    ]
    for name, old, new, scenario in controls:
        source = receiver.read_text()
        assert source.count(old) == 1
        changed = output / (name + '.c')
        changed.write_text(source.replace(old, new))
        flags = ['-Wno-unused-variable'] if name == 'owner' else []
        binary = compile_one('mutant-' + name, flags, changed)
        execute('mutant-' + name + '-run', [str(binary), str(scenario)], expected=False)

    handoff_controls = [
        ('handoff-missing', receiver,
         'workload.finished = r->session &&', 'workload.finished = false && r->session &&', 11),
        ('handoff-premature', receiver,
         'workload.next == 4 &&\n                workload.completed == 3', 'true', 13),
        ('reserved-prompt', ROOT / 'kernel/src/shell/shell.c',
         'g_shell_active = false;\n    g_cursor_visible = false;',
         'g_shell_active = true;\n    g_cursor_visible = true;', 10),
        ('queued-keys', ROOT / 'kernel/src/shell/shell.c',
         'for (uint32_t i = 0; i < workload_input.default_queue.count;',
         'for (uint32_t i = workload_input.default_queue.count; i < workload_input.default_queue.count;', 12),
    ]
    for name, original, old, new, scenario in handoff_controls:
        source = original.read_text()
        assert source.count(old) == 1
        changed = output / (name + '.c')
        changed.write_text(source.replace(old, new))
        binary = compile_one('mutant-' + name, [], changed) if original == receiver else \
                 compile_one('mutant-' + name, [], shell=changed)
        execute('mutant-' + name + '-run', [str(binary), str(scenario)], expected=False)

    raw = (output / 'normal-0.out').read_bytes()
    parsed = records(raw)
    stream = streams(raw, parsed)[0]
    rejected = []
    variants = {
        'payload-bit': raw[:stream['start']] + bytes([raw[stream['start']] ^ 1]) + raw[stream['start'] + 1:],
        'payload-short': raw[:stream['start']] + raw[stream['start'] + 1:],
        'end-missing': raw[:next(row['start'] for row in parsed if row['fields'][1] == 'E')],
        'control-crc': raw.replace(b'@W1 E ', b'@W1 F ', 1),
        'repeated-end': raw + raw[next(row['start'] for row in parsed if row['fields'][1] == 'E'):
                                next(row['end'] for row in parsed if row['fields'][1] == 'E')],
    }
    for name, data in variants.items():
        try:
            streams(data)
        except (ValueError, UnicodeError):
            rejected.append(name)
        else:
            raise AssertionError('accepted damaged wire: ' + name)
    receipt = dict(status='PASS', executions=len(rows),
                   causal_mutations=len(controls) + len(handoff_controls),
                   damaged_streams_rejected=rejected, cases=rows,
                   authority='Actual C transport and shell; workload/physical qualification not supplied')
    (output / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
