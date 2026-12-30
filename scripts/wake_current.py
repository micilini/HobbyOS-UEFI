"""Wake publication successor; historical queue contracts remain immutable."""
import copy
import json
import os
from pathlib import Path
import subprocess
import sys
import memory_evidence as E

NAME = 'scheduler-wake-publication'
BASE = '3685b292c3e84d730023fe30aae44f44ee730781'
TREE = '4d902725552bcd67f7cd06bff755fa96f79c0529'
BRANCH = 'feat/smp-concurrency'
FILE = 'scripts/scheduler-wake-contract.json'
WORKLOAD = 'scripts/scheduler-wake-workload-spec.json'
PREDECESSOR = 'scripts/per-cpu-runqueue-contract.json'


def enabled():
    selected = os.environ.get('SCHEDULER_WAKE_CONTRACT')
    E.require(selected in (None, NAME), 'WAKE_UNKNOWN_CONTRACT')
    return selected == NAME


def selected_contract():
    import reschedule_current
    import load_balance_current
    import timer_bases_current
    import queued_spinlock_current
    import per_cpu_allocator_current
    import rcu_current
    if rcu_current.enabled():
        return rcu_current
    if per_cpu_allocator_current.enabled():
        return per_cpu_allocator_current
    if queued_spinlock_current.enabled():
        return queued_spinlock_current
    if timer_bases_current.enabled():
        return timer_bases_current
    if load_balance_current.enabled():
        return load_balance_current
    import task_lifecycle_current
    if task_lifecycle_current.enabled():
        return task_lifecycle_current
    import idle_pull_current
    if idle_pull_current.enabled():
        return idle_pull_current
    import global_class_current
    if global_class_current.enabled():
        return global_class_current
    import remote_wake_current
    if remote_wake_current.enabled():
        return remote_wake_current
    return reschedule_current if reschedule_current.enabled() else sys.modules[__name__]


def contract(root=E.ROOT):
    current = selected_contract()
    import load_balance_current
    import timer_bases_current
    import queued_spinlock_current
    import per_cpu_allocator_current
    import rcu_current
    acceptance = 11 if current is rcu_current else 10 if current is per_cpu_allocator_current else 9 if current is queued_spinlock_current else 8 if current is timer_bases_current else 7 if current is load_balance_current else 6
    value = json.loads((root/current.FILE).read_text())
    E.require((value['schema'], value['name'], value['base_commit'], value['base_tree'],
               value['work_branch'], value['maintainer_acceptance']) ==
              (1, current.NAME, current.BASE, current.TREE, BRANCH, acceptance), 'WAKE_CONTINUITY')
    E.require(E.sha(root/current.PREDECESSOR) == value['predecessor_sha256'], 'WAKE_PREDECESSOR_CHANGED')
    E.require(not set(value['promoted_sources']) & set(value['immutable_reviewed_anchors']),
              'WAKE_AUTHORITY_OVERLAP')
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.safe(path)
        E.require(E.sha(root/path) == digest, 'WAKE_PROTECTED_SOURCE: '+path)
    for path, row in value['promoted_sources'].items():
        E.safe(path)
        E.require(row['purpose'] and row['invariant'] and E.sha(root/path) == row['candidate_sha256'],
                  'WAKE_PROMOTED_SOURCE: '+path)
    E.require(E.identity(E.manifest(root)) == value['build_input_sha256'], 'WAKE_BUILD_CLOSURE')
    return value


