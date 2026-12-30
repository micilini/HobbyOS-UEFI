#!/usr/bin/env python3
"""Exercise current and historical native snapshot-consumer source fences."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

import memory_evidence as E
import per_cpu_evidence as V


def run(evidence):
    V.module('per-cpu-runqueue')
    V.module('per-cpu-area').environment()
    import lock_validator_current as guard
    import runqueue_current as queues
    declared = queues.contract()
    queue_bytes = (E.ROOT / queues.FILE).read_bytes()
    queue_contract = json.loads(queue_bytes)
    wake_successor = declared['name'] == 'scheduler-wake-publication'
    accepted = queue_contract if wake_successor else declared
    inherited = guard.contract()
    consumers = ('kernel/src/shell/commands/cmd_taskman.c',
                 'kernel/src/shell/commands/cmd_taskmantest.c')
    unchanged = ('kernel/src/core/clock.c', 'kernel/src/core/switch.S',
                 'kernel/src/graphics/graphics.c', 'kernel/src/core/task_format.c')
    paths = consumers + unchanged
    original = {name: subprocess.check_output(['git', 'show', guard.BASE + ':' + name], cwd=E.ROOT)
                for name in paths}
    historical = {name: guard.native_source_delta(name, data) for name, data in original.items()}
    actual = {name: (E.ROOT / name).read_bytes() for name in paths}
    queue_sources = {}
    for name in consumers:
        parent = subprocess.check_output(['git', 'show', queues.BASE + ':' + name], cwd=E.ROOT)
        E.require(parent == historical[name] and hashlib.sha256(parent).hexdigest() ==
                  accepted['promoted_sources'][name]['baseline_sha256'], 'SNAPSHOT_BINDING_AUTHENTIC_PARENT')
        if wake_successor:
            import wake_current
            queue_source = subprocess.check_output(['git', 'show', wake_current.BASE + ':' + name], cwd=E.ROOT)
            queue_sources[name] = queue_source
            E.require(hashlib.sha256(queue_source).hexdigest() ==
                      accepted['promoted_sources'][name]['candidate_sha256'],
                      'SNAPSHOT_BINDING_AUTHENTIC_QUEUE_PARENT')
    guard.native_source_guard(paths)
    positives = ['actual-current-source', 'isolated-current-source']
    negatives = []

    def reject(label, operation, expected):
        try:
            operation()
        except ValueError as error:
            E.require(str(error) == expected, 'SNAPSHOT_BINDING_UNRELATED_REJECTION: ' + label)
            negatives.append(dict(name=label, reason=str(error)))
        else:
            raise ValueError('SNAPSHOT_BINDING_MUTATION_ACCEPTED: ' + label)

    with tempfile.TemporaryDirectory(prefix='native-snapshot-binding-') as temporary:
        root = Path(temporary)
        (root / 'scripts').mkdir()
        (root / queues.FILE).write_bytes(queue_bytes)
        for name, data in actual.items():
            path = root / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

        def base_source(argv, **unused):
            E.require(argv[:2] == ['git', 'show'] and argv[2].startswith(guard.BASE + ':'),
                      'SNAPSHOT_BINDING_BASE_QUERY')
            return original[argv[2].split(':', 1)[1]]

        # Only the temporary filesystem/Git boundary is substituted. Both
        # production source-guard branches and their comparisons execute.
        with patch.object(guard, 'contract', return_value=inherited), \
                patch.object(queues, 'contract', return_value=declared), \
                patch.object(guard.subprocess, 'check_output', side_effect=base_source):
            guard.native_source_guard(paths, root)
            for name in consumers:
                path = root / name
                path.write_bytes(actual[name] + b'\n/* unbound edit */\n')
                reject('changed-consumer:' + name, lambda: guard.native_source_guard(paths, root),
                       'LOCK_NATIVE_SOURCE_DELTA: ' + name)
                path.write_bytes(actual[name])
                for kind in ('missing-promotion', 'wrong-baseline', 'wrong-candidate'):
                    bad = copy.deepcopy(declared)
                    if kind == 'missing-promotion':
                        del bad['promoted_sources'][name]
                    else:
                        key = 'baseline_sha256' if kind == 'wrong-baseline' else 'candidate_sha256'
                        bad['promoted_sources'][name][key] = '0' * 64
                    reason = 'LOCK_NATIVE_SOURCE_DELTA: ' if kind == 'wrong-candidate' else 'LOCK_NATIVE_SNAPSHOT_BASELINE: '
                    if (kind == 'wrong-candidate' and wake_successor and
                            declared['promoted_sources'][name]['baseline_sha256'] ==
                            accepted['promoted_sources'][name]['baseline_sha256']):
                        reason = 'LOCK_NATIVE_SNAPSHOT_BASELINE: '
                    with patch.object(queues, 'contract', return_value=bad):
                        reject(kind + ':' + name, lambda: guard.native_source_guard(paths, root), reason + name)
            if wake_successor:
                bad = copy.deepcopy(declared)
                bad['predecessor_sha256'] = '0' * 64
                with patch.object(queues, 'contract', return_value=bad):
                    reject('wrong-predecessor-hash', lambda: guard.native_source_guard(paths, root),
                           'LOCK_NATIVE_SNAPSHOT_PREDECESSOR')
                for name in consumers:
                    for key in ('baseline_sha256', 'candidate_sha256'):
                        bad_parent = copy.deepcopy(queue_contract)
                        bad_parent['promoted_sources'][name][key] = '0' * 64
                        (root / queues.FILE).write_text(json.dumps(bad_parent))
                        # Even a self-consistent declared intermediate digest
                        # cannot substitute the historical or accepted bytes.
                        bad = copy.deepcopy(declared)
                        bad['predecessor_sha256'] = E.sha(root / queues.FILE)
                        with patch.object(queues, 'contract', return_value=bad):
                            reject('wrong-intermediate-' + key + ':' + name,
                                   lambda: guard.native_source_guard(paths, root),
                                   'LOCK_NATIVE_SNAPSHOT_BASELINE: ' + name)
                (root / queues.FILE).write_bytes(queue_bytes)
                for name in consumers:
                    (root / name).write_bytes(queue_sources[name])
                with patch.object(queues, 'contract', return_value=queue_contract):
                    guard.native_source_guard(paths, root)
                    positives.append('accepted-queue-source-without-wake-successor')
                for name in consumers:
                    (root / name).write_bytes(actual[name])
            name = unchanged[0]
            (root / name).write_bytes(actual[name] + b'\n/* unrelated edit */\n')
            reject('unrelated-source', lambda: guard.native_source_guard(paths, root),
                   'LOCK_NATIVE_SOURCE_DELTA: ' + name)
            (root / name).write_bytes(actual[name])
            with patch.object(queues, 'enabled', return_value=False):
                for name in paths:
                    (root / name).write_bytes(historical[name])
                guard.native_source_guard(paths, root)
                positives.append('historical-source-without-current-contract')
                for name in consumers:
                    (root / name).write_bytes(actual[name])
                    reject('current-source-without-current-contract:' + name,
                           lambda: guard.native_source_guard(paths, root), 'LOCK_NATIVE_SOURCE_DELTA: ' + name)
                    (root / name).write_bytes(historical[name])
    result = dict(schema=1, status='PASS', positive_controls=positives, negative_controls=negatives,
                  source={name: hashlib.sha256(data).hexdigest() for name, data in actual.items()},
                  guard_sha256=E.sha(E.ROOT / 'scripts/lock_validator_current.py'),
                  build_input_sha256=E.identity(E.manifest()), harness_sha256=E.identity(E.manifest(harness=True)),
                  new_guest_boots=0, authority='Actual Python source-fence controls; no kernel C execution or VM credit.')
    evidence.mkdir(parents=True, exist_ok=False)
    E.write(evidence / 'result.json', result)
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', type=Path, required=True)
    args = parser.parse_args()
    print(json.dumps(run(args.evidence)))
