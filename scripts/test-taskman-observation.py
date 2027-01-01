#!/usr/bin/env python3
"""Exercise the kernel monitor with deterministic clock, affinity and capture boundaries."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
UNIT = Path('kernel/src/shell/commands/cmd_taskman.c')
HOST = Path('scripts/taskman-observation-host.c')
UNITS = [Path('kernel/src', file) for file in
         ('core/task_metrics.c', 'core/task_format.c', 'libc/string.c', 'shell/commands/taskman_view.c')]
CASES = (
    ('follow-id', ' && a[i].lifecycle_generation==v->selected_generation', '', 'v.selected_index==1'),
    ('wrong-owner', 'task_handle_t handle={t->id,t->lifecycle_generation}', 'task_handle_t handle={t->id,0}', 'Allowed 1,2'),
    ('placement', 'sizeof(last),"%u",t->last_run_slot', 'sizeof(last),"%u",t->last_cpu_slot', 'Last 2'),
    ('stale', 'm->capture_stale=m->frames!=0;', 'm->capture_stale=0;', 'm.capture_stale'),
    ('skip-retry', 'page.attempts>1', 'page.attempts>4', 'm.capture_changed'),
    ('skip-registry', 'probe.registry_generation!=page.registry_generation', 'false', 'm.capture_changed'),
    ('wrong-age', 'm->sample_time_ns,t->last_run_end_ns', 'now,t->last_run_end_ns', '310ms ago'),
    ('lose-page', 'if (nav->affinity_page>=pages)', 'if (nav->affinity_page<=pages)', 'nav.affinity_page==page'),
    ('reallocate', 'bytes>m->workspace_bytes', 'bytes && bytes>=m->workspace_bytes', 'm.workspace==work'),
)
EXPECTED = 'PASS widths=71,118 stable=1000 allocations=6 releases=6 nav=296 frames=392 inputs=448\n'


def run(folder):
    folder.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(folder), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    sources = [Path(__file__).resolve().relative_to(ROOT), HOST, UNIT, *UNITS]
    sources += [f.relative_to(ROOT) for d in ('kernel', 'shared') for f in (ROOT/d).rglob('*.h')]

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sorted(sources)}

    def invoke(label, cmd, refusal=None):
        proc = subprocess.run(cmd, env=env, cwd=ROOT, capture_output=True, timeout=45)
        (folder/(label+'.stdout')).write_bytes(proc.stdout)
        (folder/(label+'.stderr')).write_bytes(proc.stderr)
        (folder/(label+'.json')).write_text(json.dumps(dict(argv=list(map(str, cmd)), status=proc.returncode)))
        if refusal:
            if proc.returncode != -6 or refusal.encode() not in proc.stderr:
                raise RuntimeError('expected assertion was not observed in '+label)
        elif proc.returncode or proc.stderr or (not label.endswith('-build') and proc.stdout.decode()!=EXPECTED):
            raise RuntimeError('unexpected result in '+label)

    start = hashes()
    (folder/'sources.json').write_text(json.dumps(start, indent=2)+'\n')
    flags = ['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-g', '-fno-builtin',
             '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
             '-DHOBBYOS_MAX_CPUS=2048u', '-DHOBBYOS_IRQ_LATENCY=0', '-iquote', UNIT.parent]
    for mode, opts in [('normal', []), ('ubsan', ['-fsanitize=undefined','-fno-sanitize-recover=all']),
                       ('asan', ['-fsanitize=address','-fno-omit-frame-pointer'])]:
        invoke(mode+'-build', [*flags,*opts,HOST,*UNITS,'-o',folder/mode])
        invoke(mode, [folder/mode])
    code = (ROOT/UNIT).read_text()
    for name, before, after, expect in CASES:
        if code.count(before)!=1:
            raise RuntimeError('mutation anchor '+name)
        source = folder/(name+'.c')
        source.write_text(code.replace(before,after))
        invoke(name+'-build', [*flags, f'-DTASKMAN_SOURCE="{source}"',HOST,*UNITS,'-o',folder/name])
        invoke(name,[folder/name],expect)
    if hashes()!=start:
        raise RuntimeError('inputs changed during run')
    result = dict(status='PASS', builds=3, controls=[name for name,*_ in CASES], expected=EXPECTED)
    (folder/'receipt.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(result))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',required=True,type=Path)
    run(parser.parse_args().output.resolve())
