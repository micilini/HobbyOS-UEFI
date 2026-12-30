#!/usr/bin/env python3
"""Exercise the real topology/native source boundary with synthetic captures."""
import hashlib
import json
from pathlib import Path
import shutil
import tempfile
import memory_evidence as E
import memory_current as M
import cpu_topology_current as C
import registry_accounting_current as R
import task_state_current as S
import runqueue_current as Q
import wake_current as W
import per_cpu_evidence as V

SOURCES = ('scripts/cpu_topology_current.py', 'scripts/registry_accounting_current.py',
           'scripts/task_state_current.py', 'scripts/runqueue_current.py', 'scripts/wake_current.py',
           'scripts/memory_current.py',
           'scripts/test-topology-source-revisions.py')


def source_hashes():
    names = list(SOURCES)
    if W.enabled() and W.selected_contract() is not W:
        names.append('scripts/reschedule_current.py')
        if __import__('remote_wake_current').enabled():
            names.append('scripts/remote_wake_current.py')
            if __import__('global_class_current').enabled():
                names.append('scripts/global_class_current.py')
                if __import__('idle_pull_current').enabled():
                    names.append('scripts/idle_pull_current.py')
                    if __import__('task_lifecycle_current').enabled():
                        names.append('scripts/task_lifecycle_current.py')
                        if __import__('load_balance_current').enabled():
                            names.append('scripts/load_balance_current.py')
                            if __import__('timer_bases_current').enabled():
                                names.append('scripts/timer_bases_current.py')
                                if __import__('queued_spinlock_current').enabled():
                                    names.append('scripts/queued_spinlock_current.py')
    if __import__('per_cpu_allocator_current').enabled():
        names.append('scripts/per_cpu_allocator_current.py')
        if __import__('rcu_current').enabled():
            names.append('scripts/rcu_current.py')
    return {name:E.sha(E.ROOT/name) for name in names}


