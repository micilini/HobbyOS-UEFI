"""Named per-CPU successor. Historical scopes and receipts stay immutable."""
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E
import lock_validator_current as LOCKS

BASE='df57f1f5998c8b9870479e465b766cc176a4efa9'
TREE='24014dafe3f393f306d82bb827874f5b8ee4d5f3'
BRANCH='feat/smp-concurrency'
NAME='per-cpu-preemption'
FILE='scripts/per-cpu-preemption-contract.json'
LABORATORY_COMMANDS=('cpulocal','cpulocal check','cpulocal preemption')
# An explicit successor keeps the inherited CPU-local predicates while binding
# all native collectors to the new accepted parent. No old receipt is rewritten.
if LOCKS.enabled():
    BASE, TREE, FILE = LOCKS.BASE, LOCKS.TREE, LOCKS.FILE
    LABORATORY_COMMANDS += ('lockdiag', 'lockdiag check', 'lockdiag stats',
                            'lockdiag timing-on', 'lockdiag timing-off')
if LOCKS.TSC.enabled():
    BASE, TREE, FILE = LOCKS.TSC.BASE, LOCKS.TSC.TREE, LOCKS.TSC.FILE
    LABORATORY_COMMANDS += ('clockdiag','clockdiag check','clockdiag counter-regression',
                            'clockdiag configuration','clockdiag recursive')


def enabled():
    selected=os.environ.get('PER_CPU_PREEMPTION_CONTRACT')
    E.require(selected in (None,NAME),'unknown per-CPU validation contract')
    if selected:
        E.require(os.environ.get('HOBBYOS_VALIDATION_CONTRACT')=='guarded-kernel-stacks',
                  'per-CPU validation requires inherited native memory semantics')
    return selected==NAME


def contract(root=E.ROOT):
    if LOCKS.enabled(): return LOCKS.contract(root)
    import tlb_current as T
    value=json.loads((root/FILE).read_text())
    E.require((value['name'],value['base_commit'],value['base_tree'],value['work_branch'])==
        (NAME,BASE,TREE,BRANCH),'per-CPU continuity identity')
    E.require(E.sha(root/'scripts/memory-current-requirements.json')==value['requirements_sha256'],
              'native seventeen-family coverage changed')
    for path,digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path)==digest,'per-CPU protected source drift: '+path)
    for path,row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/path)==row['candidate_sha256'],
                  'per-CPU reviewed source drift: '+path)
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    if LOCKS.enabled(): return LOCKS.scope(family)
    value=contract();root=E.ROOT
    if (root/'.git').exists():
        def git(*args):return subprocess.check_output(['git',*args],cwd=root,text=True).strip()
        E.require(git('branch','--show-current')==BRANCH and git('rev-parse',BASE+'^{tree}')==TREE,
                  'per-CPU branch/base continuity')
        E.require(subprocess.call(['git','merge-base','--is-ancestor',BASE,'HEAD'],cwd=root)==0,
                  'per-CPU accepted continuation is not an ancestor')
        names=git('diff','--name-only','-z',BASE).split('\0')
        names+=git('ls-files','--others','--exclude-standard','-z').split('\0')
        changed={p for p in names if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed=device_current.portable_changes(root.parent,base=BASE,tree_id=TREE)
    E.require(changed<=set(value['allowed_paths']),
              'unreviewed per-CPU edit: '+', '.join(sorted(changed-set(value['allowed_paths']))))
    return {'schema':1,'status':'PASS','family':family,'contract':NAME,'base_commit':BASE,
        'base_tree':TREE,'work_branch':BRANCH,'changed_paths':sorted(changed),
        'scope_contract_sha256':E.sha(root/FILE),'protected':value['immutable_reviewed_anchors']}


def audit_sites(root=E.ROOT):
    if LOCKS.enabled(): return LOCKS.audit_sites(root)
    import tlb_current as T
    sites=T.instruction_sites(root)
    E.require(sites==contract(root)['instruction_sites'],'per-CPU architectural instruction drift')
    return {'sites':len(sites),'sha256':E.identity(sites)}


def source_guard(root=E.ROOT):
    if LOCKS.enabled(): return LOCKS.source_guard(root)
    import device_current
    return device_current.source_guard(root,inventory=Path(FILE).name,base=BASE)
