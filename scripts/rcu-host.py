"""Freeze and run independent, actual-C RCU cases including causal controls."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import time

CORE = 'kernel/src/core/rcu.c'
REGISTRY = 'kernel/src/core/task_registry.c'
SUITES = {'primitive': ['nesting', 'stall', 'wide', 'pressure', 'barrier', 'alternating'],
          'registry': ['publication','removal','pages','names']}
MUTANTS = [
    ('late-pin', CORE, 'preempt_disable();\n    bool interrupt;\n    rcu_reader_t *reader=local_reader(&interrupt);',
     'bool interrupt;\n    rcu_reader_t *reader=local_reader(&interrupt);\n    preempt_disable();', 'nesting','identify-before-pin'),
    ('public-too-soon', REGISTRY, '++g_registry_stats.publications;',
     '++g_registry_stats.publications; commit_tail();', 'publication', 'private-append'),
    ('reopen', REGISTRY, 'task->reap_claimed || !task->registry_registered || task->id!=handle.id',
     'task->id!=handle.id', 'removal', 'closed'),
    ('poison-link', REGISTRY, 'rcu_assign_pointer(node->prev->next,node->next);',
     'rcu_assign_pointer(node->prev->next,node->next); node->next=node;', 'removal', 'old-link'),
    ('name-blind', REGISTRY, '!READ_VIEW(changing) && READ_VIEW(observation)==capture->observation',
     '!READ_VIEW(changing)', 'pages', 'name-version'),
    ('skip-unwind', REGISTRY, 'else if (task_registry_put(&ref)!=TASK_REGISTRY_OK)',
     'else if (false && task_registry_put(&ref)!=TASK_REGISTRY_OK)', 'pages', 'unwind'),
    ('ignore-depth', CORE, 'reader && !SAMPLE(reader->depth)', 'reader', 'stall', 'missing-cpu'),
    ('omit-member', CORE, 'i<slots;i++)\n            if (__atomic_load_n(&readers',
     'i+1<slots;i++)\n            if (__atomic_load_n(&readers', 'stall', 'missing-cpu'),
    ('old-ack', CORE, '__ATOMIC_ACQUIRE)!=announced)', '__ATOMIC_ACQUIRE)==0)', 'stall', 'stale-ack'),
    ('early-release', CORE, 'if (!head || head->target>completed)', 'if (!head)', 'pressure', 'early-reuse'),
    ('barrier-before-return', CORE, 'tails[i]=queues[i].submitted;',
     'tails[i]=queues[i].completed;', 'barrier', 'barrier-running'),
    ('no-budget', CORE, 'i<RCU_DISPATCH_BUDGET;', 'i<RCU_QUEUE_LIMIT;', 'pressure', 'budget'),
    ('inline-reuse', CORE, 'if (head->state!=RCU_FREE) result=RCU_BUSY;',
     'if (head->state==RCU_RUNNING) result=RCU_BUSY;', 'pressure', 'duplicate'),
]
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def write(path, value):
    path.write_text(json.dumps(value, sort_keys=True, indent=2) + '\n')


def plan(suite):
    names = [suite] if suite else list(SUITES)
    inputs = ['scripts/rcu-host.c', 'scripts/test-rcu.sh', 'scripts/rcu-host.py',
              'kernel/src/core/spinlock.c', CORE]
    inputs += sorted(str(p) for p in Path('kernel').rglob('*.h'))
    if 'registry' in names:
        inputs += [REGISTRY, 'scripts/rcu-registry-host.c']
    return dict(schema=1, inputs={p: digest(p) for p in inputs}, roles=MODES,
                suites={name: SUITES[name] for name in names},
                mutations=[m for m in MUTANTS if any(m[4] in SUITES[k] for k in names)],
                timeout=30, guest_boots=0,
                seams='TLS virtual CPU, IF, preemption delivery, interrupt snapshot, scheduler waits, clock and warning transport')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('directory', type=Path)
    parser.add_argument('--suite', choices=list(SUITES))
    args = parser.parse_args()
    directory = args.directory.resolve()
    directory.mkdir(parents=True)
    frozen = plan(args.suite)
    write(directory / 'plan.json', frozen)
    records = []

    def run(name, argv, expected, stdout='', stderr=''):
        start = time.time_ns()
        try:
            p = subprocess.run(argv, capture_output=True, timeout=frozen['timeout'])
            out, err, code = p.stdout, p.stderr, p.returncode
        except subprocess.TimeoutExpired as e:
            out, err, code = e.stdout or b'', e.stderr or b'', 'TIMEOUT'
        end = time.time_ns()
        (directory / (name+'.out')).write_bytes(out)
        (directory / (name+'.err')).write_bytes(err)
        valid = code == expected and out == stdout.encode() and err == stderr.encode()
        records.append(dict(name=name, argv=argv, start=start, end=end, code=code,
                            expected=expected, valid=valid, binary=digest(argv[0]) if expected is not None
                            and argv[0]!='gcc' else None))
        write(directory / 'attempts.json', records)
        if not valid:
            raise SystemExit(f'{name} exit {code}: {out[:300]} {err[:800]}')

    for name, cases in frozen['suites'].items():
        controls = [m for m in frozen['mutations'] if m[4] in cases]
        for mode, flags in MODES.items():
            for mutation in [None, *controls]:
                label = name+'-'+mode+('-'+mutation[0] if mutation else '')
                binary = directory / label
                argv = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                        '-pthread', '-no-pie', '-iquote', 'kernel/src/core', *flags]
                if name == 'registry':
                    argv += ['-DTEST_REGISTRY=1']
                if mutation:
                    _, source, old, new, case, marker = mutation
                    text = Path(source).read_text()
                    if text.count(old) != 1:
                        raise ValueError((label, old, text.count(old)))
                    path = binary.with_suffix('.c')
                    path.write_text(text.replace(old, new))
                    macro = 'RCU_SOURCE' if source == CORE else 'REGISTRY_SOURCE'
                    argv += [f'-D{macro}="{path}"']
                run(label+'-build', argv+['scripts/rcu-host.c', 'kernel/src/core/spinlock.c',
                                          '-o', str(binary)], 0)
                if mutation:
                    run(label, [str(binary), case], 19, stderr='REJECT '+marker+'\n')
                else:
                    for case in cases:
                        run(label+'-'+case, [str(binary), case], 0, stdout='RCU PASS '+case+'\n')
    if frozen != plan(args.suite):
        raise ValueError('source changed')
    result = dict(status='PASS', plan=digest(directory/'plan.json'),
                  builds=sum(r['argv'][0]=='gcc' for r in records),
                  positives=sum(r['argv'][0]!='gcc' and r['expected']==0 for r in records),
                  controls=sum(r['expected']==19 for r in records))
    write(directory/'result.json', result)
    print(json.dumps(result))


if __name__ == '__main__':
    main()
