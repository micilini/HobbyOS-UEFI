"""Explicit debug-lock successor; previous contracts and receipts are immutable."""
import hashlib
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E
import tsc_current as TSC

BASE = '595c682b76d72a0ae004318f670997087c112450'
TREE = '0074c1d8592f59114b4f480e33ed4ef018ce2748'
BRANCH = 'feat/smp-concurrency'
NAME = 'lock-validation'
FILE = 'scripts/lock-validation-contract.json'


def enabled():
    value = os.environ.get('LOCK_VALIDATOR_CONTRACT')
    E.require(value in (None, NAME), 'Unknown lock validation contract')
    return value == NAME


def formatter_include_delta(name, original):
    """Exact console annotations, preserving the formatter's include oracle."""
    E.require(name in ('kernel/src/graphics/console.c',
                       'kernel/src/graphics/terminal.c'), 'LOCK_FORMAT_SOURCE')
    expected = original.replace(b'#include "../utils/utils.h"\n', b'', 1)
    if name.endswith('/console.c'):
        changes = (
            (b'static spinlock_t g_console_lock;',
             b'static spinlock_t g_console_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_CONSOLE);'),
            (b'spinlock_init(&g_console_lock);',
             b'spinlock_init_named(&g_console_lock, LOCK_CLASS_CONSOLE);'))
        for before, after in changes:
            E.require(expected.count(before) == 1, 'LOCK_FORMAT_BASE_ANNOTATION')
            expected = expected.replace(before, after, 1)
    return expected


def native_source_delta(name, original):
    """Exact lock annotations admitted by otherwise immutable native checks."""
    changes = {
        'kernel/src/core/clock.c': (
            (b'static spinlock_t g_clock_event_lock;',
             b'static spinlock_t g_clock_event_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_CLOCK_EVENT);'),
            (b'spinlock_init(&g_clock_event_lock);',
             b'spinlock_init_named(&g_clock_event_lock, LOCK_CLASS_CLOCK_EVENT);')),
        'kernel/src/shell/commands/cmd_taskman.c': (
            (b'static spinlock_t g_taskman_stats_lock;',
             b'static spinlock_t g_taskman_stats_lock = SPINLOCK_INITIALIZER(LOCK_CLASS_TASKMAN_STATS);'),),
        'kernel/src/core/modal_session.c': (
            (b'    memset(&g_modal,0,sizeof(g_modal));spinlock_init(&g_modal.lock);',
             b'    lock_validator_retire_range((uintptr_t)&g_modal, sizeof(g_modal));\n'
             b'    memset(&g_modal,0,sizeof(g_modal));spinlock_init_named(&g_modal.lock, LOCK_CLASS_MODAL_SESSION);'),),
        'kernel/src/core/modal_ui.c': (
            (b'    memset(&g_ui, 0, sizeof(g_ui));\n    spinlock_init(&g_ui.lock);',
             b'    lock_validator_retire_range((uintptr_t)&g_ui, sizeof(g_ui));\n'
             b'    memset(&g_ui, 0, sizeof(g_ui));\n'
             b'    spinlock_init_named(&g_ui.lock, LOCK_CLASS_MODAL_UI);'),),
        'kernel/src/core/switch.S': (
            (b'thread_wrapper:\n', b'thread_wrapper:\n'
             b'#if defined(HOBBYOS_LOCK_VALIDATOR) && HOBBYOS_LOCK_VALIDATOR\n'
             b'    mov rdi, 512\n    call lock_validator_irqs_enabling\n#endif\n'),),
    }
    if name in ('kernel/src/graphics/console.c', 'kernel/src/graphics/terminal.c'):
        return formatter_include_delta(name, original)
    for before, after in changes.get(name, ()):
        E.require(original.count(before) == 1, 'LOCK_NATIVE_BASE_ANNOTATION: '+name)
        original = original.replace(before, after, 1)
    return TSC.native_clock_delta(name, original) if TSC.enabled() else original


