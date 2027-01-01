#!/usr/bin/env python3
"""Run the scaling command and acceptance code at real mask capacity on a serial fixture."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
UNIT = 'kernel/src/shell/commands/scaling_probe.c'
HOST = 'scripts/scaling-probe-host.c'
READER = 'scripts/test-scaling-probe-host.py'
CPUS = (1, 4, 24, 33, 65, 129, 2048)
WORKERS = (1, 4, 24, 48)
MASK = (1 << 64)-1
FLAGS = ['gcc', '-std=gnu11', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
         '-iquote', str(Path(UNIT).parent)]
MODES = {'normal': ['-O2'], 'ubsan': ['-O1', '-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-O1', '-fno-omit-frame-pointer', '-fsanitize=address', '-fno-sanitize-recover=all']}
MUTANTS = {
    'duplicate': ('(seen[n/64] & (UINT64_C(1) << (n%64)))', 'false', 'p->locks[767].order'),
    'early-lock': ('p->locks[i].begin < j->start', 'false', 'p->locks[767].begin'),
    'inverted-wait': ('p->locks[i].acquired < p->locks[i].begin', 'false', 'p->locks[767].acquired'),
    'inverted-hold': ('p->locks[i].leaving < p->locks[i].acquired', 'false', 'p->locks[767].leaving'),
    'timed-wait': ('b->wait_unavailable-a->wait_unavailable == ITEMS', 'true', 's->wait_unavailable'),
    'timed-hold': ('b->hold_unavailable-a->hold_unavailable == ITEMS', 'true', 's->hold_unavailable'),
    'missing-release': ('b->released-a->released == ITEMS', 'true', 's->released'),
    'notification': ('b->notice.indeterminate', 'false', 'cpu->notice.indeterminate'),
    'queue': ('b->queued < a->queued', 'false', 'cpu->queued'),
    'retargeted': ('j->last != j->target', 'false', 'w->last'),
    'stale-generation': ('j->observed.lifecycle_generation != j->task.lifecycle_generation',
                         'false', 'w->observed.lifecycle_generation'),
    'missing-sleep': ('j->sleeps != j->items/GROUP', 'false', 'w->sleeps'),
    'deadline': ('p->finish-p->start > LIMIT_NS', 'false', 'p->finish'),
    'narrow-mask': ('w->target%64', 'w->target%32', 'opt->affinity->words[word] == wanted'),
}


def require(condition, reason):
    if not condition:
        raise RuntimeError(reason)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def dependencies():
    output = subprocess.check_output(FLAGS+['-MM', HOST], cwd=ROOT, text=True)
    names = {str((ROOT/name).resolve().relative_to(ROOT)) for name in
             output.replace('\\\n', ' ').split()[1:]} | {READER}
    require({HOST, UNIT} <= names, 'missing probe inputs')
    return {n:sha(ROOT/n) for n in sorted(names)}


def command(path, label, argv):
    result = subprocess.run(argv, cwd=ROOT, env=dict(os.environ, TMPDIR=str(path)),
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=90)
    (path/(label+'.json')).write_text(json.dumps(dict(argv=argv, code=result.returncode,
        stdout=result.stdout.decode(), stderr=result.stderr.decode()), indent=2)+'\n')
    return result.returncode


def capture(path, name):
    path.mkdir()
    flags = FLAGS+MODES.get(name, ['-O1'])
    if name in MUTANTS:
        old, new, _ = MUTANTS[name]
        source = (ROOT/UNIT).read_text()
        require(source.count(old) == 1, 'mutation preimage '+name)
        changed = path/'changed.c'
        changed.write_text(source.replace(old, new))
        flags.append(f'-DSCALING_PROBE_UNIT="{changed}"')
    exe = str(path/'host')
    require(command(path, 'compile', flags+[HOST, '-o', exe]) == 0, 'compile '+name)
    command(path, 'run', [exe])


def item_digests():
    # Recompute every item independently, including unsigned wraparound.
    result = []
    for i in range(768):
        h = 14695981039346656037 ^ i
        for word in range(i << 32, (i << 32)+512):
            h = ((h ^ word)*1099511628211) & MASK
        result.append(h)
    return result


def verify(path, name, items):
    build = json.loads((path/'compile.json').read_text())
    run = json.loads((path/'run.json').read_text())
    require(build['code'] == 0 and not build['stderr'], 'compiler diagnostic '+name)
    files = {f.name:sha(f) for f in sorted(path.iterdir()) if f.is_file()}
    if name in MUTANTS:
        old, new, reason = MUTANTS[name]
        require((path/'changed.c').read_text() == (ROOT/UNIT).read_text().replace(old,new) and
                run['code'] == 41 and run['stderr'] == f'REFUSED {reason}\n', 'mutant '+name)
        return dict(reason=reason, files=files)
    lines = run['stdout'].splitlines()
    require(run['code'] == 0 and not run['stderr'] and len(lines) == 29 and
            lines[-1] == 'PASS_SCALING_HOST cases=28 refused=21', 'host result '+name)
    pairs = [(n, w) for n in CPUS for w in WORKERS]
    for line, (n, w) in zip(lines, pairs):
        observed = json.loads(line)
        jobs = []
        for i in range(w):
            slot = i*(n-1)//(w-1) if 1 < w <= n else i % n
            jobs.append([slot, 768//w, 96//w, sum(items[i::w]) & MASK])
        require(observed == dict(cpus=n, workers=w, refused=50, acquisitions=768, sleeps=96,
                                 bytes=3*1024*1024, digest=sum(items) & MASK, jobs=jobs),
                f'work accounting {name} CPUs={n} workers={w}')
    return dict(files=files, matrix=28, record_refusals=28*50, fault_refusals=21,
                output_hash=hashlib.sha256(run['stdout'].encode()).hexdigest())


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--output', type=Path)
    group.add_argument('--replay', type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    root = (args.output or args.replay).resolve()
    path = root/'receipt.json'
    if args.replay:
        saved = json.loads(path.read_text())
        sources = saved['sources']
        require({UNIT, HOST, READER} <= sources.keys(), 'missing source inventory')
    else:
        root.mkdir(parents=True, exist_ok=False)
        sources = dependencies()
    items = item_digests()
    results = {}
    for name in (*MODES, *MUTANTS):
        if not args.replay:
            capture(root/name, name)
        results[name] = verify(root/name, name, items)
    require(len({results[mode]['output_hash'] for mode in MODES}) == 1,
            'different work across sanitizers')
    require(sources == {n:sha(ROOT/n) for n in sources}, 'changed scaling sources')
    report = dict(status='PASS_SCALING_HOST_CONTROLS', sources=sources, trials=results,
                  cpus=list(CPUS), workers=list(WORKERS), mutants=len(MUTANTS))
    if args.replay:
        require(report == saved, 'different scaling replay')
    else:
        path.write_text(json.dumps(report, indent=2)+'\n')
    print(report['status'], sha(path))


if __name__ == '__main__':
    main()