def native_contract(root=E.ROOT):
    from task_state_current import merge
    import rcu_current
    current = selected_contract()
    value = copy.deepcopy(json.loads((root/'scripts/native-tsc-contract.json').read_text()))
    previous = 'scripts/native-tsc-contract.json'
    chain = ['scripts/cpu-topology-contract.json', 'scripts/scheduler-registry-accounting-contract.json',
             'scripts/task-state-contract.json', PREDECESSOR, FILE]
    if current.FILE != FILE:
        import reschedule_current
        chain.append(reschedule_current.FILE)
        if current.FILE != reschedule_current.FILE:
            import remote_wake_current
            chain.append(remote_wake_current.FILE)
            if current.FILE != remote_wake_current.FILE:
                import global_class_current
                chain.append(global_class_current.FILE)
                if current.FILE != global_class_current.FILE:
                    import idle_pull_current
                    chain.append(idle_pull_current.FILE)
                    if current.FILE != idle_pull_current.FILE:
                        import task_lifecycle_current
                        chain.append(task_lifecycle_current.FILE)
                        if current.FILE != task_lifecycle_current.FILE:
                            import load_balance_current
                            chain.append(load_balance_current.FILE)
                            if current.FILE != load_balance_current.FILE:
                                import timer_bases_current
                                chain.append(timer_bases_current.FILE)
                                if current.FILE != timer_bases_current.FILE:
                                    import queued_spinlock_current
                                    if current.FILE != queued_spinlock_current.FILE:
                                        chain.append(queued_spinlock_current.FILE)
                                    import rcu_current
                                    if current is rcu_current:
                                        chain.append(rcu_current.PREDECESSOR)
                                    chain.append(current.FILE)
    for name in chain:
        generation = contract(root) if name == current.FILE else json.loads((root/name).read_text())
        E.require(generation['predecessor_sha256'] == E.sha(root/previous), 'WAKE_NATIVE_PREDECESSOR')
        previous = name
        if name == current.FILE and current is rcu_current:
            accepted=json.loads((root/rcu_current.PREDECESSOR).read_text())
            for path,(old,new) in rcu_current.UNITS.items():
                observed=accepted['promoted_sources'].get(path,{}).get('candidate_sha256')
                E.require(observed==old and generation['immutable_reviewed_anchors'][path]==new
                          and E.sha(root/path)==new, 'WAKE_RCU_UNITS_CONTINUITY: '+path)
                if path in value['promoted_sources']:
                    E.require(value['promoted_sources'][path]['candidate_sha256']==old,
                              'WAKE_RCU_UNITS_HISTORY')
                    value['promoted_sources'][path]['candidate_sha256']=new
        merge(value, generation)
    value['instruction_sites'] = generation['instruction_sites']
    for path, digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path) == digest, 'WAKE_NATIVE_PROTECTED: '+path)
    for path, row in value['promoted_sources'].items():
        E.require(E.sha(root/path) == row['candidate_sha256'], 'WAKE_NATIVE_PROMOTED: '+path)
    import tlb_current as T
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    current = selected_contract()
    value = contract()
    if (E.ROOT/'.git').exists():
        def git(*args):
            return subprocess.check_output(['git', *args], cwd=E.ROOT, text=True).strip()
        E.require(git('branch', '--show-current') == BRANCH and
                  git('rev-parse', current.BASE+'^{tree}') == current.TREE, 'WAKE_GIT_CONTINUITY')
        E.require(subprocess.call(['git', 'merge-base', '--is-ancestor', current.BASE, 'HEAD'], cwd=E.ROOT) == 0,
                  'WAKE_ACCEPTED_ANCESTOR')
        names = git('diff', '--name-only', '-z', current.BASE).split('\0')
        names += git('ls-files', '--others', '--exclude-standard', '-z').split('\0')
        changed = {p for p in names if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed = device_current.portable_changes(E.ROOT.parent, base=current.BASE, tree_id=current.TREE)
    E.require(changed <= set(value['allowed_paths']),
              'WAKE_UNREVIEWED_PATHS: '+', '.join(sorted(changed-set(value['allowed_paths']))))
    return dict(schema=1, status='PASS', family=family, contract=current.NAME, base_commit=current.BASE,
                base_tree=current.TREE, work_branch=BRANCH, changed_paths=sorted(changed),
                scope_contract_sha256=E.sha(E.ROOT/current.FILE), protected=value['immutable_reviewed_anchors'])


def source_guard(root=E.ROOT):
    import device_current
    current = selected_contract()
    contract(root)
    return device_current.source_guard(root, inventory=Path(current.FILE).name, base=current.BASE)
