"""Named successor to the approved concurrency kernel and documentation parent."""
import json
import os
import subprocess
from pathlib import Path
import memory_evidence as E

ROOT = E.ROOT
BASE = 'a0f9a03e99b79e9d18a4f729bb2512bad150f6a0'
TREE = 'efc9c0f0f7cbd2c428a25aaefa8b1a8713a4a8d4'
KERNEL = '6402147fef2d6c6bfc88546138825b6dc1cfb250'
HISTORICAL_BASE = 'bd4f0343e7be3a0f68ad8c207877216b54262dd4'
BRANCH = 'feat/smp-concurrency'
NAME = 'device-mapping-cache'
FILE = 'scripts/device-mapping-cache-contract.json'
LABORATORY_COMMANDS = ('mappingtest cache', 'mappingtest cache-timeout',
                      'mappingtest cache-acquire', 'mappingtest cache-report',
                      'mappingtest reuse')

def enabled():
    import per_cpu_current
    if per_cpu_current.enabled(): return True
    selected = os.environ.get('DEVICE_MAPPING_CACHE_CONTRACT')
    E.require(selected in (None, NAME), 'unknown device mapping cache contract')
    if selected:
        E.require(os.environ.get('HOBBYOS_VALIDATION_CONTRACT') == 'guarded-kernel-stacks',
                  'cache validation requires inherited native memory semantics')
    return selected == NAME

def contract(root=E.ROOT):
    import per_cpu_current
    if per_cpu_current.enabled(): return per_cpu_current.contract(root)
    import tlb_current as T
    value = json.loads((root/FILE).read_text())
    E.require((value['name'],value['base_commit'],value['base_tree'],value['work_branch']) ==
              (NAME,BASE,TREE,BRANCH), 'device cache contract identity')
    E.require(E.sha(root/'scripts/memory-current-requirements.json') == value['requirements_sha256'],
              'native seventeen-family requirements changed')
    inherited = json.loads((root/'scripts/concurrency-baseline-contract.json').read_text())
    E.require(value['trampoline_abi'] == inherited['trampoline_abi'], 'cache transition changed trampoline ABI')
    for name,digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/name) == digest, 'device cache protected source drift: '+name)
    for name,row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/name) == row['candidate_sha256'],
                  'device cache promoted source drift: '+name)
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value

def portable_changes(package):
    import per_cpu_current
    import device_current
    if per_cpu_current.enabled():
        return device_current.portable_changes(package,base=per_cpu_current.BASE,tree_id=per_cpu_current.TREE)
    return device_current.portable_changes(package,base=BASE,tree_id=TREE)

def scope(family):
    import per_cpu_current
    if per_cpu_current.enabled(): return per_cpu_current.scope(family)
    value = contract(ROOT)
    if (ROOT/'.git').exists():
        run = lambda *args: subprocess.check_output(['git',*args],cwd=ROOT,text=True).strip()
        E.require(run('branch','--show-current') == BRANCH and run('rev-parse',BASE+'^{tree}') == TREE and
                  run('rev-parse',BASE+'^') == KERNEL and
                  run('rev-parse','refs/heads/Kernel-Version') == HISTORICAL_BASE,
                  'device cache base/parent/branch continuity')
        E.require(subprocess.call(['git','merge-base','--is-ancestor',BASE,'HEAD'],cwd=ROOT) == 0,
                  'device cache documentation parent is not an ancestor')
        names = run('diff','--name-only','-z',BASE).split('\0')
        names += run('ls-files','--others','--exclude-standard','-z').split('\0')
        changed = {n for n in names if n and Path(n).suffix not in E.GENERATED_SUFFIXES}
    else:
        changed = portable_changes(ROOT.parent)
    E.require(changed <= set(value['allowed_paths']), 'unrelated device cache edit: '+
              ', '.join(sorted(changed-set(value['allowed_paths']))))
    return {'schema':1,'status':'PASS','family':family,'contract':NAME,'base_commit':BASE,
            'base_tree':TREE,'work_branch':BRANCH,'changed_paths':sorted(changed),
            'scope_contract_sha256':E.sha(ROOT/FILE),'protected':value['immutable_reviewed_anchors']}

def audit_sites(root=E.ROOT):
    import per_cpu_current
    if per_cpu_current.enabled(): return per_cpu_current.audit_sites(root)
    import tlb_current as T
    actual = T.instruction_sites(root)
    E.require(actual == contract(root)['instruction_sites'], 'device cache instruction-site drift')
    return {'sites':len(actual),'sha256':E.identity(actual)}

def source_guard(root=E.ROOT):
    import per_cpu_current
    if per_cpu_current.enabled(): return per_cpu_current.source_guard(root)
    import device_current
    return device_current.source_guard(root,inventory=Path(FILE).name,base=BASE)

def reference_source(candidate, root=E.ROOT):
    """Authenticate the old runtime with only the shared observation workload.

    Both permitted locations are inside the review input closure. An arbitrary
    absolute source override is deliberately unavailable to offline consumers.
    """
    import per_cpu_current
    E.require(not per_cpu_current.enabled(), 'per-CPU campaign cannot inherit the mapping reference runtime')
    proof=json.loads((root/'scripts/device-mapping-cache-reference.json').read_text())
    E.require(proof['base_commit']==BASE and proof['base_tree']==TREE and
              E.identity(proof['baseline_inputs'])=='9ee3cd351a2e78a96cc6f88460abcf14a34830b8eace41e12125cd0ef1e33d59',
              'cache reference approved source identity')
    E.require(proof['allowed_changes']==['kernel/src/memory/device_mapping_benchmark.c',
              'kernel/src/memory/mapping_probe.h','kernel/src/shell/commands/cmd_mappingtest.c','makefile'],
              'cache reference observation-only scope')
    for source in (root/'backups/device-mapping-cache-reference/source',root.parent/'reference/source'):
        if not source.is_dir():continue
        actual=E.manifest(source)
        E.require(actual==proof['reference_inputs'] and candidate['build_inputs']==actual,
                  'cache reference source bytes differ')
        before={r['path']:r for r in proof['baseline_inputs']['files']}
        after={r['path']:r for r in actual['files']}
        changes=sorted(n for n in set(before)|set(after) if before.get(n)!=after.get(n))
        E.require(changes==proof['allowed_changes'],'cache reference runtime changed outside observation adapter')
        E.require((source/'kernel/src/memory/device_mapping_benchmark.c').read_bytes()==
                  (root/'kernel/src/memory/device_mapping_benchmark.c').read_bytes(),
                  'before/after acquisition workload differs')
        return source
    raise ValueError('cache reference source is absent from the review closure')
