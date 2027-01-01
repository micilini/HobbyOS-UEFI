#!/usr/bin/env python3
"""Run the real task usage sampler and display builders, including compiling negative controls."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
HOST = Path('scripts/taskman-usage-host.c')
METRICS = Path('kernel/src/core/task_metrics.c')
VIEW = Path('kernel/src/shell/commands/taskman_view.c')
UNITS = (HOST, METRICS, VIEW, METRICS.with_name('task_format.c'), Path('kernel/src/libc/string.c'))
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
CASES = ('identity', 'gaps', 'shuffle', 'panel', 'widths')
# Label, real source, exact replacement pair, case and required rejection.
CONTROLS = (
    ('generation', METRICS, 'a->lifecycle_generation == b->lifecycle_generation',
     '(uint32_t)a->lifecycle_generation == (uint32_t)b->lifecycle_generation', 'identity', 'generation'),
    ('pid', METRICS, 'a->id != b->id', '(uint32_t)a->id != (uint32_t)b->id', 'identity', 'pid'),
    ('decrease', METRICS, '(int64_t)usage.live_bytes - (int64_t)prior',
     '(int64_t)prior - (int64_t)usage.live_bytes', 'identity', 'delta'),
    ('lost-peak', METRICS, 'sample->peak_bytes = usage.peak_bytes;',
     'sample->peak_bytes = usage.live_bytes;', 'identity', 'peak'),
    ('clock', METRICS, 'now > s->sample_time_ns', 'now != s->sample_time_ns', 'gaps', 'lag'),
    ('missing', METRICS, 'out[i].live_bytes : UINT64_MAX', 'out[i].live_bytes : 0',
     'gaps', 'unknown_baseline'),
    ('zero', METRICS, 'prior != UINT64_MAX && wall', 'prior != UINT64_MAX && prior && wall',
     'gaps', 'zero_baseline'),
    ('invalid-peak', METRICS, 'usage.live_bytes <= usage.peak_bytes &&', '', 'gaps', 'bad_peak'),
    ('range', METRICS, 'usage.peak_bytes <= INT64_MAX', 'true', 'gaps', 'signed_range'),
    ('idle', METRICS, 'task->is_idle || read_usage(', 'read_usage(', 'gaps', 'idle'),
    ('sorted', METRICS, 'sorted ? &s->entries[j]', '(sorted || j < kept) ? &s->entries[j]',
     'shuffle', 'shuffled_delta'),
    ('fixed-live', VIEW, 'memory_size(&b, s->live_bytes, w);',
     'memory_size(&b, m->tasks[selected].kernel_mem_est_bytes, w);', 'panel', 'detail'),
    ('double-count', VIEW, 'memory_size(&b, m->ram.used_bytes, w);',
     'memory_size(&b, m->ram.used_bytes + m->heap.live_bytes, w);', 'panel', 'summary'),
    ('sign', VIEW, "vb_char(&b, '+');", "vb_char(&b, '-');", 'panel', 'partial'),
    ('stale', VIEW, 'vb_text(&b, " STALE")', 'vb_text(&b, " FRESH")', 'panel', 'stale'),
    ('truncation', VIEW, 'm->memory_partial || m->truncated ||', 'm->memory_partial ||',
     'panel', 'truncation'),
    ('unit', VIEW, '"PiB", "EiB"', '"PiB", "EB"', 'widths', 'extremes'),
    ('fixed-row', VIEW, 'memory_size(&bytes, sample->live_bytes,',
     'memory_size(&bytes, task->kernel_mem_est_bytes,', 'widths', 'live_column'),
)


def run(output):
    output.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(output), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    flags = ['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-fno-builtin',
             '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections', '-DHOBBYOS_MAX_CPUS=2048u',
             '-DHOBBYOS_IRQ_LATENCY=0', '-iquote', METRICS.parent, '-iquote', VIEW.parent]

    def execute(label, command, reason=None):
        argv = list(map(str, command))
        result = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=45)
        status = dict(argv=argv, status=result.returncode, expected_failure=reason)
        (output/(label+'.json')).write_text(json.dumps(status)+'\n')
        (output/(label+'.stdout')).write_bytes(result.stdout)
        (output/(label+'.stderr')).write_bytes(result.stderr)
        expected = f'TASKMAN_USAGE_FAIL {reason}\n'.encode() if reason else b''
        if result.returncode != int(bool(reason)) or result.stderr != expected or (reason and result.stdout):
            raise RuntimeError((label, status, result.stderr[-500:]))
        return result.stdout.decode('ascii')

    deps = execute('dependencies', [*flags, '-MM', *UNITS])
    sources = {Path(__file__).resolve().relative_to(ROOT), *UNITS}
    sources.update((ROOT/p).resolve().relative_to(ROOT) for p in deps.split() if p.endswith('.h'))

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sorted(sources)}

    before = hashes()
    (output/'sources.json').write_text(json.dumps(before, indent=2)+'\n')

    def build(label, objects, options):
        target = output/label
        execute(label+'-link', ['gcc', '-no-pie', '-Wl,--gc-sections', *options, *objects, '-o', target])
        return target

    def compile_one(label, source, options):
        obj = output/(label+'.o')
        execute(label+'-compile', [*flags, *options, '-c', source, '-o', obj])
        return obj

    for mode, options in MODES.items():
        objects = {p: compile_one(mode+'-'+p.stem, p, options) for p in UNITS}
        if mode == 'normal':
            normal = objects
        target = build(mode, objects.values(), options)
        for case in CASES:
            if execute(mode+'-'+case, [target, case]) != 'PASS '+case+'\n':
                raise RuntimeError((mode, case))

    rejected = {}
    for label, source, old, new, case, refusal in CONTROLS:
        text = (ROOT/source).read_text()
        if text.count(old) != 1:
            raise ValueError('missing or ambiguous control '+label)
        path = output/(label+'.c')
        path.write_text(text.replace(old, new))
        objects = dict(normal)
        objects[source] = compile_one(label, path, [])
        target = build(label, objects.values(), [])
        execute(label+'-run', [target, case], refusal)
        rejected[label] = refusal

    if before != hashes():
        raise RuntimeError('inputs changed')
    receipt = dict(status='PASS', inputs=before, cases=CASES, modes=list(MODES), rejected=rejected,
                   widths=[71, 251], shuffled_rows=4103, shuffled_frames=6)
    (output/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(f'TASKMAN_USAGE PASS hosted={len(MODES)*len(CASES)} rejected={len(rejected)} widths=71..251')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output.resolve())
