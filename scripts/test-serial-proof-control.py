#!/usr/bin/env python3
"""Quiescence, real reader concurrency and compiling causal controls."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def run(output):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    inputs={str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in
            [Path(__file__).resolve(),ROOT/'scripts/serial-proof-control-host.c',
             ROOT/'kernel/src/drivers/serial.c',ROOT/'kernel/src/shell/serial_console.c',
             ROOT/'kernel/src/shell/commands/cmd_tasktest.c',*sorted((ROOT/'kernel').rglob('*.h'))]}
    (output/'inputs.json').write_text(json.dumps(inputs,indent=2)+'\n')
    source = (ROOT / 'kernel/src/drivers/serial.c').read_text()
    for old, new in [
        ('__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));', 'host_outb(port,val);'),
        ('__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));', 'ret=host_inb(port);'),
    ]:
        assert source.count(old) == 1
        source = source.replace(old, new)
    actual = output / 'serial.actual.c'
    actual.write_text(source)
    console = ROOT / 'kernel/src/shell/serial_console.c'
    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
              '-pthread', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
              '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_IRQ_LATENCY=1',
              '-DHOBBYOS_SERIAL_CONSOLE=1', '-DHOBBYOS_SERIAL_PROOF_CONTROL=1',
              '-DHOBBYOS_SERIAL_PROOF_DIAGNOSTIC=1', '-DHOBBYOS_SERIAL_PROOF_ID=0x4321ULL',
              '-DHOBBYOS_SERIAL_IO=0x2f8', '-DHOBBYOS_SERIAL_BUILD=0x5678ULL',
              '-Ikernel/src/drivers', '-Ikernel/src/shell',
              'scripts/serial-proof-control-host.c',
              'kernel/src/shell/commands/cmd_tasktest.c']
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    rows = []

    def execute(label, argv, passing=True):
        result = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=30)
        (output / (label + '.out')).write_bytes(result.stdout)
        (output / (label + '.err')).write_bytes(result.stderr)
        (output / (label + '.json')).write_text(json.dumps(dict(argv=argv, exit=result.returncode))+'\n')
        assert (result.returncode == 0) == passing, (label, result.stderr.decode()[-3000:])
        if passing:
            assert not result.stderr, (label, result.stderr)
        print(label, 'PASS' if passing else 'REJECTED', flush=True)
        return result

    def compile_one(label, flags, path, driver=actual):
        binary = output / label
        execute(label + '-compile', [*common, *flags,
                f'-DSERIAL_ACTUAL_SOURCE="{driver}"',
                f'-DSERIAL_CONSOLE_ACTUAL_SOURCE="{path}"', '-o', str(binary)])
        return binary

    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        binary = compile_one(mode, flags, console)
        for case in range(8):
            result = execute(f'{mode}-{case}', [str(binary), str(case)])
            assert result.stdout.startswith(b'PASS ')
            rows.append(dict(mode=mode, case=case, sha256=hashlib.sha256(result.stdout).hexdigest()))
        execute(mode+'-handler-failed', [str(binary), '0', 'failed'])
        for case in ('tx-yield', 'tx-busy', 'tx-last', 'tx-absent'):
            execute(mode+'-'+case, [str(binary), '0', case])
    mutations = [
        ('on-cpu', '!row.on_cpu', 'true', 1),
        ('wait-object', 'row.wait_object_key == (uintptr_t)&link.resume', 'true', 2),
        ('generation', 'row.wait_generation &&', 'true &&', 3),
        ('wake-intent', 'row.wake_intent.stage == TASK_WAKE_INTENT_NONE', 'true', 4),
        ('active', 'row.wait_active &&', 'true &&', 5),
        ('blocked', 'row.state == TASK_BLOCKED', 'true', 6),
        ('exiting', '!row.exit_started', 'true', 7),
    ]
    for name, old, new, case in mutations:
        text = console.read_text()
        assert text.count(old) == 1
        mutated = output / (name+'.c')
        mutated.write_text(text.replace(old, new))
        binary = compile_one('mutant-'+name, [], mutated)
        execute('mutant-'+name+'-execute', [str(binary), str(case)], passing=False)
    old='if ((polls + 1u) % 1024u == 0) timer_sleep(1);'
    assert source.count(old)==1
    mutated=output/'no-proof-yield.c'
    mutated.write_text(source.replace(old,'if ((polls + 1u) % 1024u == 0) { }'))
    binary=compile_one('mutant-no-proof-yield', [], console, mutated)
    execute('mutant-no-proof-yield-execute', [str(binary), '0', 'tx-yield'], passing=False)
    receipt = dict(status='PASS', executions=39, causal_mutations=len(mutations)+1, cases=rows,
                   authority='Hosted reader concurrency and snapshot seam; no physical measurement')
    assert inputs=={p:hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in inputs}
    (output/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
