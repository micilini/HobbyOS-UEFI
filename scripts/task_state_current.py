"""Explicit task-state successor; earlier contracts and records stay intact."""
import copy
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E

NAME='task-state-serialization'
BASE='7ebce606b8ead199d33c5b46e7090a9b2a613dc2'
TREE='2d6d722d02500d89a6821b161ea387b17add9be9'
BRANCH='feat/smp-concurrency'
FILE='scripts/task-state-contract.json'
WORKLOAD='scripts/task-state-workload-spec.json'
PREDECESSOR='scripts/scheduler-registry-accounting-contract.json'


def enabled():
    selected=os.environ.get('TASK_STATE_CONTRACT')
    E.require(selected in (None,NAME),'TASK_STATE_UNKNOWN_CONTRACT')
    return selected==NAME


def contract(root=E.ROOT):
    import runqueue_current as queues
    if queues.enabled(): return queues.contract(root)
    value=json.loads((root/FILE).read_text())
    E.require((value['name'],value['base_commit'],value['base_tree'],value['work_branch'],
               value['maintainer_acceptance'])==(NAME,BASE,TREE,BRANCH,6),
              'TASK_STATE_CONTINUITY')
    E.require(E.sha(root/PREDECESSOR)==value['predecessor_sha256'],
              'TASK_STATE_PREDECESSOR_CONTRACT_CHANGED')
    for path,digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path)==digest,'TASK_STATE_PROTECTED_SOURCE: '+path)
    for path,row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/path)==row['candidate_sha256'],
                  'TASK_STATE_PROMOTED_SOURCE: '+path)
    E.require(E.identity(E.manifest(root))==value['build_input_sha256'],'TASK_STATE_BUILD_CLOSURE')
    return value


def native_contract(root=E.ROOT):
    import runqueue_current as queues
    if queues.enabled(): return queues.native_contract(root)
    successor=contract(root)
    value=copy.deepcopy(json.loads((root/'scripts/native-tsc-contract.json').read_text()))
    previous='scripts/native-tsc-contract.json'
    for name in ('scripts/cpu-topology-contract.json',PREDECESSOR):
        generation=json.loads((root/name).read_text())
        E.require(generation['predecessor_sha256']==E.sha(root/previous),
                  'TASK_STATE_NATIVE_PREDECESSOR_CHANGED')
        previous=name
        merge(value,generation)
    merge(value,successor)
    value['instruction_sites']=successor['instruction_sites']
    for path,digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path)==digest,'TASK_STATE_NATIVE_PROTECTED_SOURCE: '+path)
    for path,row in value['promoted_sources'].items():
        E.require(E.sha(root/path)==row['candidate_sha256'],'TASK_STATE_NATIVE_PROMOTION: '+path)
    import tlb_current as T
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def merge(value,generation):
    value['allowed_paths']=sorted(set(value['allowed_paths'])|set(generation['allowed_paths']))
    for path,row in generation['promoted_sources'].items():
        if path in value['promoted_sources']:
            value['promoted_sources'][path]['candidate_sha256']=row['candidate_sha256']
        elif path in value['immutable_reviewed_anchors']:
            baseline=value['immutable_reviewed_anchors'].pop(path)
            value['promoted_sources'][path]=dict(row,baseline_sha256=baseline)


def scope(family):
    import runqueue_current as queues
    if queues.enabled(): return queues.scope(family)
    value=contract()
    if (E.ROOT/'.git').exists():
        def git(*args):return subprocess.check_output(['git',*args],cwd=E.ROOT,text=True).strip()
        E.require(git('branch','--show-current')==BRANCH and git('rev-parse',BASE+'^{tree}')==TREE,
                  'TASK_STATE_GIT_CONTINUITY')
        E.require(subprocess.call(['git','merge-base','--is-ancestor',BASE,'HEAD'],cwd=E.ROOT)==0,
                  'TASK_STATE_ACCEPTED_ANCESTOR')
        names=git('diff','--name-only','-z',BASE).split('\0')
        names+=git('ls-files','--others','--exclude-standard','-z').split('\0')
        changed={p for p in names if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed=device_current.portable_changes(E.ROOT.parent,base=BASE,tree_id=TREE)
    E.require(changed<=set(value['allowed_paths']),
              'TASK_STATE_UNREVIEWED_PATHS: '+', '.join(sorted(changed-set(value['allowed_paths']))))
    return dict(schema=1,status='PASS',family=family,contract=NAME,base_commit=BASE,
                base_tree=TREE,work_branch=BRANCH,changed_paths=sorted(changed),
                scope_contract_sha256=E.sha(E.ROOT/FILE),protected=value['immutable_reviewed_anchors'])


def source_guard(root=E.ROOT):
    import runqueue_current as queues
    if queues.enabled(): return queues.source_guard(root)
    import device_current
    contract(root)
    return device_current.source_guard(root,inventory=Path(FILE).name,base=BASE)
