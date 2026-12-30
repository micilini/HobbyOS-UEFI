"""Source-bound native-time successor; frozen predecessor contracts stay intact."""
import json
import os
from pathlib import Path
import subprocess
import memory_evidence as E

BASE='0797bbbf1232528d6265d37a1150e81ede463afe'
TREE='355697faa568724198e109952315fb7004c49c37'
BRANCH='feat/smp-concurrency'
NAME='native-tsc-timekeeping'
FILE='scripts/native-tsc-contract.json'


def enabled():
    value=os.environ.get('TSC_CLOCKSOURCE_CONTRACT')
    E.require(value in (None,NAME),'Unknown native TSC contract')
    return value==NAME


def contract(root=E.ROOT):
    import cpu_topology_current as topology
    if topology.enabled(): return topology.native_contract(root)
    import tlb_current as T
    value=json.loads((root/FILE).read_text())
    E.require((value['name'],value['base_commit'],value['base_tree'],value['work_branch'])==
              (NAME,BASE,TREE,BRANCH),'Native TSC continuity identity')
    E.require(E.sha(root/'scripts/memory-current-requirements.json')==value['requirements_sha256'],
              'Native TSC seventeen-family inventory changed')
    for path,digest in value['immutable_reviewed_anchors'].items():
        E.require(E.sha(root/path)==digest,'Native TSC immutable source drift: '+path)
    for path,row in value['promoted_sources'].items():
        E.require(row['purpose'] and row['invariant'] and E.sha(root/path)==row['candidate_sha256'],
                  'Native TSC promoted source drift: '+path)
    T.dispatch_semantics((root/'kernel/src/core/interrupts.c').read_text())
    T.caller_semantics(root)
    return value


def scope(family):
    import cpu_topology_current as topology
    if topology.enabled(): return topology.scope(family)
    value=contract()
    if (E.ROOT/'.git').exists():
        def git(*args):return subprocess.check_output(['git',*args],cwd=E.ROOT,text=True).strip()
        E.require(git('branch','--show-current')==BRANCH and git('rev-parse',BASE+'^{tree}')==TREE,
                  'Native TSC branch/base continuity')
        E.require(subprocess.call(['git','merge-base','--is-ancestor',BASE,'HEAD'],cwd=E.ROOT)==0,
                  'Native TSC accepted parent is not an ancestor')
        paths=git('diff','--name-only','-z',BASE).split('\0')
        paths+=git('ls-files','--others','--exclude-standard','-z').split('\0')
        changed={p for p in paths if p and Path(p).suffix not in E.GENERATED_SUFFIXES}
    else:
        import device_current
        changed=device_current.portable_changes(E.ROOT.parent,base=BASE,tree_id=TREE)
    E.require(changed<=set(value['allowed_paths']),'Unreviewed native TSC path: '+', '.join(sorted(changed-set(value['allowed_paths']))))
    return {'schema':1,'status':'PASS','family':family,'contract':NAME,'base_commit':BASE,
            'base_tree':TREE,'work_branch':BRANCH,'changed_paths':sorted(changed),
            'scope_contract_sha256':E.sha(E.ROOT/FILE),'protected':value['immutable_reviewed_anchors']}


def audit_sites(root=E.ROOT):
    import tlb_current as T
    sites=T.instruction_sites(root)
    E.require(sites==contract(root)['instruction_sites'],'Native TSC instruction-site drift')
    return {'sites':len(sites),'sha256':E.identity(sites)}


def source_guard(root=E.ROOT):
    import cpu_topology_current as topology
    if topology.enabled(): return topology.source_guard(root)
    import device_current
    return device_current.source_guard(root,inventory=Path(FILE).name,base=BASE)


def workload_spec_path(root=E.ROOT):
    import wake_current as wake
    if wake.enabled(): return root/wake.selected_contract().WORKLOAD
    import runqueue_current as queues
    if queues.enabled(): return root/queues.WORKLOAD
    import task_state_current as task_state
    if task_state.enabled(): return root/task_state.WORKLOAD
    import registry_accounting_current as registry
    if registry.enabled(): return root/registry.WORKLOAD
    import cpu_topology_current as topology
    return root/(topology.WORKLOAD if topology.enabled() else 'scripts/native-tsc-workload-spec.json')


