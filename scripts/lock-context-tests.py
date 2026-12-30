#!/usr/bin/env python3
"""Check the real emergency-context adapter against migration delivery."""
import argparse
import os
from pathlib import Path
import subprocess
import memory_evidence as E

MESSAGE = 'PASS actual adapter context: cases=7 migration=deferred flags=exact emergency=independent\n'


def verify(directory):
    directory = Path(directory)
    import json
    result = json.loads((directory/'result.json').read_text())
    E.require(result['status'] == 'PASS_ACTUAL_C' and result['executions'] == 3 and
              result['cases_per_execution'] == 7 and len(result['mutants']) == 4,
              'LOCK_CONTEXT_POPULATION')
    for name, digest in result['inputs'].items():
        E.require(E.sha(E.ROOT/name) == digest, 'LOCK_CONTEXT_SOURCE: '+name)
    mutants = {row['name']: row for row in result['mutants']}
    for row in result['commands']:
        log = directory/row['log']
        E.require(E.sha(log) == row['sha256'], 'LOCK_CONTEXT_LOG')
        if row['name'].endswith('-compile'):
            E.require(row['exit'] == 0, 'LOCK_CONTEXT_COMPILE')
        elif row['name'] in ('normal-execute', 'ubsan-execute', 'asan-execute'):
            E.require(row['exit'] == 0 and log.read_text() == MESSAGE, 'LOCK_CONTEXT_POSITIVE')
        else:
            mutant = mutants[row['name'].removesuffix('-execute')]
            E.require(row['exit'] == 1 and log.read_text() == 'REJECT '+mutant['reason']+'\n' and
                      E.sha(directory/mutant['source']) == mutant['sha256'], 'LOCK_CONTEXT_MUTANT')
    E.require(len(result['commands']) == 14, 'LOCK_CONTEXT_COMMAND_COUNT')
    return result


def run(directory):
    directory = Path(directory).resolve()
    directory.mkdir(parents=True, exist_ok=False)
    inputs = ['kernel/src/core/lock_validator.c', 'scripts/tests/lock_context_identity_test.c',
              'scripts/lock-context-tests.py']
    inputs += [p.relative_to(E.ROOT).as_posix() for p in (E.ROOT/'kernel/src').rglob('*.h')]
    hashes = {p: E.sha(E.ROOT/p) for p in inputs}
    base = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
            '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections',
            '-DHOBBYOS_IRQ_LATENCY=1', '-DHOBBYOS_LOCK_VALIDATOR=1']
    commands = []

    def command(name, argv, expected, output=None):
        p = subprocess.run(argv, cwd=E.ROOT, capture_output=True, text=True, timeout=30,
                           env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
                                    UBSAN_OPTIONS='halt_on_error=1'))
        log = directory/(name+'.log')
        log.write_text(p.stdout+p.stderr)
        row = {'name': name, 'argv': list(map(str, argv)), 'exit': p.returncode,
               'log': log.name, 'sha256': E.sha(log)}
        commands.append(row)
        E.write(directory/(name+'.json'), row)
        E.require(p.returncode == expected and (output is None or log.read_text() == output),
                  'LOCK_CONTEXT_EXECUTION: '+name+' '+log.read_text()[-1000:])

    def compile_run(name, include, flags, expected, output):
        binary = directory/name
        command(name+'-compile', base+flags+['-iquote', str(include), '-iquote',
                str(E.ROOT/'kernel/src/core'), str(E.ROOT/inputs[1]),
                '-Wl,--gc-sections', '-o', str(binary)], 0)
        command(name+'-execute', [str(binary)], expected, output)

    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined']),
                        ('asan', ['-fsanitize=address'])]:
        compile_run(mode, E.ROOT/'kernel/src/core', flags, 0, MESSAGE)
    text = (E.ROOT/inputs[0]).read_text()
    start = text.index('void lock_validator_context_guard(void)')
    end = text.index('\nstatic lock_context_t context(', start)
    guard = text[start:end]
    mutations = [
        ('unprotected-lookup', 'uint64_t flags = irq_save();',
         'uint64_t flags = 0x246;', 'migration_stable_exception_lookup'),
        ('late-protection', 'uint64_t flags = irq_save();\n        cpu_slot_t cpu;\n'
         '        if (!cpu_local_emergency_slot(&cpu)) cpu = HOBBYOS_MAX_CPUS;',
         'cpu_slot_t cpu;\n        if (!cpu_local_emergency_slot(&cpu)) cpu = HOBBYOS_MAX_CPUS;\n'
         '        uint64_t flags = irq_save();', 'migration_stable_exception_lookup'),
        ('flags-enabled', 'restore(flags);', 'restore(flags | 512u);', 'masked_entry_flags_preserved'),
        ('exception-bypass', 'if (g_lock_context[cpu].exception_depth)',
         'if (g_lock_context[cpu].exception_depth && false)', 'local_exception_rejected')]
    mutants = []
    for name, before, after, reason in mutations:
        E.require(guard.count(before) == 1, 'LOCK_CONTEXT_MUTATION_SITE: '+name)
        path = directory/(name+'-source')
        path.mkdir()
        source = path/'lock_validator.c'
        source.write_text(text[:start]+guard.replace(before, after)+text[end:])
        compile_run(name, path, [], 1, 'REJECT '+reason+'\n')
        mutants.append({'name': name, 'reason': reason, 'source': source.relative_to(directory).as_posix(),
                        'sha256': E.sha(source)})
    result = {'schema': 1, 'status': 'PASS_ACTUAL_C', 'executions': 3, 'cases_per_execution': 7,
              'inputs': hashes, 'commands': commands, 'mutants': mutants,
              'scope': 'Actual adapter C; architectural IF, CPU migration delivery and panic are boundary substitutes. No guest or timing credit.'}
    E.write(directory/'result.json', result)
    return verify(directory)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--evidence', type=Path, required=True)
    parser.add_argument('--verify', action='store_true')
    args = parser.parse_args()
    print((verify if args.verify else run)(args.evidence)['status'])
