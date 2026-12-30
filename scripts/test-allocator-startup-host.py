#!/usr/bin/env python3
"""Actual-C startup wait and separate bounded preparation with compiling controls."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess
import time
from numa_verify import require
from validation_resources import before_step

ROOT = Path(__file__).resolve().parents[1]
HEADER = 'kernel/src/shell/commands/allocator_test.h'
FIXTURE = 'scripts/allocator-startup-host.c'
FLAGS = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
         '-Wno-unused-function', '-ffunction-sections', '-fdata-sections',
         '-Wl,--gc-sections', '-fno-pie', '-no-pie', '-pthread',
         '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_DEBUG_ASSERT=0', '-DHOBBYOS_MAX_CPUS=2048']
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = [(m, n) for m in ('blocked', 'preposted', 'abort', 'expired', 'edge') for n in (1, 129)] + [('polling', 1)]
CASES += [('prepare-'+m, 1) for m in ('fast', 'wide', 'edge', 'late', 'overdue', 'clockback', 'abort', 'failed', 'overflow')]
MUTANTS = {
    'busy-start': ('sem_wait(&g_allocator_test.start);', '(void)0;', 'blocked',
                   'poll_word && poll_word != &g_allocator_test.released'),
    'late-start': ('if (clock_monotonic_ns() >= g_allocator_test.deadline) {',
                   'if (false) {', 'expired', 'results[i] == !(aborted || expired)'),
    'ignore-abort': ('return !__atomic_load_n(&g_allocator_test.abort, __ATOMIC_ACQUIRE);',
                     'return true;', 'abort', 'results[i] == !(aborted || expired)'),
    'late-preparation': ('now - run >= ALLOCATOR_PREPARE_NS', 'now - run > ALLOCATOR_PREPARE_NS',
                         'prepare-late', 'allocator_open_window(run, ready) == valid'),
    'short-preparation': ('now - run >= ALLOCATOR_PREPARE_NS', 'now - run >= ALLOCATOR_BARRIER_NS',
                         'prepare-wide', 'allocator_open_window(run, ready) == valid'),
    'failed-preparation': ('if (!ready || __atomic_load_n', 'if ((!ready && false) || __atomic_load_n',
                         'prepare-failed', 'allocator_open_window(run, ready) == valid'),
    'long-work-window': ('g_allocator_test.deadline = now + ALLOCATOR_BARRIER_NS;',
                         'g_allocator_test.deadline = now + ALLOCATOR_PREPARE_NS;',
                         'prepare-fast', 'g_allocator_test.deadline == end +'),
    'wrapped-window': ('now > UINT64_MAX - ALLOCATOR_BARRIER_NS', 'false',
                         'prepare-overflow', 'allocator_open_window(run, ready) == valid'),
}
SANITIZERS = dict(ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
                  UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')

def sha(path): return hashlib.sha256(Path(path).read_bytes()).hexdigest()
def write(path, value): path.write_text(json.dumps(value, indent=2)+'\n')
def inputs():
    paths = [FIXTURE, 'scripts/test-allocator-startup-host.py',
             *(str(p.relative_to(ROOT)) for p in sorted((ROOT/'kernel').rglob('*.h')))]
    return {p: sha(ROOT/p) for p in paths}
def expected(case, n):
    return f'ALLOCATOR_STARTUP_HOST PASS mode={case} workers={n} deadline_ns=10000000000 scheduler=SUBSTITUTED\n'
def argv(root, out, mode, mutation):
    label = mode + ('-'+mutation if mutation else '')
    extra = ['-DALLOCATOR_FIXTURE_PATH="'+str(out/(label+'.h'))+'"'] if mutation else []
    return FLAGS + MODES[mode] + ['-iquote', str(root/'kernel/src/shell/commands')] + extra + [FIXTURE, '-o', str(out/label)]
def mutate(mutation):
    before, after, _, _ = MUTANTS[mutation]
    source = (ROOT/HEADER).read_text()
    require(source.count(before) == (2 if mutation == 'late-start' else 1), 'STARTUP_MUTANT_ANCHOR')
    return source.replace(before, after, 1)

def run(out):
    out.mkdir(parents=True, exist_ok=False); before_step(out, 'fixtures')
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    source = inputs(); env = dict(os.environ, **SANITIZERS); records = []
    write(out/'plan.json', dict(inputs=source, cases=CASES, sanitizers=SANITIZERS,
                               source_root=str(ROOT), output=str(out)))
    def call(name, command):
        start = time.time_ns()
        result = subprocess.run(command, cwd=ROOT, env=env, capture_output=True, timeout=30)
        (out/(name+'.out')).write_bytes(result.stdout); (out/(name+'.err')).write_bytes(result.stderr)
        records.append(dict(name=name, argv=command, exit=result.returncode, started=start,
                            ended=time.time_ns(), stdout=sha(out/(name+'.out')), stderr=sha(out/(name+'.err'))))
        write(out/'commands.json', records)
        return result
    for mode in MODES:
        for mutation in (None, *MUTANTS):
            label = mode + ('-'+mutation if mutation else '')
            if mutation: (out/(label+'.h')).write_text(mutate(mutation))
            built = call(label+'-build', argv(ROOT, out, mode, mutation))
            require(built.returncode == 0, 'STARTUP_BUILD '+label+' '+built.stderr.decode(errors='replace')[-1500:])
            for case, n in ([(MUTANTS[mutation][2], 129)] if mutation else CASES):
                name = label+f'-{case}-{n}'
                result = call(name, [str(out/label), case, str(n)])
                require(result.returncode == (-6 if mutation else 0), 'STARTUP_EXIT '+name+' '+result.stderr.decode(errors='replace')[-1500:])
                require(MUTANTS[mutation][3].encode() in result.stderr if mutation else
                        result.stdout.decode() == expected(case, n) and not result.stderr, 'STARTUP_ORACLE '+name)
            print(label, 'PASS', flush=True)
    require(source == inputs(), 'STARTUP_INPUT_CHANGED')
    write(out/'result.json', dict(status='PASS_ACTUAL_C_STARTUP_WAIT', positives=len(CASES)*3, mutants=len(MUTANTS)*3,
          worker_populations=[1, 129], deadline_ns=10000000000, guest_boots=0,
          preparation_ns=30000000000,
          semaphore_and_clock='SUBSTITUTED', threads='REAL',
          binaries={r['name'][:-6]: sha(out/r['name'][:-6]) for r in records if r['name'].endswith('-build')}))
    return verify(out)

def verify(out):
    plan = json.loads((out/'plan.json').read_text()); result = json.loads((out/'result.json').read_text())
    require(plan['inputs'] == inputs() and plan['cases'] == [list(x) for x in CASES] and
            plan['sanitizers'] == SANITIZERS, 'STARTUP_PLAN')
    rows = json.loads((out/'commands.json').read_text()); lookup = {r['name']: r for r in rows}; names = []
    origin = Path(plan['output']); root = Path(plan['source_root'])
    for mode in MODES:
        for mutation in (None, *MUTANTS):
            label = mode + ('-'+mutation if mutation else '')
            if mutation: require((out/(label+'.h')).read_text() == mutate(mutation), 'STARTUP_MUTANT_BYTES')
            names.append(label+'-build'); build = lookup[names[-1]]
            require(build['exit'] == 0 and build['argv'] == argv(root, origin, mode, mutation) and
                    result['binaries'][label] == sha(out/label), 'STARTUP_BUILD_RECEIPT')
            for case, n in ([(MUTANTS[mutation][2], 129)] if mutation else CASES):
                name = label+f'-{case}-{n}'; names.append(name); row = lookup[name]
                require(row['argv'] == [str(origin/label), case, str(n)] and row['exit'] == (-6 if mutation else 0), 'STARTUP_EXECUTION')
                require(MUTANTS[mutation][3] in (out/(name+'.err')).read_text() if mutation else
                        (out/(name+'.out')).read_text() == expected(case, n) and not (out/(name+'.err')).read_bytes(), 'STARTUP_REPLAY_ORACLE')
    require(list(lookup) == names and len(lookup) == len(rows), 'STARTUP_POPULATION')
    for row in rows:
        require(row['started'] < row['ended'] and row['stdout'] == sha(out/(row['name']+'.out')) and
                row['stderr'] == sha(out/(row['name']+'.err')), 'STARTUP_RAW')
    require(result == dict(status='PASS_ACTUAL_C_STARTUP_WAIT', positives=len(CASES)*3, mutants=len(MUTANTS)*3,
        worker_populations=[1, 129], deadline_ns=10000000000, guest_boots=0,
        preparation_ns=30000000000,
        semaphore_and_clock='SUBSTITUTED', threads='REAL',
        binaries={name[:-6]: sha(out/name[:-6]) for name in names if name.endswith('-build')}), 'STARTUP_RESULT')
    return {k: v for k, v in result.items() if k != 'binaries'}

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True); parser.add_argument('--verify', action='store_true')
    args = parser.parse_args(); out = args.output.resolve()
    print(json.dumps(verify(out) if args.verify else run(out)))
