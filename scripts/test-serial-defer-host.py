#!/usr/bin/env python3
"""Qualify lossless deferred diagnostic TX and refusal of incomplete scopes."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import subprocess
import time
import zlib
from numa_verify import require
from validation_resources import before_step

ROOT = Path(__file__).resolve().parents[1]
SOURCE = 'kernel/src/drivers/serial.c'
CASES = ('basic', 'owner', 'parallel', 'wrap', 'overflow', 'timeout', 'port', 'panic', 'panic-drain', 'framed')
POSITIVE = ('basic', 'owner', 'parallel', 'wrap')
CAPACITY = 2048 * 1024
FLAGS = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fno-pie', '-no-pie',
         '-pthread', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
         '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_SERIAL_CONSOLE=1', '-DHOBBYOS_MAX_CPUS=2048']
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
SANITIZERS = dict(ASAN_OPTIONS='detect_leaks=1:halt_on_error=1:abort_on_error=1',
                 UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
MUTANTS = {
    'copy': ('diagnostic_tx.data[tail] = byte;', "diagnostic_tx.data[tail] = byte == '\\n' ? byte : '!';", 'basic', 'memcmp(transcript+begin'),
    'overflow': ('diagnostic_tx.length == DIAGNOSTIC_TX_CAPACITY ||', 'false ||', 'overflow', '!serial_test_defer_end(session)'),
    'owner': ('diagnostic_tx.owner.id == owner.id &&', 'true &&', 'owner', '!serial_test_defer_end(session)'),
    'generation': ('diagnostic_tx.owner.lifecycle_generation == owner.lifecycle_generation;', 'true;', 'owner', '!serial_test_defer_end(session)'),
    'deadline': ('bool expired = clock_monotonic_ns() - start >= DIAGNOSTIC_TX_EXPORT_NS;',
                 'bool expired = clock_monotonic_ns() - start == UINT64_MAX;', 'timeout', '!serial_test_defer_end(session)'),
    'framed': ('if (diagnostic_tx.active) diagnostic_tx.failed = true;', '(void)0;', 'framed', '!serial_test_defer_end(session)'),
}

def sha(path): return hashlib.sha256(Path(path).read_bytes()).hexdigest()
def write(path, data): path.write_text(json.dumps(data, indent=2)+'\n')
def inputs():
    files = [SOURCE, 'scripts/serial-defer-host.c', 'scripts/test-serial-defer-host.py',
             *(str(p.relative_to(ROOT)) for p in sorted((ROOT/'kernel').rglob('*.h')))]
    return {p: sha(ROOT/p) for p in files}
def actual(mutation=None):
    source = (ROOT/SOURCE).read_text()
    for old, new in [('__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));', 'host_outb(port,val);'),
                     ('__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));', 'ret=host_inb(port);')]:
        require(source.count(old) == 1, 'DEFER_PORT_SEAM'); source = source.replace(old, new, 1)
    if mutation:
        old, new, _, _ = MUTANTS[mutation]
        require(source.count(old) == 1, 'DEFER_MUTANT_ANCHOR '+mutation); source = source.replace(old, new, 1)
    return source
def build(root, out, label, mode):
    return FLAGS + MODES[mode] + ['-I'+str(root/'kernel/src/drivers'),
        '-DSERIAL_ACTUAL_SOURCE="'+str(out/(label+'.c'))+'"', 'scripts/serial-defer-host.c', '-o', str(out/label)]
def wire(data, count):
    begin = re.compile(rb'\r\n\[DEFERRED_TX\]\[BEGIN\] session=(\d+) capacity=(\d+)\r\n')
    end = re.compile(rb'\r\n\[DEFERRED_TX\]\[END\] session=(\d+) bytes=(\d+) exported=(\d+) pending=(\d+) crc=([a-f0-9]{8}) status=(\d+)\r\n')
    starts, ends = list(begin.finditer(data)), list(end.finditer(data))
    require(len(starts) == len(ends) == count, 'DEFER_WIRE_POPULATION')
    bodies = []
    for index, (a, b) in enumerate(zip(starts, ends), 1):
        require(int(a[1]) == int(b[1]) == index and int(a[2]) == CAPACITY and a.end() <= b.start(), 'DEFER_WIRE_IDENTITY')
        body = data[a.end():b.start()]
        require(int(b[2]) == int(b[3]) == len(body) and int(b[4]) == 0 and int(b[5], 16) == zlib.crc32(body) and int(b[6]) == 1,
                'DEFER_WIRE_INTEGRITY')
        require(a.start() == (0 if index == 1 else ends[index-2].end()), 'DEFER_WIRE_BOUNDARY')
        bodies.append(body)
    require(ends[-1].end() == len(data), 'DEFER_WIRE_SUFFIX')
    return bodies
def oracle(out, name, case, mutation):
    stdout = (out/(name+'.out')).read_bytes(); stderr = (out/(name+'.err')).read_text()
    if mutation:
        require(MUTANTS[mutation][3] in stderr, 'DEFER_MUTANT_CAUSE '+name)
        return
    require(stderr == f'SERIAL_DEFER_HOST PASS mode={case} capacity={CAPACITY}\n', 'DEFER_HOST_ORACLE '+name)
    if case in POSITIVE:
        bodies = wire(stdout, 2 if case == 'basic' else 1)
        if case == 'basic': require(bodies == [b'alpha\r\nZ0000000000000012', b'again\r\n'], 'DEFER_EXACT_BYTES')
        if case == 'owner': require(bodies == [b'owner\r\n'], 'DEFER_OWNER_BYTES')
        if case == 'wrap': require(bodies == [b'A'*CAPACITY+b'B'*64], 'DEFER_WRAP_BYTES')
        if case == 'parallel':
            require(sorted(bodies[0].splitlines()) == sorted(f'p={p} row={n}'.encode() for p in range(8) for n in range(100)), 'DEFER_CONCURRENT_BYTES')
    elif case in ('overflow', 'timeout', 'framed'):
        require(stdout.endswith(b'status=0\r\n'), 'DEFER_REFUSED_SCOPE')
    else: require(b'[DEFERRED_TX][END]' not in stdout, 'DEFER_INCOMPLETE_SCOPE')

def run(out):
    out.mkdir(parents=True, exist_ok=False); before_step(out, 'fixtures')
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0)); source = inputs(); records = []
    write(out/'plan.json', dict(inputs=source, cases=CASES, sanitizers=SANITIZERS, source_root=str(ROOT), output=str(out)))
    def call(name, argv):
        start = time.time_ns(); r = subprocess.run(argv, cwd=ROOT, env=dict(os.environ, **SANITIZERS), capture_output=True, timeout=60)
        (out/(name+'.out')).write_bytes(r.stdout); (out/(name+'.err')).write_bytes(r.stderr)
        records.append(dict(name=name, argv=argv, exit=r.returncode, started=start, ended=time.time_ns(),
            stdout=sha(out/(name+'.out')), stderr=sha(out/(name+'.err')))); write(out/'commands.json', records)
        return r
    for mode in MODES:
        for mutation in (None, *MUTANTS):
            label = mode + ('-'+mutation if mutation else '')
            (out/(label+'.c')).write_text(actual(mutation))
            r = call(label+'-build', build(ROOT, out, label, mode))
            require(r.returncode == 0, 'DEFER_BUILD '+label+' '+r.stderr.decode(errors='replace')[-1800:])
            for case in ((MUTANTS[mutation][2],) if mutation else CASES):
                name = label+'-'+case; r = call(name, [str(out/label), case])
                require(r.returncode == (-6 if mutation else 0), 'DEFER_EXIT '+name+' '+r.stderr.decode(errors='replace')[-1800:])
                oracle(out, name, case, mutation)
            print(label, 'PASS', flush=True)
    require(source == inputs(), 'DEFER_INPUT_CHANGED')
    write(out/'result.json', dict(status='PASS_ACTUAL_C_DEFERRED_TX', positives=30, mutants=18, threads='REAL',
          ports_and_clock='SUBSTITUTED', guest_boots=0,
          binaries={r['name'][:-6]: sha(out/r['name'][:-6]) for r in records if r['name'].endswith('-build')}))
    return verify(out)

def verify(out):
    plan = json.loads((out/'plan.json').read_text()); result = json.loads((out/'result.json').read_text())
    require(plan['inputs'] == inputs() and plan['cases'] == list(CASES) and plan['sanitizers'] == SANITIZERS, 'DEFER_PLAN')
    rows = json.loads((out/'commands.json').read_text()); lookup = {r['name']: r for r in rows}; names = []
    root, origin = Path(plan['source_root']), Path(plan['output'])
    for mode in MODES:
        for mutation in (None, *MUTANTS):
            label = mode + ('-'+mutation if mutation else '')
            require((out/(label+'.c')).read_text() == actual(mutation), 'DEFER_ACTUAL_SOURCE')
            names.append(label+'-build'); row = lookup[names[-1]]
            require(row['argv'] == build(root, origin, label, mode) and row['exit'] == 0 and
                    result['binaries'][label] == sha(out/label), 'DEFER_COMPILER')
            for case in ((MUTANTS[mutation][2],) if mutation else CASES):
                name = label+'-'+case; names.append(name); row = lookup[name]
                require(row['argv'] == [str(origin/label), case] and row['exit'] == (-6 if mutation else 0), 'DEFER_EXECUTION')
                oracle(out, name, case, mutation)
    require(len(lookup) == len(rows) and list(lookup) == names, 'DEFER_CASE_POPULATION')
    for row in rows:
        require(row['started'] < row['ended'] and row['stdout'] == sha(out/(row['name']+'.out')) and
                row['stderr'] == sha(out/(row['name']+'.err')), 'DEFER_RAW')
    require(result == dict(status='PASS_ACTUAL_C_DEFERRED_TX', positives=30, mutants=18, threads='REAL',
        ports_and_clock='SUBSTITUTED', guest_boots=0,
        binaries={name[:-6]: sha(out/name[:-6]) for name in names if name.endswith('-build')}), 'DEFER_RESULT')
    return {k: v for k, v in result.items() if k != 'binaries'}

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__); parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--verify', action='store_true'); args = parser.parse_args()
    print(json.dumps(verify(args.output.resolve()) if args.verify else run(args.output.resolve())))
