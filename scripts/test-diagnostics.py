#!/usr/bin/env python3
"""Test the bounded diagnostic reporter with the real kernel formatter."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parents[1]
CORE = Path('kernel/src/core')
REPORT = CORE/'diagnostics.c'
FORMAT = Path('kernel/src/libc/string.c')
HOST = Path('scripts/diagnostics-host.c')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = ('normal','valid','truncated','display','driver','keyboard',
         'runtime','busy','pci','reentry','format','incomplete','tie')
MUTATIONS = (
    ('partial', 'if (changing || tied)', 'if (tied)', 'incomplete','!strstr(tx,'),
    ('tie', 'tied = true;', 'tied = false;', 'tie','!strstr(tx,'),
    ('offline', 'ready ? rx_profile() : "off"', 'rx_profile()', 'runtime','reason=runtime-incomplete'),
    ('publish', 'automatic && !reason', 'automatic && reason', 'normal','!*tx && !*screen'),
    ('firmware', 'source=firmware', 'source=current', 'valid', 'source=firmware'),
    ('unknown', r'cause=unknown\n', r'cause=firmware\n', 'valid', 'cause=unknown'),
    ('display', 'video && !automatic', '!automatic', 'display', '!*screen && !strcmp(tx,framed)'),
    ('timestamp', 'd->failure_ns > last->failure_ns', 'd->failure_ns < last->failure_ns',
     'driver', 'source=current owner=29'),
    ('generation', '(unsigned long long)last->failure_generation', '(unsigned long long)last->generation',
     'driver', 'owner=29 generation=3 failure=driver'),
    ('inventory', ' || w->pci.omitted','', 'pci', 'reason=pci-incomplete'),
    ('blank', '!devices && !changing', '!devices', 'busy', '!strstr(tx,'),
    ('global', 'global_free=busy', 'global_free=0','busy', 'global_free=busy'),
    ('overflow', '(size_t)n >= sizeof(reserve.line)', '(size_t)n > 900', 'format', 'cmd_diag(1,NULL)==1'),
    ('mask', 'else if (!ps2 && !usb)', 'else if (!ps2 || !usb)', 'keyboard', 'mode=normal'),
    ('recursion', 'if (__atomic_exchange_n(&in_use, 1, __ATOMIC_ACQUIRE))',
     'if (__atomic_exchange_n(&in_use, 1, __ATOMIC_ACQUIRE) > 1)', 'reentry', 'cmd_diag(1,NULL)==1'),
)


def run(output):
    output = output.resolve()
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    files = [HOST, REPORT, FORMAT, Path('scripts/test-diagnostics.py')]
    files += sorted(p.relative_to(ROOT) for base in ('kernel', 'shared') for p in (ROOT/base).rglob('*.h'))

    def inventory():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in files}

    def execute(label, cmd, expected=None):
        cmd = [str(value) for value in cmd]
        r = subprocess.run(cmd, cwd=ROOT, env=env, timeout=30, capture_output=True)
        (output/(label+'.json')).write_text(json.dumps(dict(argv=cmd, exit=r.returncode))+'\n')
        (output/(label+'.out')).write_bytes(r.stdout)
        (output/(label+'.err')).write_bytes(r.stderr)
        if expected is None:
            ok = not r.returncode and not r.stderr
        else:
            ok = (r.returncode == -signal.SIGABRT and expected.encode() in r.stderr and
                  b'Assertion' in r.stderr and not r.stdout)
        if not ok:
            raise ValueError((label, expected, r.returncode, r.stderr[-1000:]))
        return r.stdout.decode('ascii')

    initial = inventory()
    (output/'sources.json').write_text(json.dumps(initial, indent=2)+'\n')
    flags = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
             '-fno-pie', '-no-pie', '-DHOBBYOS_MAX_CPUS=2048u', '-DHOBBYOS_IRQ_LATENCY=0',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-fno-builtin',
             '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_SERIAL_CONSOLE=1', '-iquote', CORE]
    records = {}
    for mode, options in MODES.items():
        binary = output/mode
        execute(mode+'-build', [*flags, *options, HOST, FORMAT, '-o', binary])
        records[mode] = {}
        for name in CASES:
            text = execute(mode+'-'+name, [binary, name])
            if text != f'DIAGNOSTICS case={name} PASS\n':
                raise ValueError((mode, name, text))
            records[mode][name] = text.strip()

    rejected = {}
    for name, before, after, case, reason in MUTATIONS:
        body = (ROOT/REPORT).read_text()
        if body.count(before) != 1:
            raise ValueError(('mutation source', name))
        mutant = output/(name+'.c')
        mutant.write_text(body.replace(before, after))
        binary = output/('fault-'+name)
        execute('fault-'+name+'-build', [*flags, f'-DREPORT_UNIT="{mutant}"', HOST, FORMAT, '-o', binary])
        execute('fault-'+name, [binary, case], reason)
        rejected[name] = dict(source=str(REPORT), case=case, assertion=reason)
    if inventory() != initial:
        raise ValueError('inputs changed during execution')
    result = dict(status='PASS', controllers=2, guest_boots=0, actual_executions=len(MODES)*len(CASES),
                  builds=records, refused_mutations=rejected,
                  authority='Actual reporter and formatter. Observation sources and output sinks substituted.')
    (output/'results.json').write_text(json.dumps(result, indent=2)+'\n')
    print(f'DIAGNOSTICS PASS {len(CASES)} cases x {len(MODES)} builds, {len(rejected)} refused mutations')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', required=True, type=Path, help='new directory for binaries and logs')
    run(parser.parse_args().output)
