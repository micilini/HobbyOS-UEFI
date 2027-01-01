#!/usr/bin/env python3
"""Exercise the actual x86 UART driver and formatter with a register-level host model."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
DRIVER = 'kernel/src/drivers/serial.c'
HOST = 'scripts/kernel-serial-host.c'
CASES = ('spcr', 'duplicate', 'busy', 'absent', 'line', 'last', 'tx', 'panic',
         'fallback', 'missing', 'count', 'header', 'invalid', 'legacy', 'empty', 'full')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
PROFILES = {
    'prod': (['-DHOBBYOS_KERNEL_SERIAL_DEV_PORTS=1'], CASES),
    'legacy': (['-DHOBBYOS_KERNEL_SERIAL_DEV_PORTS=0'], ('legacy',)),
    'console': (['-DHOBBYOS_KERNEL_SERIAL_DEV_PORTS=1', '-DHOBBYOS_SELFTEST=1',
                 '-DHOBBYOS_SERIAL_CONSOLE=1'], ('duplicate', 'tx')),
    'workload': (['-DHOBBYOS_KERNEL_SERIAL_DEV_PORTS=1', '-DHOBBYOS_SELFTEST=1',
                  '-DHOBBYOS_SERIAL_WORKLOAD_CONTROL=1'], ('duplicate', 'tx')),
}
MUTANTS = {
    'fifo-reset': ('if (!port->inherited) {', 'if (true) {', 'spcr'),
    'duplicate': ('port->base == base && port->status != UART_INVALID',
                  'port->base == base && port->status == UART_INVALID', 'duplicate'),
    'source': ('port->sources |= sources;', 'port->sources = sources;', 'duplicate'),
    'repeat': ('if (g_serial_inited) return;', 'if (false) return;', 'spcr'),
    'absent': ('if (status == 0xff) return UART_ABSENT;', 'if (status == 0xff) return UART_ACTIVE;', 'absent'),
    'limit': ('poll < UART_NORMAL_POLL_LIMIT;', 'poll <= UART_NORMAL_POLL_LIMIT;', 'busy'),
    'newline': ('if (g_serial_dead[idx])', "if (g_serial_dead[idx] && c != '\\n')", 'tx'),
}


def replace_once(text, before, after):
    if text.count(before) != 1:
        raise ValueError(f'Expected one substitution site for {before!r}')
    return text.replace(before, after)


def sources():
    files = [ROOT / DRIVER, ROOT / HOST, Path(__file__).resolve(),
             ROOT / 'kernel/src/libc/string.c', *sorted((ROOT / 'kernel').rglob('*.h')),
             *sorted((ROOT / 'shared').rglob('*.h'))]
    return {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in files}


def run(out):
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1', TMPDIR=str(out), LC_ALL='C')
    hashes = sources()
    (out / 'sources.json').write_text(json.dumps(hashes, indent=2)+'\n')
    driver = (ROOT / DRIVER).read_text()
    driver = replace_once(driver, '__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));',
                          'host_outb(port,val);')
    driver = replace_once(driver, '__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));',
                          'ret=host_inb(port);')
    actual = out / 'serial.actual.c'
    actual.write_text(driver)
    flags = ['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-g', '-fno-builtin',
             '-ffunction-sections', '-fdata-sections', '-fno-pie', '-no-pie',
             '-DHOBBYOS_IRQ_LATENCY=0', '-DHOBBYOS_MAX_CPUS=2048u', '-Ikernel/src/drivers']

    def execute(name, argv, rejection=False):
        args = list(map(str, argv))
        result = subprocess.run(args, capture_output=True, env=env, cwd=ROOT, timeout=20)
        (out / (name+'.out')).write_bytes(result.stdout)
        (out / (name+'.err')).write_bytes(result.stderr)
        (out / (name+'.json')).write_text(json.dumps(dict(argv=args, exit=result.returncode))+'\n')
        if rejection:
            if result.returncode != -signal.SIGABRT or b'Assertion' not in result.stderr:
                raise ValueError(f'{name} was not rejected by a C assertion')
        elif result.returncode or result.stderr:
            raise ValueError(f'{name} failed {result.returncode}: {result.stderr[-1000:]!r}')
        return result.stdout

    obj = out / 'production.o'
    execute('prod-object', [*flags, '-ffreestanding', '-mno-red-zone',
                            *PROFILES['prod'][0], '-c', DRIVER, '-o', obj])
    symbols = execute('prod-symbols', ['nm', obj])
    if any(s in symbols for s in (b'serial_console_', b'serial_workload_', b'serial_proof_')):
        raise ValueError('Unexpected laboratory surface on production driver')

    def build(label, mode, options, source):
        binary = out / label
        execute(label+'-build', [*flags, *MODES[mode], *options, '-Wl,--gc-sections',
                                 f'-DSERIAL_ACTUAL_SOURCE="{source}"', HOST,
                                 out / (mode+'-format.o'), '-o', binary])
        return binary

    results = {}
    completed = 0
    for mode in MODES:
        # Keep the kernel formatter; leave hosted libc string routines alone.
        rename = ['-D'+name+'=kernel_'+name for name in ('strlen', 'strcmp', 'strncmp',
                                                          'strchr', 'strcpy', 'strcat')]
        execute(mode+'-format', [*flags, *MODES[mode], *rename, '-c', 'kernel/src/libc/string.c',
                                 '-o', out / (mode+'-format.o')])
        for profile, (options, cases) in PROFILES.items():
            label = mode+'-'+profile
            binary = build(label, mode, options, actual)
            for case in cases:
                data = execute(label+'-'+case, [binary, case])
                if f'kernel UART {case} PASS '.encode() not in data:
                    raise ValueError(f'{label} {case} missing result')
                reference = results.setdefault((profile, case), data)
                if data != reference:
                    raise ValueError(f'{label} {case} differs from normal run')
                completed += 1
            print(label, len(cases), 'PASS', flush=True)
    for name, (old, new, case) in MUTANTS.items():
        label = 'mutant-'+name
        changed = out / (label+'.c')
        changed.write_text(replace_once(driver, old, new))
        binary = build(label, 'normal', PROFILES['prod'][0], changed)
        execute(label+'-run', [binary, case], rejection=True)
        print(label, 'REJECTED', flush=True)
    if hashes != sources():
        raise ValueError('Source inputs changed')
    receipt = dict(status='PASS', cases=completed, rejected_mutants=len(MUTANTS),
                   authority='Hosted UART register model and exact poll counts. No hardware timing.')
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(json.dumps(receipt))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
