#!/usr/bin/env python3
"""Actual-C qualification of delayed task-state wait publication, file-only."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import signal
import subprocess


def run(bundle, output):
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    output.mkdir(parents=True, exist_ok=False)
    scripts = Path(__file__).resolve().parent
    cases = []
    for role, relative in [('current', 'current'), ('prebalance', 'references/c9ad7dbb'),
                           ('postbalance', 'references/3e7f87cf')]:
        source = (bundle/relative/'source').resolve()
        core = source/'kernel/src/core'
        for variant in ('normal', 'ubsan', 'asan', 'omit-sample', 'wrong-sum', 'admit-depth', 'omit-if'):
            for kind in ('pending', 'if'):
                if variant in ('omit-sample', 'wrong-sum', 'admit-depth') and kind != 'pending':
                    continue
                if variant == 'omit-if' and kind != 'if':
                    continue
                folder = output/role/(variant+'-'+kind)
                folder.mkdir(parents=True)
                implementation = core/('lock_graph.c' if kind == 'pending' else 'task_state.c')
                original = implementation.read_text()
                changed = original
                if variant == 'omit-sample':
                    old, new = '!sample(s, before, after, c->cpu, false)', '((void)before, false)'
                elif variant == 'wrong-sum':
                    old, new = 's->wait_total += value;', 's->wait_total += value+1;'
                elif variant == 'omit-if':
                    old = '!task || !out || irq_is_enabled() || !cpu_local_current_slot(&slot)'
                    new = '!task || !out || !cpu_local_current_slot(&slot)'
                elif variant == 'admit-depth':
                    begin = original.index('lock_error_t lock_graph_begin(')
                    gate = original.index('    enter(g);', begin)
                    changed = original[:gate] + ('    if (c && c->cpu < HOBBYOS_MAX_CPUS &&\n'
                        '        expected_class == LOCK_CLASS_TASK_STATE &&\n'
                        '        g->count[c->cpu] >= LOCK_GRAPH_DEPTH) return LOCK_OK;\n') + original[gate:]
                if variant in ('omit-sample', 'wrong-sum', 'omit-if'):
                    assert original.count(old) == 1
                    changed = original.replace(old, new, 1)
                mutant = variant not in ('normal', 'ubsan', 'asan')
                if mutant:
                    assert changed != original
                    implementation = folder/implementation.name
                    implementation.write_text(changed)
                argv = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                        '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-no-pie',
                        '-DHOBBYOS_SERIAL_WORKLOAD_MEASURE=1', '-I', str(core)]
                if variant in ('ubsan', 'asan'):
                    argv += ['-fsanitize='+('undefined' if variant == 'ubsan' else 'address'),
                             '-fno-omit-frame-pointer', '-fno-sanitize-recover=all']
                if kind == 'pending':
                    argv += ['-pthread', '-DGRAPH_HEADER="'+str(core/'lock_graph.h')+'"',
                             '-DCLASSES_HEADER="'+str(core/'lock_classes.h')+'"']
                else:
                    argv += ['-DTASK_STATE_HEADER="'+str(core/'task_state.h')+'"',
                             '-DCPU_LOCAL_HEADER="'+str(source/'kernel/src/smp/cpu_local.h')+'"']
                fixture = scripts/('measurement-task-state-'+kind+'-host.c')
                binary = folder/'test'
                argv += [str(fixture), str(implementation), '-o', str(binary)]
                row = dict(role=role, variant=variant, kind=kind, argv=argv,
                           original_source_sha256=hashlib.sha256(original.encode()).hexdigest(),
                           executed_source_sha256=hashlib.sha256(changed.encode()).hexdigest(),
                           fixture_sha256=hashlib.sha256(fixture.read_bytes()).hexdigest())
                with (folder/'compile.out').open('xb') as out, (folder/'compile.err').open('xb') as err:
                    row['compile_exit'] = subprocess.run(argv, stdout=out, stderr=err, timeout=120).returncode
                cases.append(row)
                assert row['compile_exit'] == 0, row
                environment = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
                                   UBSAN_OPTIONS='halt_on_error=1:print_stacktrace=1')
                with (folder/'run.out').open('xb') as out, (folder/'run.err').open('xb') as err:
                    row['exit'] = subprocess.run([str(binary)], stdout=out, stderr=err,
                                                 env=environment, timeout=30).returncode
                row['expected_exit'] = -signal.SIGABRT if mutant else 0
                assert row['exit'] == row['expected_exit'], row
                (output/'progress.json').write_text(json.dumps(cases, indent=2)+'\n')
                print(role, variant, kind, 'CAUSAL_REFUSAL' if mutant else 'PASS', flush=True)
    (output/'receipt.json').write_text(json.dumps(dict(status='PASS_ACTUAL_C_TASK_STATE_PUBLICATION',
        cases=cases, positives=18, compiling_mutants_refused=12,
        authority='Counter semantics and source bounds; no physical duration or exact CPU attribution'), indent=2)+'\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    run(args.bundle.resolve(), args.output.resolve())