def native_source_guard(paths, root=E.ROOT):
    """Preserve native freeze fences with a reviewed, exact successor delta."""
    contract(root)
    import runqueue_current as queues
    import reschedule_current as ipi
    current = queues.contract(root) if queues.enabled() else None
    taskman_sources = ('kernel/src/shell/commands/cmd_taskman.c',
                       'kernel/src/shell/commands/cmd_taskmantest.c')
    import remote_wake_current as remote
    import global_class_current as classes
    import idle_pull_current as idle
    import task_lifecycle_current as lifecycle
    import load_balance_current as placement
    import timer_bases_current as timers
    import queued_spinlock_current as queued
    import per_cpu_allocator_current as allocator
    import rcu_current as rcu
    if current is not None and current['name'] == rcu.NAME:
        predecessor = root / rcu.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_RCU_PREDECESSOR')
        accepted = json.loads(predecessor.read_text())
        E.require(accepted['name'] == allocator.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_RCU_TASKMAN_ANCHORS')
        current = accepted
    if current is not None and current['name'] == allocator.NAME:
        predecessor = root / allocator.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_ALLOCATOR_PREDECESSOR')
        accepted_queue = json.loads(predecessor.read_text())
        E.require(accepted_queue['name'] == queued.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_queue['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_ALLOCATOR_TASKMAN_ANCHORS')
        current = accepted_queue
    if current is not None and current['name'] == queued.NAME:
        predecessor = root / queued.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_QUEUED_PREDECESSOR')
        accepted_timers = json.loads(predecessor.read_text())
        E.require(accepted_timers['name'] == timers.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_timers['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_QUEUED_TASKMAN_ANCHORS')
        current = accepted_timers
    if current is not None and current['name'] == timers.NAME:
        predecessor = root / timers.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_TIMER_BASE_PREDECESSOR')
        accepted_placement = json.loads(predecessor.read_text())
        E.require(accepted_placement['name'] == placement.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_placement['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_TIMER_BASE_TASKMAN_ANCHORS')
        current = accepted_placement
    if current is not None and current['name'] == placement.NAME:
        predecessor = root / placement.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_PLACEMENT_PREDECESSOR')
        accepted_lifetime = json.loads(predecessor.read_text())
        E.require(accepted_lifetime['name'] == lifecycle.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_lifetime['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_PLACEMENT_TASKMAN_ANCHORS')
        current = accepted_lifetime
    if current is not None and current['name'] == lifecycle.NAME:
        predecessor = root / lifecycle.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_LIFECYCLE_PREDECESSOR')
        accepted_idle = json.loads(predecessor.read_text())
        E.require(accepted_idle['name'] == idle.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_idle['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_LIFECYCLE_TASKMAN_ANCHORS')
        current = accepted_idle
    if current is not None and current['name'] == idle.NAME:
        predecessor = root / idle.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_IDLE_PREDECESSOR')
        accepted_classes = json.loads(predecessor.read_text())
        E.require(accepted_classes['name'] == classes.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_classes['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_IDLE_TASKMAN_ANCHORS')
        current = accepted_classes
    if current is not None and current['name'] == classes.NAME:
        predecessor = root / classes.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_CLASS_PREDECESSOR')
        accepted_remote = json.loads(predecessor.read_text())
        E.require(accepted_remote['name'] == remote.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_remote['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_CLASS_TASKMAN_ANCHORS')
        current = accepted_remote
    if current is not None and current['name'] == remote.NAME:
        predecessor = root / remote.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_REMOTE_PREDECESSOR')
        accepted_ipi = json.loads(predecessor.read_text())
        E.require(accepted_ipi['name'] == ipi.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_ipi['immutable_reviewed_anchors'][name]
            for name in taskman_sources), 'LOCK_NATIVE_REMOTE_TASKMAN_ANCHORS')
        current = accepted_ipi
    if current is not None and current['name'] == ipi.NAME:
        # The IPI keeps both accepted TASKMAN consumers byte-for-byte. The
        # wake and queue contracts below still prove their original changes.
        import wake_current as wake
        predecessor = root / ipi.PREDECESSOR
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_RESCHEDULE_PREDECESSOR')
        accepted_wake = json.loads(predecessor.read_text())
        E.require(accepted_wake['name'] == wake.NAME and all(
            name not in current['promoted_sources'] and
            current['immutable_reviewed_anchors'].get(name) == accepted_wake['promoted_sources'][name]['candidate_sha256']
            for name in taskman_sources), 'LOCK_NATIVE_RESCHEDULE_TASKMAN_ANCHORS')
        current = accepted_wake
    parent = current
    if current is not None and current['name'] == 'scheduler-wake-publication':
        predecessor = root / queues.FILE
        E.require(E.sha(predecessor) == current['predecessor_sha256'],
                  'LOCK_NATIVE_SNAPSHOT_PREDECESSOR')
        parent = json.loads(predecessor.read_text())
    for name in paths:
        original = subprocess.check_output(['git', 'show', BASE+':'+name], cwd=root)
        expected = native_source_delta(name, original)
        actual = (root/name).read_bytes()
        if current is not None and name in taskman_sources:
            # Authenticate the accepted queue consumer before following the
            # explicit wake successor. Unchanged inherited rows keep their
            # original baseline; changed rows must name the accepted bytes.
            row = current['promoted_sources'].get(name)
            accepted = parent['promoted_sources'].get(name)
            E.require(row is not None and accepted is not None and
                      accepted['baseline_sha256'] == hashlib.sha256(expected).hexdigest() and
                      ((row['baseline_sha256'], row['candidate_sha256']) ==
                       (accepted['baseline_sha256'], accepted['candidate_sha256']) or
                       parent is not current and row['baseline_sha256'] == accepted['candidate_sha256']),
                      'LOCK_NATIVE_SNAPSHOT_BASELINE: '+name)
            E.require(hashlib.sha256(actual).hexdigest() == row['candidate_sha256'],
                      'LOCK_NATIVE_SOURCE_DELTA: '+name)
        else:
            E.require(actual == expected, 'LOCK_NATIVE_SOURCE_DELTA: '+name)


def inherited_source_binding(name, recorded, actual):
    """Follow the immutable accepted scope into this candidate's exact inputs."""
    if TSC.enabled(): return TSC.inherited_source_binding(name,recorded,actual)
    current = contract()
    prior = json.loads((E.ROOT/'scripts/per-cpu-preemption-contract.json').read_text())
    entry = prior['promoted_sources'].get(name)
    if entry is None:
        accepted = prior['immutable_reviewed_anchors'].get(name)
        origins = {accepted}
    else:
        accepted = entry['candidate_sha256']
        origins = {entry['baseline_sha256'], accepted}
    entry = current['promoted_sources'].get(name)
    baseline = entry['baseline_sha256'] if entry else current['immutable_reviewed_anchors'].get(name)
    candidate = entry['candidate_sha256'] if entry else baseline
    return (accepted is not None and recorded in origins and
            baseline == accepted and actual == candidate)


def contract(root=E.ROOT):
    if TSC.enabled(): return TSC.contract(root)
    import tlb_current as T
    value = json.loads((root/FILE).read_text())
    E.require((value['name'], value['base_commit'], value['base_tree'], value['work_branch']) ==
              (NAME, BASE, TREE, BRANCH), 'Lock validation continuity identity')
    E.require(E.sha(root/'scripts/memory-current-requirements.json') == value['requirements_sha256'],
              'The seventeen native families changed')
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path) == digest, 'Lock validation protected source drift: '+path)
    for path, row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/path) == row['candidate_sha256'],
                  'Lock validation source drift: '+path)
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    if TSC.enabled(): return TSC.scope(family)
    value = contract()
    if (E.ROOT/'.git').exists():
        def git(*args):
            return subprocess.check_output(['git', *args], cwd=E.ROOT, text=True).strip()
        E.require(git('branch', '--show-current') == BRANCH and git('rev-parse', BASE+'^{tree}') == TREE,
                  'Lock validation branch/base continuity')
        E.require(subprocess.call(['git', 'merge-base', '--is-ancestor', BASE, 'HEAD'], cwd=E.ROOT) == 0,
                  'Accepted CPU-local continuation is not an ancestor')
        paths = git('diff', '--name-only', '-z', BASE).split('\0')
        paths += git('ls-files', '--others', '--exclude-standard', '-z').split('\0')
        changed = {p for p in paths if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed = device_current.portable_changes(E.ROOT.parent, base=BASE, tree_id=TREE)
    E.require(changed <= set(value['allowed_paths']),
              'Unreviewed lock validation edit: '+', '.join(sorted(changed-set(value['allowed_paths']))))
    return {'schema': 1, 'status': 'PASS', 'family': family, 'contract': NAME,
            'base_commit': BASE, 'base_tree': TREE, 'work_branch': BRANCH,
            'changed_paths': sorted(changed), 'scope_contract_sha256': E.sha(E.ROOT/FILE),
            'protected': value['immutable_reviewed_anchors']}


def audit_sites(root=E.ROOT):
    if TSC.enabled(): return TSC.audit_sites(root)
    import tlb_current as T
    sites = T.instruction_sites(root)
    E.require(sites == contract(root)['instruction_sites'], 'Lock validation architectural instruction drift')
    return {'sites': len(sites), 'sha256': E.identity(sites)}


def source_guard(root=E.ROOT):
    if TSC.enabled(): return TSC.source_guard(root)
    import device_current
    return device_current.source_guard(root, inventory=Path(FILE).name, base=BASE)
