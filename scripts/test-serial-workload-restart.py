#!/usr/bin/env python3
"""Terminal-only restart with real C parser, UART drain and keyboard dispatch."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def run(out):
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    driver = (ROOT / 'kernel/src/drivers/serial.c').read_text()
    for old, new in [
        ('__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));', 'host_outb(port,val);'),
        ('__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));', 'ret=host_inb(port);'),
    ]:
        assert driver.count(old) == 1
        driver = driver.replace(old, new)
    uart = out / 'serial.actual.c'
    uart.write_text(driver)
    receiver = ROOT / 'kernel/src/shell/serial_workload_control.c'
    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
              '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_LOCK_VALIDATOR=1',
              '-DHOBBYOS_CONCURRENCY_MEASURE=1', '-DHOBBYOS_CONCURRENCY_WAKE_BATCHES=32',
              '-DHOBBYOS_SERIAL_WORKLOAD_CONTROL=1', '-DHOBBYOS_SERIAL_WORKLOAD_REBOOT=1',
              '-DHOBBYOS_SERIAL_WORKLOAD_IO=0x2f8', '-DHOBBYOS_WORKLOAD_BUILD=0x5678ULL',
              '-Ikernel/src/drivers', '-Ikernel/src/shell',
              'scripts/serial-workload-restart-host.c', 'kernel/src/shell/commands/cmd_tasktest.c',
              f'-DSERIAL_ACTUAL_SOURCE="{uart}"']
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')

    def execute(label, argv, success=True):
        r = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=45)
        (out / (label + '.out')).write_bytes(r.stdout)
        (out / (label + '.err')).write_bytes(r.stderr)
        (out / (label + '.json')).write_text(json.dumps(dict(argv=argv, exit=r.returncode)) + '\n')
        assert (r.returncode == 0) == success, (label, r.stderr.decode()[-2500:])
        print(label, 'PASS' if success else 'REJECTED', flush=True)

    def build(label, flags=(), source=receiver):
        binary = out / label
        execute(label + '-build', [*common, *flags, f'-DWORKLOAD_ACTUAL_SOURCE="{source}"', '-o', str(binary)])
        return binary

    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        binary = build(mode, flags)
        for test in range(18):
            execute(f'{mode}-{test}', [str(binary), str(test)])
    mutants = [
        ('terminal', 'return workload.finished && workload.next == 4', 'return true && workload.next == 4', 5),
        ('session', 'session == workload.session &&', 'true &&', 1),
        ('token', '!strncmp(line + 54, workload.terminal_request, 32)', 'true', 2),
        ('crc', 'crc == tasktest_transport_crc32(line, 86)', 'true', 3),
        ('once', '!workload.restart_consumed &&', 'true &&', 13),
        ('drain', 'if (idle == 1)', 'if (idle >= 0)', 11),
    ]
    for name, old, new, case in mutants:
        source = receiver.read_text()
        assert source.count(old) == 1
        changed = out / (name + '.c')
        changed.write_text(source.replace(old, new))
        binary = build('mutant-' + name, source=changed)
        execute('mutant-' + name + '-run', [str(binary), str(case)], success=False)
    (out / 'receipt.json').write_text(json.dumps(dict(status='PASS', executions=54,
        compiling_mutants_rejected=len(mutants), source_sha256=hashlib.sha256(receiver.read_bytes()).hexdigest(),
        authority='Actual C and hosted reset seam; physical reset and GRUB return remain unproved'), indent=2) + '\n')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    run(p.parse_args().output)
