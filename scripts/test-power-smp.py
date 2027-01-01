#!/usr/bin/env python3
"""Check the actual x86 terminal rendezvous with simulated CPUs and HPET."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
POWER = 'kernel/src/power/power_smp.c'
REQUEST = 'kernel/src/smp/cpu_request.c'
UNITS = ['scripts/power-smp-host.c', 'kernel/src/core/interrupt_context.c',
         'kernel/src/core/task_metrics.c', 'kernel/src/smp/smp_topology.c',
         'kernel/src/smp/cpu_request_state.c', 'kernel/src/memory/tlb_interval.c']
FLAGS = ['gcc', '-O2', '-g', '-std=gnu11', '-ffunction-sections', '-fdata-sections',
         '-Wl,--gc-sections', '-Wall', '-Wextra', '-Werror', '-fno-builtin', '-fno-pie',
         '-no-pie', '-DHOBBYOS_ARCH_HOST_TEST', '-DHOBBYOS_POWER_SMP_HOST_TEST', '-pthread']
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = ['preflight', 'single', 'bsp', 'ap', 'capacity', 'retry', 'stale', 'request',
         'faults', 'watchdog']
REFUSE = '!power_smp_ready(&online)'
REJECT = 'ok == (fault == NORMAL)'
MUTANTS = {
    'pinned': (POWER, ' || preempt_count()', '', 'preflight', REFUSE),
    'exception': (POWER, 'cpu->exception_depth || ', '', 'preflight', REFUSE),
    'binding': (POWER, ' || g_cpus[slot].apic_id != cpu->apic_id', '', 'preflight', REFUSE),
    'stuck-clock': (POWER, 'if (now != plan->start)', 'if (true)', 'preflight', REFUSE),
    'not-initialized': (REQUEST, 'return __atomic_load_n(&g_request_initialized, __ATOMIC_ACQUIRE) &&',
                        'return', 'preflight', REFUSE),
    'sender': (REQUEST, '!__atomic_load_n(&g_request.owner, __ATOMIC_ACQUIRE) &&',
               'true &&', 'preflight', REFUSE),
    'publication': (REQUEST, '!__atomic_load_n(&g_request.active, __ATOMIC_ACQUIRE);',
                    'true;', 'preflight', REFUSE),
    'irq-if': (POWER, '!(interrupted_flags & 512u)', '!(interrupted_flags & 2u)',
               'bsp', '!enabled && here != initiator && expect_halt'),
    'deadline': (POWER, 'elapsed >= plan->ticks', 'elapsed > plan->ticks', 'single', REJECT),
    'second-limit': (POWER, 'stalled >= STALLED_LIMIT', 'stalled > STALLED_LIMIT',
                     'faults', 'qualified == STALLED_LIMIT'),
    'stale-ack': (POWER, '&confirmation[slot], __ATOMIC_ACQUIRE) == request',
                  '&confirmation[slot], __ATOMIC_ACQUIRE) != 0', 'stale', REJECT),
    'commit-after-cancel': (POWER, '(decide(request, POWER_COMMIT) & 3u) == POWER_COMMIT',
                            '(decide(request, POWER_COMMIT), true)', 'single', REJECT),
    'skip-final-security-check': (POWER, 'if (!services_idle()) return false;',
                                  'if (count != online - 1u && !services_idle()) return false;',
                                  'single', REJECT),
}


def run(output):
    out = output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(out), ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')

    def save(name, data):
        (out / (name + '.json')).write_text(json.dumps(data, indent=2) + '\n')

    def execute(work, name, argv, witness=None):
        args = list(map(str, argv))
        try:
            result = subprocess.run(args, cwd=work, env=env, capture_output=True, timeout=30)
            code, log, err = result.returncode, result.stdout, result.stderr
        except subprocess.TimeoutExpired as failure:
            code, log, err = 'TIMEOUT', failure.stdout or b'', failure.stderr or b''
        save(name, dict(cwd=str(work), argv=args, exit=code, witness=witness))
        (out / (name + '.out')).write_bytes(log)
        (out / (name + '.err')).write_bytes(err)
        lines = err.decode().splitlines()
        if witness:
            if code != 97 or log or not lines or any(s != 'failed: ' + witness for s in lines):
                raise ValueError((name, code, log[-500:], err[-900:]))
        elif code or err:
            raise ValueError((name, code, log[-500:], err[-900:]))
        return log.decode()

    deps = execute(ROOT, 'dependencies', [*FLAGS, '-MM', *UNITS])
    inputs = {'scripts/test-power-smp.py'}
    for token in deps.replace('\\\n', ' ').split():
        if not token.endswith(':'):
            inputs.add((ROOT / token).resolve().relative_to(ROOT).as_posix())
    source = out / 'sources'
    for name in sorted(inputs):
        (source / name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT / name, source / name)

    def hashes(directory):
        return {name: hashlib.sha256((directory / name).read_bytes()).hexdigest()
                for name in sorted(inputs)}

    initial = hashes(source)
    save('sources', initial)
    for mode, extra in MODES.items():
        binary = out / mode
        execute(source, mode + '-build', [*FLAGS, *extra, *UNITS, '-o', binary])
        for case in CASES:
            text = execute(source, mode + '-' + case, [binary, case])
            if text != f'POWER_SMP_HOST {case} status=PASS\n':
                raise ValueError((mode, case, text))
    for name, (unit, before, after, case, expected) in MUTANTS.items():
        stem = 'mutant-' + name
        work = out / 'mutants' / name
        shutil.copytree(source, work)
        path = work / unit
        original = path.read_text()
        if original.count(before) != 1:
            raise ValueError('ambiguous mutation ' + name)
        path.write_text(original.replace(before, after))
        execute(work, stem + '-build', [*FLAGS, *UNITS, '-o', out / stem])
        execute(work, stem, [out / stem, case], expected)
    if hashes(source) != initial or hashes(ROOT) != initial:
        raise ValueError('inputs changed during the campaign')
    summary = dict(status='PASS', cases=CASES, modes=list(MODES), executions=len(CASES)*len(MODES),
                   rejected=list(MUTANTS), authority='Actual SMP park, journal, request state, '
                   'HPET low-word and tick conversion. Hosted interrupt delivery, hardware and HLT.')
    save('receipt', summary)
    print(json.dumps(summary))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
