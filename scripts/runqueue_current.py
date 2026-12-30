"""Explicit CPU-owned queue contract, preserving every predecessor receipt."""
import copy
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E

NAME = 'cpu-owned-runqueues'
BASE = 'e01b948d4288ed9439540a40b7a78c09731146bc'
TREE = '4bbe998c05f6f186790c65b0e3efb295515705a4'
BRANCH = 'feat/smp-concurrency'
FILE = 'scripts/per-cpu-runqueue-contract.json'
WORKLOAD = 'scripts/per-cpu-runqueue-workload-spec.json'
PREDECESSOR = 'scripts/task-state-contract.json'


def enabled():
    selected = os.environ.get('PER_CPU_RUNQUEUE_CONTRACT')
    E.require(selected in (None, NAME), 'RUNQUEUE_UNKNOWN_CONTRACT')
    return selected == NAME


def contract(root=E.ROOT):
    import wake_current as wake
    if wake.enabled(): return wake.contract(root)
    value = json.loads((root / FILE).read_text())
    E.require((value['schema'], value['name'], value['base_commit'],
               value['base_tree'], value['work_branch'], value['maintainer_acceptance']) ==
              (1, NAME, BASE, TREE, BRANCH, 6), 'RUNQUEUE_CONTINUITY')
    E.require(E.sha(root / PREDECESSOR) == value['predecessor_sha256'],
              'RUNQUEUE_PREDECESSOR_CONTRACT_CHANGED')
    E.require(not set(value['promoted_sources']).intersection(value['immutable_reviewed_anchors']),
              'RUNQUEUE_SOURCE_AUTHORITY_OVERLAP')
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.safe(path)
        E.require(E.sha(root / path) == digest, 'RUNQUEUE_PROTECTED_SOURCE: ' + path)
    for path, row in value['promoted_sources'].items():
        E.safe(path)
        E.require(row['purpose'] and row['invariant'] and
                  E.sha(root / path) == row['candidate_sha256'], 'RUNQUEUE_PROMOTED_SOURCE: ' + path)
    E.require(E.identity(E.manifest(root)) == value['build_input_sha256'], 'RUNQUEUE_BUILD_CLOSURE')
    return value


def native_contract(root=E.ROOT):
    import wake_current as wake
    if wake.enabled(): return wake.native_contract(root)
    from task_state_current import merge
    value = copy.deepcopy(json.loads((root / 'scripts/native-tsc-contract.json').read_text()))
    previous = 'scripts/native-tsc-contract.json'
    for name in ('scripts/cpu-topology-contract.json',
                 'scripts/scheduler-registry-accounting-contract.json', PREDECESSOR, FILE):
        generation = contract(root) if name == FILE else json.loads((root / name).read_text())
        E.require(generation['predecessor_sha256'] == E.sha(root / previous),
                  'RUNQUEUE_NATIVE_PREDECESSOR_CHANGED')
        previous = name
        merge(value, generation)
    value['instruction_sites'] = generation['instruction_sites']
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root / path) == digest, 'RUNQUEUE_NATIVE_PROTECTED_SOURCE: ' + path)
    for path, row in value['promoted_sources'].items():
        E.require(E.sha(root / path) == row['candidate_sha256'], 'RUNQUEUE_NATIVE_PROMOTION: ' + path)
    import tlb_current as T
    T.dispatch_semantics((root / 'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    import wake_current as wake
    if wake.enabled(): return wake.scope(family)
    value = contract()
    if (E.ROOT / '.git').exists():
        def git(*args):
            return subprocess.check_output(['git', *args], cwd=E.ROOT, text=True).strip()
        E.require(git('branch', '--show-current') == BRANCH and
                  git('rev-parse', BASE + '^{tree}') == TREE, 'RUNQUEUE_GIT_CONTINUITY')
        E.require(subprocess.call(['git', 'merge-base', '--is-ancestor', BASE, 'HEAD'],
                                  cwd=E.ROOT) == 0, 'RUNQUEUE_ACCEPTED_ANCESTOR')
        names = git('diff', '--name-only', '-z', BASE).split('\0')
        names += git('ls-files', '--others', '--exclude-standard', '-z').split('\0')
        changed = {p for p in names if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed = device_current.portable_changes(E.ROOT.parent, base=BASE, tree_id=TREE)
    E.require(changed <= set(value['allowed_paths']),
              'RUNQUEUE_UNREVIEWED_PATHS: ' + ', '.join(sorted(changed - set(value['allowed_paths']))))
    return dict(schema=1, status='PASS', family=family, contract=NAME, base_commit=BASE,
                base_tree=TREE, work_branch=BRANCH, changed_paths=sorted(changed),
                scope_contract_sha256=E.sha(E.ROOT / FILE), protected=value['immutable_reviewed_anchors'])


def source_guard(root=E.ROOT):
    import wake_current as wake
    if wake.enabled(): return wake.source_guard(root)
    import device_current
    contract(root)
    return device_current.source_guard(root, inventory=Path(FILE).name, base=BASE)
