#!/usr/bin/env python3
"""Current queued implementation, real GS counter and causal controls."""
import argparse
import json
from pathlib import Path

import per_cpu_evidence as V

ROOT = Path(__file__).resolve().parents[1]
LOCK = 'kernel/src/core/spinlock.c'
HOST = 'scripts/queued-spinlock-host.c'
CASES = ('basic', 'ordered', 'tail-race', 'bootstrap', 'release-race',
         'pending-race', 'try-race', 'nested', 'fifo', 'capacity', 'stress')


def producer():
    native = V.module('task-state-locks-host')
    native.MARKERS['queued'] = 'PASS case='

    def change(name, case, why, old, new):
        return (name, LOCK, old, new, 'queued', (case,), 41, 'REJECT '+why)

    native.MUTANTS = [
        change('erase-live', 'basic', 'live-reinit',
               'if (!spinlock_quiescent(lock)) return;', '(void)spinlock_quiescent(lock);'),
        change('busy-try-writes', 'basic', 'try-residue',
               'if (expected != 0)\n    {',
               'if (expected != 0)\n    {\n        __atomic_fetch_or(&lock->word, SPINLOCK_PENDING, __ATOMIC_RELAXED);'),
        change('gap-try', 'tail-race', 'try-busy-rmw',
               'if (expected != 0)', 'if (expected & SPINLOCK_OWNED)'),
        change('lose-try-pin', 'try-race', 'try-race',
               '        preempt_enable();\n        return 0;\n    }\n    QUEUE_EVENT(try_success',
               '        return 0;\n    }\n    QUEUE_EVENT(try_success'),
        change('lose-flags', 'basic', 'irq-restore',
               '    irq_restore(flags);', '    irq_restore(flags | 512u);'),
        change('drain-arrival', 'release-race', 'release-race',
               '__atomic_fetch_sub(&lock->word, SPINLOCK_HELD, __ATOMIC_RELEASE);',
               '__atomic_store_n(&lock->word, 0, __ATOMIC_RELEASE);'),
        change('clear-tail', 'ordered', 'release-preserve',
               '__atomic_fetch_sub(&lock->word, SPINLOCK_HELD, __ATOMIC_RELEASE);',
               '{ __atomic_fetch_sub(&lock->word, SPINLOCK_HELD, __ATOMIC_RELEASE);\n'
               '          __atomic_fetch_and(&lock->word, ~QUEUE_TAIL_MASK, __ATOMIC_RELEASE); }'),
        change('lose-pending', 'ordered', 'pending-tail',
               '(desired & ~QUEUE_TAIL_MASK) |', '(desired & ~(QUEUE_TAIL_MASK | SPINLOCK_PENDING)) |'),
        change('claim-unowned-pending', 'bootstrap', 'pending-owner',
               'if ((state & SPINLOCK_OWNED) && ((rank -', 'if (((rank -'),
        change('wrong-arrival', 'fifo', 'exact-distance',
               'QUEUE_EVENT(admitted, state, fast ? QUEUE_MASK : state >> QUEUE_A_SHIFT', 'QUEUE_EVENT(admitted, state, fast ? QUEUE_MASK : 1u + (state >> QUEUE_A_SHIFT)'),
        change('early-recycle', 'ordered', 'link-recycle',
               'QUEUE_EVENT(link_wait, state, code);',
               '__atomic_store_n(&node->active, 0, __ATOMIC_RELEASE);\n        QUEUE_EVENT(link_wait, state, code);'),
        change('skip-promotion', 'ordered', 'promotion',
               'if (!__atomic_load_n(&node->promoted, __ATOMIC_ACQUIRE))',
               'if (__atomic_load_n(&node->promoted, __ATOMIC_ACQUIRE) == 2)'),
        change('duplicate-wake', 'ordered', 'duplicate-wake',
               '        __atomic_store_n(&queue_node(next)->promoted, 1, __ATOMIC_RELEASE);\n'
               '        QUEUE_EVENT(signalled, state, next);',
               '        for (unsigned copy=0; copy<2; ++copy) {\n'
               '            __atomic_store_n(&queue_node(next)->promoted, 1, __ATOMIC_RELEASE);\n'
               '            QUEUE_EVENT(signalled, state, next);\n        }'),
        change('fifth-node', 'nested', 'foreign-node',
               '    return 0;\n}\n\nstatic inline bool queue_replace',
               '    return 1u + (slot+1u)*QUEUE_NODES;\n}\n\nstatic inline bool queue_replace'),
        change('swap-slots', 'ordered', 'node-slot',
               'uint32_t code = 1u + slot * QUEUE_NODES + index;',
               'uint32_t code = 1u + (slot ^ 1u) * QUEUE_NODES + index;'),
        change('direct-overtake', 'nested', 'rank-bypass',
               'queue_head(state) != rank)', '(code == 0 && queue_head(state) != rank))'),
        change('leak-node', 'pending-race', 'node-return',
               '__atomic_store_n(&node->active, 0, __ATOMIC_RELEASE);',
               '__atomic_store_n(&node->active, 1, __ATOMIC_RELEASE);'),
    ]

    def inputs():
        sources = [HOST, LOCK, 'kernel/src/core/preempt.c','scripts/queued-spinlock-host.py',
                   'scripts/task-state-locks-host.py']
        sources += [p.relative_to(ROOT).as_posix() for base in ('kernel', 'shared')
                    for p in (ROOT/base).rglob('*.h')]
        return {p: native.sha(ROOT/p) for p in sorted(set(sources))}

    def compile_arguments(target, mode, binary, mutation=None, source_root=ROOT):
        assert target == 'queued'
        defines = [f'-DQUEUED_IMPLEMENTATION="{mutation[1]}"'] if mutation else []
        return ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
                '-pthread', '-no-pie', '-DHOBBYOS_PREEMPT_HOST_TEST=1',
                '-iquote', str(Path(source_root)/'kernel/src/core'),
                *native.MODES[mode], *defines, HOST, 'kernel/src/core/preempt.c', '-o', str(binary)]

    def population():
        rows = []
        for mode in native.MODES:
            rows += [(case+'-'+mode, 'queued', mode, (case,), 0, None, None) for case in CASES]
            rows += [(name+'-'+mode, target, mode, args, status, assertion, (path, name+'.c'))
                     for name, path, _, _, target, args, status, assertion in native.MUTANTS]
        return rows

    native.inputs, native.compile_arguments, native.population = inputs, compile_arguments, population
    verify_native = native.verify

    def verify(directory):
        directory = Path(directory)
        result = verify_native(directory)
        record = json.loads((directory/'result.json').read_bytes())
        if record['status'] != 'PASS_ACTUAL_C' or record['guest_boots'] != 0:
            raise ValueError('QUEUE_STATUS')
        for name, _, _, args, status, reason, _ in population():
            stdout = (directory/(name+'-execute.stdout')).read_text()
            stderr = (directory/(name+'-execute.stderr')).read_text()
            if status:
                if stderr != reason+'\n' or stdout:
                    raise ValueError('QUEUE_REJECTION_'+name)
            elif stderr or not stdout.startswith('PASS case='+args[0]+' size=8 nodes=4 total='):
                raise ValueError('QUEUE_POSITIVE_'+name)
        return result

    native.verify = verify
    return native


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode', choices=('run','verify'))
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    runner = producer()
    if args.mode == 'run':
        runner.run(args.evidence)
    print(json.dumps(runner.verify(args.evidence), sort_keys=True))