def inherited_source_binding(name,recorded,actual):
    current=contract()
    before=json.loads((E.ROOT/'scripts/lock-validation-contract.json').read_text())
    local=json.loads((E.ROOT/'scripts/per-cpu-preemption-contract.json').read_text())
    def endpoints(value):
        entry=value['promoted_sources'].get(name)
        return ({entry['baseline_sha256'],entry['candidate_sha256']},entry['candidate_sha256']) if entry else (
            {value['immutable_reviewed_anchors'].get(name)},value['immutable_reviewed_anchors'].get(name))
    origins,accepted=endpoints(before)
    local_origins,local_accepted=endpoints(local)
    prior=before['promoted_sources'].get(name)
    if local_accepted and (prior['baseline_sha256'] if prior else accepted)==local_accepted:
        origins|=local_origins
    _,candidate=endpoints(current)
    return accepted is not None and recorded in origins and actual==candidate and (
        current['accepted_parent_sources'].get(name)==accepted)


def native_clock_delta(name,source):
    """Exact addition after the already checked predecessor lock annotations."""
    if name!='kernel/src/core/clock.c':return source
    changes=(
        (b'#include "clocksource.h"\n',b'#include "clocksource.h"\n#include "tsc_clocksource.h"\n'),
        (b'if (fast && (!cpu || provider!=CLOCKSOURCE_KVM ||',
         b'if (fast && (!cpu || (provider!=CLOCKSOURCE_KVM && provider!=CLOCKSOURCE_TSC) ||'),
        (b'.retries=local.retries,.source=CLOCKSOURCE_KVM,.valid=sampled};',
         b'.retries=local.retries,.source=local.source,.valid=sampled && local.source==provider};'),
        (b'tick_sample->source=CLOCKSOURCE_KVM;tick_sample->source_epoch=local.epoch;',
         b'tick_sample->source=local.source;tick_sample->source_epoch=local.epoch;'),
        (b'    clock_stats_max_u64(&state->stats.max_retries, sample.retries);\n',
         b'    clock_stats_max_u64(&state->stats.max_retries, sample.retries);\n\n'
         b'    /* A global floor cannot legitimize a native CPU outside its admitted skew. */\n'
         b'    if (provider==CLOCKSOURCE_TSC && sampled &&\n'
         b'        !tsc_clocksource_global_floor(sample.ns,global_before)) {\n'
         b'        clocksource_invalidate();sampled=false;sample.valid=0;\n'
         b'    }\n'),
        (b'if(valid && clocksource_current()!=CLOCKSOURCE_KVM)*valid=false;',
         b'if(valid && (clocksource_current()!=provider || sample.epoch!=clocksource_epoch()))*valid=false;'),
        (b'if(cpu && !decision.hard_failure) {',
         b'if(cpu && !decision.hard_failure && provider!=CLOCKSOURCE_TSC) {'))
    for before,after in changes:
        E.require(source.count(before)==1,'Native TSC clock delta anchor')
        source=source.replace(before,after,1)
    return source


def source_promotion(name):
    """Authenticate the immediate accepted parent without rewriting old origins."""
    E.require(enabled(), 'NATIVE_SOURCE_BINDING_CONTRACT')
    E.safe(name)
    value=contract()
    row=value['promoted_sources'].get(name)
    E.require(row is not None, 'NATIVE_SOURCE_BINDING_MISSING: '+name)
    original=subprocess.check_output(['git','show',BASE+':'+name],cwd=E.ROOT)
    digest=__import__('hashlib').sha256(original).hexdigest()
    E.require(value['accepted_parent_sources'].get(name)==digest,
              'NATIVE_SOURCE_BINDING_PARENT: '+name)
    prior=json.loads(subprocess.check_output(
        ['git','show',BASE+':scripts/lock-validation-contract.json'],cwd=E.ROOT))
    inherited=prior['promoted_sources'].get(name)
    accepted=(inherited['candidate_sha256'] if inherited else
              prior['immutable_reviewed_anchors'].get(name))
    historical=inherited['baseline_sha256'] if inherited else digest
    E.require(accepted==digest, 'NATIVE_SOURCE_BINDING_PARENT_CONTRACT: '+name)
    E.require(row['baseline_sha256']==historical,
              'NATIVE_SOURCE_BINDING_HISTORY: '+name)
    E.require(E.sha(E.ROOT/name)==row['candidate_sha256'],
              'NATIVE_SOURCE_BINDING_CANDIDATE: '+name)
    return dict(row,baseline_sha256=digest,
                historical_baseline_sha256=row['baseline_sha256'],
                approved_base_commit=BASE)
