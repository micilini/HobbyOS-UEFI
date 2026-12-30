"""Explicit task-registry/accounting successor; accepted contracts stay intact."""
import copy
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E

NAME = 'task-registry-accounting'
BASE = '7cdae95286a0a59c8cba7d5077d004d7140383d6'
TREE = '891e3b2e0e9324d0678925c198ba05e3f1b87051'
BRANCH = 'feat/smp-concurrency'
FILE = 'scripts/scheduler-registry-accounting-contract.json'
WORKLOAD = 'scripts/scheduler-registry-accounting-workload-spec.json'
PREDECESSOR = 'scripts/cpu-topology-contract.json'


def enabled():
    selected = os.environ.get('SCHEDULER_REGISTRY_ACCOUNTING_CONTRACT')
    E.require(selected in (None, NAME), 'REGISTRY_ACCOUNTING_UNKNOWN_CONTRACT')
    return selected == NAME


def contract(root=E.ROOT):
    import task_state_current as task_state
    if task_state.enabled(): return task_state.contract(root)
    value = json.loads((root/FILE).read_text())
    E.require((value['name'], value['base_commit'], value['base_tree'], value['work_branch'],
               value['maintainer_acceptance']) == (NAME, BASE, TREE, BRANCH, 6),
              'REGISTRY_ACCOUNTING_CONTINUITY')
    E.require(E.sha(root/PREDECESSOR) == value['predecessor_sha256'],
              'REGISTRY_ACCOUNTING_PREDECESSOR_CONTRACT_CHANGED')
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path) == digest, 'REGISTRY_ACCOUNTING_PROTECTED_SOURCE: '+path)
    for path, row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/path) == row['candidate_sha256'],
                  'REGISTRY_ACCOUNTING_PROMOTED_SOURCE: '+path)
    E.require(E.identity(E.manifest(root)) == value['build_input_sha256'], 'REGISTRY_ACCOUNTING_BUILD_CLOSURE')
    return value


def native_contract(root=E.ROOT):
    import task_state_current as task_state
    if task_state.enabled(): return task_state.native_contract(root)
    successor = contract(root)
    topology = json.loads((root/PREDECESSOR).read_text())
    value = copy.deepcopy(json.loads((root/'scripts/native-tsc-contract.json').read_text()))
    E.require(E.sha(root/'scripts/native-tsc-contract.json') == topology['predecessor_sha256'],
              'REGISTRY_ACCOUNTING_NATIVE_PREDECESSOR_CHANGED')
    for generation in (topology, successor):
        value['allowed_paths'] = sorted(set(value['allowed_paths']) | set(generation['allowed_paths']))
        for path, row in generation['promoted_sources'].items():
            if path in value['promoted_sources']:
                value['promoted_sources'][path]['candidate_sha256'] = row['candidate_sha256']
            elif path in value['immutable_reviewed_anchors']:
                baseline = value['immutable_reviewed_anchors'].pop(path)
                value['promoted_sources'][path] = dict(row, baseline_sha256=baseline)
    value['instruction_sites'] = successor['instruction_sites']
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path) == digest, 'REGISTRY_ACCOUNTING_NATIVE_PROTECTED_SOURCE: '+path)
    for path, row in value['promoted_sources'].items():
        E.require(E.sha(root/path) == row['candidate_sha256'], 'REGISTRY_ACCOUNTING_NATIVE_PROMOTION: '+path)
    import tlb_current as T
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    import task_state_current as task_state
    if task_state.enabled(): return task_state.scope(family)
    value = contract()
    if (E.ROOT/'.git').exists():
        def git(*args): return subprocess.check_output(['git', *args], cwd=E.ROOT, text=True).strip()
        E.require(git('branch','--show-current') == BRANCH and git('rev-parse',BASE+'^{tree}') == TREE,
                  'REGISTRY_ACCOUNTING_GIT_CONTINUITY')
        E.require(subprocess.call(['git','merge-base','--is-ancestor',BASE,'HEAD'], cwd=E.ROOT)==0,
                  'REGISTRY_ACCOUNTING_ACCEPTED_ANCESTOR')
        names = git('diff','--name-only','-z',BASE).split('\0')
        names += git('ls-files','--others','--exclude-standard','-z').split('\0')
        changed = {p for p in names if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed = device_current.portable_changes(E.ROOT.parent, base=BASE, tree_id=TREE)
    E.require(changed <= set(value['allowed_paths']),
              'REGISTRY_ACCOUNTING_UNREVIEWED_PATHS: '+', '.join(sorted(changed-set(value['allowed_paths']))))
    return dict(schema=1, status='PASS', family=family, contract=NAME, base_commit=BASE,
                base_tree=TREE, work_branch=BRANCH, changed_paths=sorted(changed),
                scope_contract_sha256=E.sha(E.ROOT/FILE), protected=value['immutable_reviewed_anchors'])


def source_guard(root=E.ROOT):
    import task_state_current as task_state
    if task_state.enabled(): return task_state.source_guard(root)
    import device_current
    contract(root)
    return device_current.source_guard(root, inventory=Path(FILE).name, base=BASE)
