"""Explicit descriptive successor over the accepted native-time contracts."""
import copy
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E

NAME = 'descriptive-cpu-topology'
BASE = '1b7aebab61834ce0d3234ca4a6c99f03975bc7a9'
TREE = 'df2c7d829d1be16ee45a2394f99884e3d09b4b11'
BRANCH = 'feat/smp-concurrency'
FILE = 'scripts/cpu-topology-contract.json'
WORKLOAD = 'scripts/cpu-topology-workload-spec.json'


def enabled():
    selected = os.environ.get('CPU_TOPOLOGY_CONTRACT')
    E.require(selected in (None, NAME), 'TOPOLOGY_UNKNOWN_CONTRACT')
    return selected == NAME


def contract(root=E.ROOT):
    import registry_accounting_current as registry
    if registry.enabled(): return registry.contract(root)
    value = json.loads((root / FILE).read_text())
    E.require((value['name'], value['base_commit'], value['base_tree'], value['work_branch'],
               value['maintainer_acceptance']) == (NAME, BASE, TREE, BRANCH, 5), 'TOPOLOGY_CONTINUITY')
    E.require(E.sha(root / 'scripts/native-tsc-contract.json') == value['predecessor_sha256'],
              'TOPOLOGY_PREDECESSOR_CONTRACT_CHANGED')
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root / path) == digest, 'TOPOLOGY_PROTECTED_SOURCE: ' + path)
    for path, row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/path) == row['candidate_sha256'],
                  'TOPOLOGY_PROMOTED_SOURCE: ' + path)
    E.require(E.identity(E.manifest(root)) == value['build_input_sha256'], 'TOPOLOGY_BUILD_CLOSURE')
    return value


def native_contract(root=E.ROOT):
    """Preserve every historical origin, while binding current runtime consumers.

    This view does not claim the accepted boots executed the successor. Each
    current native collector still requires its complete new candidate binding.
    """
    import registry_accounting_current as registry
    if registry.enabled(): return registry.native_contract(root)
    successor = contract(root)
    previous = json.loads((root/'scripts/native-tsc-contract.json').read_text())
    value = copy.deepcopy(previous)
    # The rolling source-manifest reader also consumes this native view.
    # Its separate linked-input check still rejects any changed runtime byte.
    value['allowed_paths'] = sorted(set(value['allowed_paths']) |
                                    set(successor['allowed_paths']))
    for path, row in successor['promoted_sources'].items():
        if path in value['promoted_sources']:
            value['promoted_sources'][path]['candidate_sha256'] = row['candidate_sha256']
        elif path in value['immutable_reviewed_anchors']:
            baseline = value['immutable_reviewed_anchors'].pop(path)
            value['promoted_sources'][path] = dict(row, baseline_sha256=baseline)
    value['instruction_sites'] = successor['instruction_sites']
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path) == digest, 'TOPOLOGY_NATIVE_PROTECTED_SOURCE: ' + path)
    for path, row in value['promoted_sources'].items():
        E.require(E.sha(root/path) == row['candidate_sha256'], 'TOPOLOGY_NATIVE_PROMOTION: ' + path)
    import tlb_current as T
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    import registry_accounting_current as registry
    if registry.enabled(): return registry.scope(family)
    value = contract()
    if (E.ROOT/'.git').exists():
        def git(*args): return subprocess.check_output(['git', *args], cwd=E.ROOT, text=True).strip()
        E.require(git('branch','--show-current') == BRANCH and git('rev-parse', BASE+'^{tree}') == TREE,
                  'TOPOLOGY_GIT_CONTINUITY')
        E.require(subprocess.call(['git','merge-base','--is-ancestor',BASE,'HEAD'], cwd=E.ROOT) == 0,
                  'TOPOLOGY_ACCEPTED_ANCESTOR')
        names = git('diff','--name-only','-z',BASE).split('\0')
        names += git('ls-files','--others','--exclude-standard','-z').split('\0')
        changed = {p for p in names if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed = device_current.portable_changes(E.ROOT.parent, base=BASE, tree_id=TREE)
    E.require(changed <= set(value['allowed_paths']),
              'TOPOLOGY_UNREVIEWED_PATHS: ' + ', '.join(sorted(changed-set(value['allowed_paths']))))
    return dict(schema=1, status='PASS', family=family, contract=NAME, base_commit=BASE,
                base_tree=TREE, work_branch=BRANCH, changed_paths=sorted(changed),
                scope_contract_sha256=E.sha(E.ROOT/FILE), protected=value['immutable_reviewed_anchors'])


def source_guard(root=E.ROOT):
    import registry_accounting_current as registry
    if registry.enabled(): return registry.source_guard(root)
    import device_current
    contract(root)
    return device_current.source_guard(root, inventory=Path(FILE).name, base=BASE)
