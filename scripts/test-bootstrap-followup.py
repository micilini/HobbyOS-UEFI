#!/usr/bin/env python3
"""Exercise actual bootstrap lifetime C and its BSP followup call site."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]


def run(out):
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    boot = (ROOT / 'kernel/src/smp/smp_boot.c').read_text()
    start = '        if (!online && *ptr_status <= CPU_BOOT_APPLIED && cpu->state != CPU_STATE_FAILED)'
    end = '        if (!online && (*ptr_status > CPU_BOOT_APPLIED || cpu->state == CPU_STATE_FAILED))'
    assert boot.count(start) == boot.count(end) == 1
    block = boot[boot.index(start):boot.index(end)]
    assert block.count('timeout = 10000000;') == 1
    assert boot.count('int timeout = 10000000;') == 1
    assert block.count('__asm__ volatile("pause");') == 1
    block = block.replace('__asm__ volatile("pause");', 'host_poll();')
    paging = (ROOT / 'kernel/src/memory/paging.c').read_text()
    begin = paging.index('bool paging_bootstrap_retry(')
    finish = paging.index('bool paging_bootstrap_handoff_ready(', begin)
    wrappers = paging[begin:finish]
    caller = wrappers + '''\nstatic bool actual_followup(void)
{
    unsigned i=1;
    SmpCpuInfo *cpu=&subject;
    volatile uint32_t *ptr_status=&status_word;
    bootstrap_claim_t claim={.generation=request_generation};
    uint32_t sipi_vec=8;
    int timeout=0;
    bool online=false;
    lapic_delivery_result_t delivery=LAPIC_DELIVERY_SUBMITTED;
''' + block + '\n    return online;\n}\n'
    actual = out / 'caller.actual.c'
    actual.write_text(caller)
    lifetime = ROOT / 'kernel/src/memory/bootstrap_lifetime.c'
    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
              '-Ikernel/src/memory', '-DHOBBYOS_DEBUG_ASSERT=0', 'scripts/bootstrap-followup-host.c']
    if 'const smp_mask_t *intended' not in (ROOT / 'kernel/src/memory/bootstrap_memory.h').read_text():
        common.append('-DHOBBYOS_BOOTSTRAP_LEGACY_MASK=1')
    env = dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    rows = []

    def execute(label, argv, success=True):
        r = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=30)
        (out / (label + '.out')).write_bytes(r.stdout)
        (out / (label + '.err')).write_bytes(r.stderr)
        row = dict(label=label, argv=argv, exit=r.returncode, expected_success=success)
        (out / (label + '.json')).write_text(json.dumps(row, indent=2)+'\n')
        rows.append(row)
        assert (r.returncode == 0) == success, (label, r.stderr.decode()[-3500:])
        print(label, 'PASS' if success else 'REJECTED', flush=True)

    def build(label, flags=(), life=lifetime, call=actual):
        binary = out / label
        execute(label + '-compile', [*common, *flags, f'-DBOOTSTRAP_LIFETIME_SOURCE="{life}"',
                                    f'-DBOOTSTRAP_CALLER_SOURCE="{call}"', '-o', str(binary)])
        return binary

    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        binary = build(mode, flags)
        for scenario in range(14):
            execute(f'{mode}-{scenario}', [str(binary), str(scenario)])
    mutants = [
        ('old-fatal', 'paging_bootstrap_followup(i,cpu->apic_id,claim.generation)',
         '(paging_bootstrap_retry(i,cpu->apic_id,claim.generation) ? BOOTSTRAP_FOLLOWUP_RESEND : BOOTSTRAP_FOLLOWUP_INVALID)', 2, 1),
        ('resend-departed', 'followup==BOOTSTRAP_FOLLOWUP_RESEND', 'followup!=BOOTSTRAP_FOLLOWUP_INVALID', 2, 2),
        ('short-budget', 'timeout = 10000000;', 'timeout = 9999999;', 7, 1),
        ('long-budget', 'timeout = 10000000;', 'timeout = 10000001;', 7, 1),
    ]
    for name, old, new, scenario, count in mutants:
        assert caller.count(old) == count, name
        changed = out / (name + '.c')
        changed.write_text(caller.replace(old, new))
        binary = build('mutant-' + name, call=changed)
        execute(name + '-run', [str(binary), str(scenario)], False)
    old = 'if (!target(l,slot,id,generation)) return BOOTSTRAP_FOLLOWUP_INVALID;'
    text = lifetime.read_text()
    assert text.count(old) == 1
    changed = out / 'identity.c'
    changed.write_text(text.replace(old, '(void)id; (void)generation;'))
    binary = build('mutant-identity', life=changed)
    execute('identity-run', [str(binary), '4'], False)
    result = dict(status='PASS', actual_c_executions=42, compiling_mutants=5, rows=rows,
                  caller_sha256=hashlib.sha256(actual.read_bytes()).hexdigest(),
                  lifetime_sha256=hashlib.sha256(lifetime.read_bytes()).hexdigest(),
                  scope='Actual C and BSP branch with explicit hardware/peer seams; no guest or timing credit')
    (out / 'result.json').write_text(json.dumps(result, indent=2)+'\n')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', required=True, type=Path)
    run(p.parse_args().output)