def controls():
    active = W if W.enabled() else Q if Q.enabled() else S if S.enabled() else R if R.enabled() else C
    selected = W.selected_contract() if W.enabled() else active
    prefix = 'WAKE_' if W.enabled() else 'RUNQUEUE_' if Q.enabled() else 'TASK_STATE_' if S.enabled() else 'REGISTRY_ACCOUNTING_' if R.enabled() else 'TOPOLOGY_'
    contract = active.contract()
    previous = json.loads((E.ROOT/'scripts/native-tsc-contract.json').read_text())
    view = C.native_contract()
    inherited = set(json.loads((E.ROOT/R.PREDECESSOR).read_text())['allowed_paths']) if R.enabled() else set()
    if S.enabled(): inherited |= set(json.loads((E.ROOT/S.PREDECESSOR).read_text())['allowed_paths'])
    if Q.enabled(): inherited |= set(json.loads((E.ROOT/S.FILE).read_text())['allowed_paths'])
    if W.enabled(): inherited |= set(json.loads((E.ROOT/Q.FILE).read_text())['allowed_paths'])
    if selected is not active: inherited |= set(json.loads((E.ROOT/W.FILE).read_text())['allowed_paths'])
    if __import__('remote_wake_current').enabled():
        inherited |= set(json.loads((E.ROOT/__import__('remote_wake_current').PREDECESSOR).read_text())['allowed_paths'])
        if __import__('global_class_current').enabled():
            inherited |= set(json.loads((E.ROOT/__import__('global_class_current').PREDECESSOR).read_text())['allowed_paths'])
            if __import__('idle_pull_current').enabled():
                inherited |= set(json.loads((E.ROOT/__import__('idle_pull_current').PREDECESSOR).read_text())['allowed_paths'])
                if __import__('task_lifecycle_current').enabled():
                    inherited |= set(json.loads((E.ROOT/__import__('task_lifecycle_current').PREDECESSOR).read_text())['allowed_paths'])
                    if __import__('load_balance_current').enabled():
                        inherited |= set(json.loads((E.ROOT/__import__('load_balance_current').PREDECESSOR).read_text())['allowed_paths'])
                        if __import__('timer_bases_current').enabled():
                            inherited |= set(json.loads((E.ROOT/__import__('timer_bases_current').PREDECESSOR).read_text())['allowed_paths'])
                            if __import__('queued_spinlock_current').enabled():
                                inherited |= set(json.loads((E.ROOT/selected.PREDECESSOR).read_text())['allowed_paths'])
    if __import__('per_cpu_allocator_current').enabled():
        inherited |= set(json.loads((E.ROOT/__import__('queued_spinlock_current').PREDECESSOR).read_text())['allowed_paths'])
    if __import__('rcu_current').enabled():
        inherited |= set(json.loads((E.ROOT/__import__('queued_spinlock_current').FILE).read_text())['allowed_paths'])
    assert set(view['allowed_paths']) == set(previous['allowed_paths']) | inherited | set(contract['allowed_paths'])
    cases = []
    with tempfile.TemporaryDirectory(prefix='topology-source-revisions-') as temporary:
        root = Path(temporary)
        copied = {*contract['immutable_reviewed_anchors'], *contract['promoted_sources'], selected.FILE, selected.PREDECESSOR}
        # The wake successor also authenticates the complete build closure.
        # A synthetic capture must supply those real bytes before testing drift.
        if W.enabled(): copied.update(E.input_paths())
        for name in copied:
            target = root/name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(E.ROOT/name, target)
        anchors = root/'captured.sha256'

        def capture(names, changed=()):
            anchors.write_text(''.join(
                (hashlib.sha256((root/name).read_bytes()+b'previous capture').hexdigest()
                 if name in changed else E.sha(root/name))+'  '+name+'\n' for name in names))

        def expect(name, reason, operation):
            try:
                operation()
            except ValueError as error:
                assert str(error) == reason, (name, str(error))
            else:
                raise AssertionError('Invalid source revision accepted: '+name)
            cases.append(dict(name=name, reason=reason))

        runtime = 'kernel/src/core/scheduler.c' if R.enabled() else 'kernel/src/smp/cpu_topology.c'
        successor = ('scripts/reschedule-ipi.py' if selected is not active else
                     'scripts/scheduler-wake.py' if W.enabled() else 'scripts/per-cpu-runqueue.py' if Q.enabled() else 'scripts/task-state-locks.py' if S.enabled() else
                     'scripts/scheduler-registry-accounting.py' if R.enabled() else 'scripts/cpu-topology.py')
        inherited = 'scripts/per-cpu-area.py'
        protected = 'scripts/verify-interrupt-bringup.py'
        capture((runtime, successor, inherited, selected.FILE))
        assert M.source_manifest(anchors, root) == []
        capture((runtime, successor, selected.FILE), (successor, selected.FILE))
        revisions = M.source_manifest(anchors, root)
        assert [row['path'] for row in revisions] == [successor, selected.FILE]
        assert all(row['captured_sha256'] != row['replay_sha256'] for row in revisions)
        capture((runtime, inherited), (inherited,))
        assert [row['path'] for row in M.source_manifest(anchors, root)] == [inherited]

        allocator = __import__('per_cpu_allocator_current').enabled()
        linked = [('changed-linked-capture', runtime), ('changed-immutable-capture', protected)]
        mutations = [
            ('changed-promoted-bytes', successor, prefix+'PROMOTED_SOURCE: '),
            ('changed-immutable-bytes', protected, prefix+'PROTECTED_SOURCE: '),
        ]
        if __import__('rcu_current').enabled():
            assert runtime in contract['promoted_sources']
            mutations.append(('changed-runtime-bytes', runtime, prefix+'PROMOTED_SOURCE: '))
            for name in ('heap','pmem','rcu','task_registry'):
                directory='memory' if name in ('heap','pmem') else 'core'
                path='kernel/src/'+directory+'/'+name+'.c'
                group='immutable_reviewed_anchors' if directory=='memory' else 'promoted_sources'
                assert path in contract[group]
                linked.append(('changed-'+name+'-capture',path))
                kind='PROTECTED_SOURCE: ' if directory=='memory' else 'PROMOTED_SOURCE: '
                mutations.append(('changed-'+name+'-bytes',path,prefix+kind))
        elif allocator:
            # This successor preserves the scheduler and promotes the two backends.
            assert runtime in contract['immutable_reviewed_anchors']
            mutations.append(('changed-runtime-bytes', runtime, prefix+'PROTECTED_SOURCE: '))
            for name in ('heap', 'pmem'):
                path = 'kernel/src/memory/'+name+'.c'
                assert path in contract['promoted_sources']
                linked.append(('changed-'+name+'-capture', path))
                mutations.append(('changed-'+name+'-bytes', path, prefix+'PROMOTED_SOURCE: '))
        else:
            mutations.append(('changed-runtime-bytes', runtime, prefix+'PROMOTED_SOURCE: '))
        for name, path in linked:
            capture((path,), (path,))
            expect(name, 'current linked/protected source drift: '+path,
                   lambda: M.source_manifest(anchors, root))
        unknown = 'scripts/unreviewed-synthetic-source.py'
        (root/unknown).write_text('# Explicitly synthetic unreviewed input.\n')
        capture((unknown,), (unknown,))
        expect('unreviewed-path', 'current linked/protected source drift: '+unknown,
               lambda: M.source_manifest(anchors, root))
        for name, path, reason_prefix in mutations:
            target = root/path
            original = target.read_bytes()
            capture((path,))
            target.write_bytes(original+b'\n# Synthetic byte mutation.\n')
            try:
                expect(name, reason_prefix+path, lambda: M.source_manifest(anchors, root))
            finally:
                target.write_bytes(original)
        target = root/selected.FILE
        original = target.read_bytes()
        changed = json.loads(original)
        changed['predecessor_sha256'] = '0'*64
        target.write_text(json.dumps(changed))
        try:
            expect('changed-predecessor', prefix+('PREDECESSOR_CHANGED' if W.enabled() else 'PREDECESSOR_CONTRACT_CHANGED'),
                   lambda: M.source_manifest(anchors, root))
        finally:
            target.write_bytes(original)
        capture((runtime, runtime))
        expect('duplicate-anchor', 'current source anchor format/duplicate',
               lambda: M.source_manifest(anchors, root))
    return dict(status='PASS', positive=3, negative_controls=cases, guest_boots=0,
                scope='Actual successor/native contract and source-manifest reader; copied inputs and explicitly synthetic capture deltas. Runtime equality and protected anchors remain mandatory.')


