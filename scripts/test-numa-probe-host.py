#!/usr/bin/env python3
"""Exercise the NUMA observer under faults, sanitizers and causal C mutations."""
import argparse
import json
import os
from pathlib import Path
import runpy
import subprocess

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent
GUEST = runpy.run_path(str(HERE/'test-numa-probe.py'))
sha, require, ROLES = [GUEST[key] for key in ('sha', 'require', 'ROLES')]
UNIT = 'kernel/src/shell/commands/numa_probe.c'
POLICY = 'kernel/src/memory/numa_alloc.c'
PLAN = 'kernel/src/acpi/numa_plan.c'
HOST = 'scripts/numa-probe-host.c'
MODES = {'normal': ['-O2'], 'ubsan': ['-O1', '-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-O1', '-fno-omit-frame-pointer', '-fsanitize=address', '-fno-sanitize-recover=all']}
# Keep the original executions on the untouched unit. In additional builds
# check the exact address at both volatile loads, then compare the raw reports.
TRACED = {'reads-'+name: flags for name, flags in MODES.items()}
MODES.update(TRACED)
FLAGS = ['gcc', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
         '-iquote', str(Path(UNIT).parent), '-iquote', str(Path(POLICY).parent)]
RESULT = 'numa_probe_command(2,argv) == 1 && g_numa_probe.error == code'
FLUSH_ADDRESS = 'first == (uintptr_t)&memory[node][page*(PAGE_SIZE/8)]'
READ_ADDRESS = 'address == &memory[node][line*(LINE/8)]'
READ_MUTANTS = {
    'read-first': ('first_hash = timed_sweep(buffer,', 'first_hash = timed_sweep(run.buffer[0],', READ_ADDRESS),
    'read-prime': ('r->prime[i] = sweep(buffer)', 'r->prime[i] = sweep(run.buffer[0])', READ_ADDRESS),
    'read-warm': ('warm_hash = timed_sweep(buffer,', 'warm_hash = timed_sweep(run.buffer[0],', READ_ADDRESS),
    'read-word': ('index*(LINE/8)', 'index*(LINE/8)+(index == STRIDE)', READ_ADDRESS),
    'read-region': ('uint64_t value = region_read(&buffer[word])',
                    'uint64_t value = region_read(&run.buffer[0][word])', 'address == &memory[node][word]')
}
MUTANTS = {
    'slit': ('run.plan->distance_source != NUMA_DISTANCE_SLIT', 'false', RESULT),
    'origin': ('actual != node', 'false', RESULT),
    'census': ('r->clients != g_numa_probe.census[0][i].clients + (stage == 1 ? PAGES : 0)',
                     'false', RESULT),
    'identity': ('h->lifecycle_generation != c->generation', 'false', RESULT),
    'migration': ('!identity(c, &r->end_slot, &r->end_apic)', 'false', RESULT),
    'wide-mask': ('*observed == (UINT64_C(1) << c->slot)', '!!(*observed & (UINT64_C(1) << c->slot))', RESULT),
    'high-mask': ('if (policy.allowed.words[i])', 'if (false && policy.allowed.words[i])', RESULT),
    'contents': ('if (value != expected)', 'if (false && value != expected)', RESULT),
    'release': ('if (error == 12 || error == 14)', 'if (error == 12)', '*f && !host.pending'),
    'flush': ('for (unsigned p = 0; p < PAGES; ++p) {\n        if (!cpu_cache_execute',
              'for (unsigned p = 0; p < PAGES; p += 2) {\n        if (!cpu_cache_execute',
              FLUSH_ADDRESS),
    'flush-node': ('(uintptr_t)buffer+p*PAGE_SIZE', '(uintptr_t)run.buffer[0]+p*PAGE_SIZE', FLUSH_ADDRESS),
    **READ_MUTANTS,
    'distance': ('if (before <= distance)', 'if (before >= distance)',
                 'index_table.order[0] == 0 && index_table.order[1] == (nodes == 4 && reversed ? 2u : 1u)')
}


def instrumented_source(case):
    source = POLICY if case == 'distance' else UNIT
    text = (ROOT/source).read_text()
    if case in TRACED or case in READ_MUTANTS:
        for old, replacement in [('uint64_t value = buffer[word]', 'uint64_t value = region_read(&buffer[word])'),
                                 ('buffer[index*(LINE/8)]', 'sweep_read(&buffer[index*(LINE/8)])')]:
            require(text.count(old) == 1, 'load preimage '+old)
            text = text.replace(old, replacement)
    if case in MUTANTS:
        old, new, _ = MUTANTS[case]
        require(text.count(old) == 1, 'mutation preimage '+case)
        text = text.replace(old, new)
    return text


