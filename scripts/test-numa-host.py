#!/usr/bin/env python3
"""Actual C planner/PMM, sanitizers and compiling causal controls; no VM or hardware."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess


def run(output):
    output.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    root = Path.cwd()
    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
              '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections',
              '-Wl,--gc-sections', '-DHOBBYOS_MAX_CPUS=2048', '-DHOBBYOS_DEBUG_ASSERT=0']
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    results = []

    def call(name, argv):
        result = subprocess.run(argv, env=env, capture_output=True, timeout=120)
        (output/(name+'.stdout')).write_bytes(result.stdout)
        (output/(name+'.stderr')).write_bytes(result.stderr)
        receipt = dict(argv=argv, exit=result.returncode,
                       stdout=hashlib.sha256(result.stdout).hexdigest(),
                       stderr=hashlib.sha256(result.stderr).hexdigest())
        (output/(name+'.json')).write_text(json.dumps(receipt, indent=2)+'\n')
        return result

    def case(name, flags, sources, reject=False):
        binary = output/name
        build = call(name+'-build', common+flags+sources+['-o', str(binary)])
        executed = call(name+'-run', [str(binary)]) if build.returncode == 0 else None
        ok = build.returncode == 0 and executed is not None and (
            executed.returncode == -6 if reject else executed.returncode == 0)
        results.append(dict(name=name, compiling_mutant=reject, status='PASS' if ok else 'FAIL'))
        print(name, results[-1]['status'], flush=True)

    planner = ['scripts/numa-plan-host.c', 'kernel/src/acpi/numa_plan.c']
    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        case('planner-'+mode, flags, planner)
        case('pmm-'+mode, flags, ['scripts/numa-pmm-host.c', 'kernel/src/utils/bitmap.c'])
        case('pmm-allocation-regression-'+mode, flags, ['scripts/physical-pmm-host.c', 'kernel/src/utils/bitmap.c'])
        case('boot-'+mode, flags, ['scripts/numa-boot-host.c', 'kernel/src/acpi/numa_plan.c'])
        case('acpi-'+mode, flags, ['scripts/numa-acpi-host.c'])
    source = Path(planner[1]).read_text()
    mutants = {
        'checksum': ('if (sum) return NUMA_REASON_CHECKSUM;', 'if (sum && false) return NUMA_REASON_CHECKSUM;'),
        'firmware-domain': ('(uint64_t)w.domains[i] * localities + w.domains[j]', '(uint64_t)i * localities + j'),
        'cpu-duplicate': ('if (w->cpus[i].apic == apic) return NUMA_REASON_CPU_CONFLICT;',
                          'if (w->cpus[i].apic == apic && false) return NUMA_REASON_CPU_CONFLICT;'),
        'overlap': ('if (first < w->memory[i].end && w->memory[i].first < end)',
                    'if (first < w->memory[i].end && w->memory[i].first < end && false)'),
        'disabled': ('if (e[0] == 1 && (u32(e + 28) & 1u))', 'if (e[0] == 1)'),
        'cleanup': ('in->release(in->context, scratch);', '/* Fault: scratch ownership lost. */'),
        'distance': ('if ((i == j && d != 10u) || (i != j && d <= 10u))',
                     'if (((i == j && d != 10u) || (i != j && d <= 10u)) && false)'),
        'mandatory-input': ('if (reason == NUMA_REASON_INPUT) { numa_plan_destroy(p); return false; }',
                            '/* Fault: accept a failed mandatory provider. */'),
    }
    for name, (before, after) in mutants.items():
        assert before in source, name
        mutated = output/('mutant-'+name+'.c')
        mutated.write_text(source.replace(before, after))
        case('mutant-'+name, ['-I', str(root/'kernel/src/acpi')], [planner[0], str(mutated)], True)
    inputs = planner+['scripts/numa-pmm-host.c', 'scripts/physical-pmm-host.c', 'scripts/numa-boot-host.c', 'scripts/numa-acpi-host.c',
                      'kernel/src/acpi/numa_topology.c', 'kernel/src/acpi/acpi.c', 'kernel/src/acpi/numa_plan.h',
                      'kernel/src/memory/pmem.c', 'kernel/src/utils/bitmap.c', __file__]
    report = dict(status='PASS' if all(r['status']=='PASS' for r in results) else 'FAIL',
                  cases=results, sanitizer_environment={k:env[k] for k in ['ASAN_OPTIONS','UBSAN_OPTIONS']},
                  inputs={s:hashlib.sha256(Path(s).read_bytes()).hexdigest() for s in inputs})
    (output/'result.json').write_text(json.dumps(report, indent=2)+'\n')
    return report['status']=='PASS'


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    raise SystemExit(0 if run(parser.parse_args().output) else 1)