def run(evidence):
    target = evidence/'topology-source-revisions.json'
    if target.exists():
        return verify(evidence)
    attempt = V.module('memory-observation-gate').run(evidence, 'topology-source-revisions',
                ['python3', '-B', SOURCES[-1]])
    output = json.loads((attempt/'stdout.log').read_text())
    E.write(target, dict(schema=1, proof=output, source_sha256=source_hashes(),
                        attempt=attempt.relative_to(evidence).as_posix()))
    return verify(evidence)


def verify(evidence):
    row = json.loads((evidence/'topology-source-revisions.json').read_text())
    E.require(row['schema'] == 1 and row['source_sha256'] == source_hashes(),
              'TOPOLOGY_SOURCE_REVISION_BINDING')
    path = evidence/row['attempt']
    command = json.loads((path/'command.json').read_text())
    E.require(command['exit_status'] == 0 and command['stdout_sha256'] == E.sha(path/'stdout.log'),
              'TOPOLOGY_SOURCE_REVISION_EXECUTION')
    E.require(row['proof'] == json.loads((path/'stdout.log').read_text()) == controls(),
              'TOPOLOGY_SOURCE_REVISION_CAUSAL_REPLAY')
    return row['proof']


if __name__ == '__main__':
    print(json.dumps(controls(), sort_keys=True))