def sources():
    command = FLAGS+['-MM', HOST, PLAN, POLICY]
    deps = subprocess.check_output(command, cwd=ROOT, text=True).replace('\\\n', ' ')
    names = {str((ROOT/token).resolve().relative_to(ROOT)) for line in deps.splitlines()
             for token in line.split()[1:]}
    names.update('scripts/'+f for f in (*GUEST['SOURCES'], Path(__file__).name))
    require({UNIT, HOST, PLAN, POLICY} <= names, 'missing hosted dependencies')
    return {n:sha(ROOT/n) for n in sorted(names)}


def command(folder, label, argv):
    result = subprocess.run(argv, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            timeout=60, env=dict(os.environ, TMPDIR=str(folder)))
    (folder/(label+'.json')).write_text(json.dumps(dict(command=argv, code=result.returncode,
        stdout=result.stdout.decode(), stderr=result.stderr.decode()), indent=2)+'\n')
    return result.returncode


def capture(folder, case):
    folder.mkdir()
    flags = list(FLAGS)
    policy = POLICY
    if case in MUTANTS or case in TRACED:
        path = folder/'changed.c'
        path.write_text(instrumented_source(case))
        if case == 'distance':
            policy = str(path)
        else:
            flags.append(f'-DNUMA_PROBE_UNIT="{path}"')
        if case in TRACED or case in READ_MUTANTS:
            flags.append('-DNUMA_TRACE_READS=1')
    binary = folder/'test'
    require(command(folder, 'compile', flags+MODES.get(case, ['-O2'])+
                    [HOST, PLAN, policy, '-o', str(binary)]) == 0, 'compile '+case)
    for role in ROLES if case in MODES else ('quad-inverted',):
        nodes = 2 if role.startswith('pair') else 4
        command(folder, role, [str(binary), str(nodes), str(int(role.endswith('inverted'))),
                               str(folder/(role+'.raw'))])


def verify(folder, case):
    compilation = json.loads((folder/'compile.json').read_text())
    require(compilation['code'] == 0 and not compilation['stderr'], 'hosted compile '+case)
    if case in TRACED or case in MUTANTS:
        require((folder/'changed.c').read_text() == instrumented_source(case), 'generated source '+case)
    results = {}
    for role in ROLES if case in MODES else ('quad-inverted',):
        record = json.loads((folder/(role+'.json')).read_text())
        if case in MUTANTS:
            require(record['code'] == 41 and not record['stdout'] and
                    record['stderr'] == 'REFUSED '+MUTANTS[case][2]+'\n', 'mutant '+case)
            results[role] = dict(refused=record['stderr'].strip())
            continue
        expected = 2 if role == 'quad-inverted' else 1
        require(record['code'] == 0 and not record['stderr'] and
                record['stdout'] == f'PASS_NUMA_HOST fallback={expected} refusals=22\n', 'host '+case)
        spec = GUEST['profiles'].PROFILES[role]
        inv = [('CPU', dict(slot=i, apic=16+i, node=n)) for i,n in enumerate(spec['cpu_nodes'])]
        for n in range(len(spec['memory'])):
            base = (n+1)*0x200000
            inv.extend([('NODE', dict(node=n, managed_bytes=0x80000)),
                        ('RANGE', dict(node=n, first=base, end=base+0x80000))])
        raw = (folder/(role+'.raw')).read_bytes()
        reading = GUEST['analyze'](raw, role, inv)
        refused = GUEST['readback_controls'](raw, role, inv)
        results[role] = dict(fallback=expected, host_refusals=22, readback_refusals=refused,
                             cells=len(reading['matrix']), raw_sha256=sha(folder/(role+'.raw')))
    return dict(results=results, files={f.name:sha(f) for f in sorted(folder.iterdir()) if f.is_file()})


def main():
    p = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    group = p.add_mutually_exclusive_group(required=True)
    group.add_argument('--output', type=Path)
    group.add_argument('--replay', type=Path)
    args = p.parse_args()
    os.umask(0o077)
    root = (args.replay or args.output).resolve()
    path = root/'receipt.json'
    if args.replay:
        saved = json.loads(path.read_text())
        files = saved['sources']
        require({UNIT, HOST, POLICY, PLAN} <= files.keys(), 'missing source inventory')
    else:
        root.mkdir(parents=True, exist_ok=False)
        files = sources()
    trials = {}
    for case in (*MODES, *MUTANTS):
        if not args.replay:
            capture(root/case, case)
        trials[case] = verify(root/case, case)
    for role in ROLES:
        require(len({trials[mode]['results'][role]['raw_sha256'] for mode in MODES}) == 1,
                'different host observations across sanitizers or read tracing')
    require(files == {name:sha(ROOT/name) for name in files}, 'changed hosted source')
    receipt = dict(status='PASS_NUMA_HOST_CONTROLS', sources=files, trials=trials)
    if args.replay:
        require(saved == receipt, 'different hosted replay')
    else:
        path.write_text(json.dumps(receipt, indent=2)+'\n')
    print(receipt['status'], sha(path))


if __name__ == '__main__':
    main()
