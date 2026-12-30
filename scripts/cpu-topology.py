#!/usr/bin/env python3
"""Descriptive CPU topology: actual C, finite focal VMs and current regressions."""
import argparse
import json
import os
import re
from pathlib import Path
os.environ.update(CPU_TOPOLOGY_CONTRACT='descriptive-cpu-topology',
    TSC_CLOCKSOURCE_CONTRACT='native-tsc-timekeeping', LOCK_VALIDATOR_CONTRACT='lock-validation',
    PER_CPU_PREEMPTION_CONTRACT='per-cpu-preemption', HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks')
import memory_evidence as E
import per_cpu_evidence as V
import cpu_topology_current as C
import cpu_topology_profiles as P
import cpu_topology_evidence as O


def inherited(): return V.module('tsc-clocksource')
def read(path): return json.loads(Path(path).read_text())


def unprepared_dispatch(path):
    """Authenticate the failed second command separately from prepared roles."""
    result=read(path/'result.json')
    launch=read(path/'launch.json')
    candidate=read(path/'candidate.json')
    identity=E.verify_candidate(candidate,read(path/'build-receipt.json'))
    receipt=read(path/'boot-receipt.json')
    E.require(result['profile']=='q35-kvm-smp8-topology-intel-main' and
              result['error']=='command-2: exit 1' and result['cleanup'] and result['status']=='FAIL' and
              identity==result['candidate_id'] and launch['source_sha256']==candidate['source_sha256'] and
              all(result[k]==launch[k]==receipt[k] for k in ('vm_id','boot_id','launch_id','candidate_id')),
              'TOPOLOGY_UNPREPARED_CAPTURE')
    raw=(path/'qemu-serial.log').read_bytes()
    lines=[];ends=[];offset=0
    for line in raw.splitlines(keepends=True):
        offset+=len(line);lines.append(line.rstrip(b'\r\n').decode('ascii'));ends.append(offset)
    frames=[json.loads(line) for line in (path/'framed.jsonl').read_text().splitlines()]
    E.require([(r['sequence'],r['payload'],r['handler_status'],r['classification']) for r in frames]==[
        (1,'cpu topology',0,'PASS'),(2,'cpulocal check',1,'HANDLER_STATUS_REJECTED')],
        'TOPOLOGY_UNPREPARED_HANDLER')
    foundation=V.module('verify-memory-observation').FOUNDATION
    profile=dict(name=result['profile'],smp='8',vm_id=result['vm_id'],input_profile='framed')
    E.require(not foundation.boot_errors(profile,lines),'TOPOLOGY_UNPREPARED_BOOT')
    for n,frame in enumerate(frames):
        errors=foundation.validate_transaction(frame,lines,ends,profile,result['candidate_elf'],path)
        E.require(errors==(['command collector classification is not PASS'] if n else []),
                  'TOPOLOGY_UNPREPARED_TRANSPORT '+repr(errors))
    serial='\n'.join(lines)
    topology={int(s):(int(a),r) for s,a,r in re.findall(
        r'^\[SMP\]\[CPU\] ONLINE slot=(\d+) apic=(\d+) role=(BSP|AP)$',serial,re.M)}
    roots=re.findall(r'^\[LOW_ROOT\] ACTIVE root=([0-9a-f]+) ',serial,re.M)
    E.require(len(roots)==1 and set(topology)==set(range(8)),'TOPOLOGY_UNPREPARED_SLOTS')
    _,bases=V.boot_binding(serial,topology,int(roots[0],16))
    segment=V.identity_atomic_lines(foundation.transaction_segment(lines,frames[1]))
    samples=V.rows(segment,'SAMPLE')
    E.require(len(samples)==8 and {r['slot'] for r in samples}==set(topology) and
              len({r['generation'] for r in samples})==1 and samples[0]['generation']>0 and
              segment.count('[CPU_LOCAL][CHECK] FAIL')==1,'TOPOLOGY_UNPREPARED_SAMPLES')
    pending=[]
    for r in samples:
        s=r['slot']
        E.require(r['apic']==r['raw_apic']==topology[s][0] and r['raw_slot']==s and
                  r['base']==r['self']==bases[s] and r['active']==1 and r['count']==0 and
                  r['valid']==int(r['first_switch']>0),'TOPOLOGY_UNPREPARED_CAUSE')
        if not r['first_switch']:pending.append(s)
    E.require(0<len(pending)<8,'TOPOLOGY_UNPREPARED_FIRST_SWITCH')
    return dict(status='REJECTED_FIRST_DISPATCH_NOT_PREPARED',valid_boot_credit=0,
                vm_id=result['vm_id'],boot_id=result['boot_id'],candidate_id=identity,
                pending_slots=sorted(pending),serial_sha256=E.sha(path/'qemu-serial.log'),
                framed_sha256=E.sha(path/'framed.jsonl'),result_sha256=E.sha(path/'result.json'))


def dispatch_plan(evidence, declare=False):
    """Preserve the eight original commands and both exports in every role."""
    previous=evidence/'cpu-topology-plan.json'
    rows=read(previous)['roles']
    P.verify_roles(rows)
    if not __import__('global_class_current').enabled():
        return dict(roles=rows,rejected=[])
    prior=evidence/'topology-boots'/rows[0]['name']
    rejected=[unprepared_dispatch(prior)] if prior.exists() else []
    for row in rows:
        if row['cpus']>1:
            row['commands'].insert(1,'cpulocal migration')
            row['name']+='-dispatch'
    value=dict(schema=1,original_plan=E.sha(previous),roles=rows,rejected=rejected,
               runtime_changed=False,automatic_retries=0,ordinary_boot_credit=0)
    target=evidence/'cpu-topology-dispatch-plan.json'
    if declare and not target.exists():
        E.require(all(not (evidence/'topology-boots'/row['name']).exists() for row in rows),
                  'TOPOLOGY_DISPATCH_ALREADY_STARTED')
        E.write(target,value)
    E.require(read(target)==value,'TOPOLOGY_DISPATCH_PLAN')
    return value


def plan(evidence):
    C.scope('topology-plan'); C.source_guard(); __import__('tsc_current').audit_sites()
    value = dict(schema=1, contract=C.NAME, base=C.BASE, tree=C.TREE, branch=C.BRANCH,
        maintainer_approved=5, total=13, build_inputs=E.manifest(),
        build_input_sha256=E.identity(E.manifest()), roles=P.roles(),
        topology_source='Local boot CPUID, no runtime CPUID or scheduler policy consumer.',
        publication='One release generation after acquiring every discovered ONLINE participant.',
        fallback='One independent core per CPU, one explicitly synthetic package, unknown cache relations.',
        production_readback='Copy topology storage and separate MADT records during the existing native-production terminal stop; compiled layout, no resume or extra ordinary boot credit.',
        stop='Finite named roles. Any failed role is preserved and diagnosed; no automatic retry.',
        ordinary_boots=39, ordinary_conditions=13, ordinary_commands=1014, native_families=17,
        comparison='OPTIONAL_NOT_MEASURED', physical='PENDING_PHYSICAL_CAPTURE')
    target=evidence/'cpu-topology-plan.json'
    if target.exists(): E.require(read(target)==value, 'TOPOLOGY_FINITE_PLAN_CHANGED')
    else: E.write(target,value)
    dispatch_plan(evidence,True)
    inherited().plan(evidence)
    return value


def host(evidence):
    V.module('test-topology-source-revisions').run(evidence)
    V.module('test-ordinary-binding-selection').run(evidence)
    V.module('test-runtime-failure-resumption').run(evidence)
    module=V.module('cpu-topology-host'); path=evidence/'topology-host'
    if not path.exists(): module.run(path)
    value=module.verify(path)
    V.module('cpu-topology-fixtures').run(evidence)
    V.module('cpu-topology-readback-fixtures').run(evidence)
    inherited().host(evidence)
    return value


def build(evidence): return inherited().build(evidence)


def verify_role(directory, role):
    envelope=V.module('verify-device-mapping-cache').envelope(directory, role['commands'], role['cpus'],
        accel=role['accel'], topology_profile=role['profile'])
    foundation=V.module('verify-memory-observation').FOUNDATION
    lines=envelope['serial'].splitlines()
    bindings,bases=V.boot_binding(envelope['serial'],envelope['topology'],envelope['root'])
    identity={slot: dict(slot=slot, apic=apic, bsp=int(which=='BSP'))
              for slot,(apic,which) in envelope['topology'].items()}
    proofs=[]; exports=[]
    for transaction in envelope['commands']:
        segment=foundation.transaction_segment(lines,transaction)
        if transaction['payload'] != 'cpu topology':
            if transaction['payload'].startswith(('cpulocal ', 'lockdiag ')):
                V.segment_proof(segment,transaction['payload'],envelope['topology'],bases)
            else:
                E.require(not foundation.evidence_errors(transaction,segment,role['cpus']), 'TOPOLOGY_FOCAL_NATIVE_COMMAND')
            continue
        text='\n'.join(segment)
        legacy=list(V.module('verify-bare-metal').CPU_RE.finditer(text))
        E.require(len(legacy)==1 and legacy[0]['status']=='PASS' and int(legacy[0]['logical_cpus'])==role['cpus'] and
                  legacy[0]['long_mode']=='1' and int(legacy[0]['max_basic'])>=1,'TOPOLOGY_LEGACY_SUMMARY')
        rows=O.records(text)
        ids=[dict(identity[c['slot']],acpi=c['acpi']) for c in sorted(rows['CPU'], key=lambda c:c['slot'])]
        proofs.append(O.verify(text,role['cpus'],ids,(role['sockets'],role['cores'],role['threads'])))
        exports.append(rows)
    E.require(len(proofs)==2 and exports[0]==exports[1], 'TOPOLOGY_IMMUTABLE_EXPORT')
    if role['profile']=='intel-no-leaves':
        E.require(proofs[0]['summary']['source']==0 and proofs[0]['summary']['reason']==2,
                  'TOPOLOGY_ABSENT_LEAF_FALLBACK')
    else:
        E.require(proofs[0]['summary']['source'] in (1,2,3), 'TOPOLOGY_DECLARED_INTEL_ENUMERATION')
    if role['profile']=='intel-leaf-b':
        E.require(proofs[0]['parsers']==[11], 'TOPOLOGY_DECLARED_LEAF_B')
    ready=[line for line in lines if line.startswith('[CPU_TOPOLOGY][READY] ')]
    E.require(len(ready)==1,'TOPOLOGY_BOOT_PUBLICATION_COUNT')
    ready_fields={k:int(v) for k,v in (token.split('=') for token in ready[0].split()[1:])}
    E.require(all(proofs[0]['summary'][k]==v for k,v in ready_fields.items()),'TOPOLOGY_BOOT_PUBLICATION_FIELDS')
    ready_index=lines.index(ready[0])
    E.require(all(lines.index(line)<ready_index for line in lines if line.startswith('[SMP][CPU] ONLINE ')),
              'TOPOLOGY_BEFORE_LAST_ONLINE')
    E.require(any(i>ready_index for i,line in enumerate(lines) if line.startswith('[TSC_SOURCE] ')),
              'TOPOLOGY_CLOCK_SELECTION_ORDER')
    return dict(status='PASS', role=role, identity=envelope['identity'], topology=proofs[0],
                exports=2, raw_queries=sum(p['raw_queries'] for p in proofs), gs_bindings=bindings, ordinary_boot_credit=0)


def focal(evidence, selection, collecting=True):
    declared=dispatch_plan(evidence)
    rows=[]
    for role in declared['roles']:
        if role['profile'] not in selection: continue
        directory=evidence/'topology-boots'/role['name']
        if collecting and not directory.exists():
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(directory),
                  '--candidate',str(evidence/'candidates/selftest'),'--machine','q35',
                  '--accel',role['accel'],'--smp',str(role['cpus']),
                  '--topology-profile',role['profile'],'--serial-backend','file','--settle-serial']
            for command in role['commands']: argv+=['--command',command]
            V.module('memory-observation-gate').run(evidence,'topology-'+role['name'],argv)
        rows.append(verify_role(directory,role))
    ids=[r['identity'] for r in rows]
    E.require(all(len({r[k] for r in ids})==len(ids) for k in ('vm_id','boot_id')), 'TOPOLOGY_FRESH_BOOT_IDENTITIES')
    E.require(all(r[k]!=failed[k] and r['candidate_id']==failed['candidate_id']
                  for failed in declared['rejected'] for r in ids for k in ('vm_id','boot_id')),
              'TOPOLOGY_DISPATCH_PREDECESSOR')
    return dict(status='PASS', boots=len(rows), commands=sum(r['identity']['commands'] for r in rows),
                roles=rows,rejected_predecessors=declared['rejected'])


def enumeration(evidence): return focal(evidence,{'intel-main','intel-up','intel-cores'})
def domains(evidence): return focal(evidence,{'intel-two-packages','intel-six'})
def fallback(evidence): return focal(evidence,{'intel-leaf-b','intel-no-leaves'})


def plan_provenance(evidence):
    value=read(evidence/'cpu-topology-plan.json')
    P.verify_roles(value['roles'])
    E.require(value['build_inputs']==E.manifest() and value['build_input_sha256']==E.identity(E.manifest()) and
              value['base']==C.BASE and value['tree']==C.TREE and value['branch']==C.BRANCH,
              'TOPOLOGY_PLAN_SOURCE')
    history=evidence/'history/tcg-extended-level-plan'
    if not history.exists(): return dict(status='PASS',revisions=0)
    receipt=read(history/'revision.json');previous=read(history/'cpu-topology-plan.json')
    E.require(receipt['previous_plan_sha256']==E.sha(history/'cpu-topology-plan.json') and
              receipt['successor_plan_sha256']==E.sha(evidence/'cpu-topology-plan.json') and
              receipt['runtime_changed'] is False and receipt['new_guest_attempts_budget']==2,
              'TOPOLOGY_PLAN_REVISION_BINDING')
    E.require({k:v for k,v in value.items() if k!='roles'}==
              {k:v for k,v in previous.items() if k!='roles'},'TOPOLOGY_PLAN_REVISION_SCOPE')
    old={row['name']:row for row in previous['roles']};new={row['name']:row for row in value['roles']}
    shared=set(old)&set(new)
    E.require(len(shared)==16 and all(old[name]==new[name] for name in shared) and
              set(old)-shared=={'tcg-intel-leaf-b-1','tcg-intel-no-leaves-1'} and
              set(new)-shared=={'tcg-intel-leaf-b-extended-1','tcg-intel-no-leaves-extended-1'},
              'TOPOLOGY_PLAN_REVISION_POPULATION')
    failed=evidence/'topology-boots/tcg-intel-leaf-b-1'
    result=read(failed/'result.json');launch=read(failed/'launch.json')
    E.require(result['status']=='FAIL' and result['cleanup'] and result['error']=='runtime-ready: exit 1' and
              receipt['failed_result_sha256']==E.sha(failed/'result.json') and
              launch['argv'][launch['argv'].index('-cpu')+1]==old['tcg-intel-leaf-b-1']['launch'][0],
              'TOPOLOGY_REJECTED_PREDECESSOR_LOST')
    return dict(status='PASS',revisions=1,unchanged_roles=16,successor_roles=2,
                rejected_predecessor='tcg-intel-leaf-b-1',new_guest_boots=0)


def regression(evidence):
    prior=inherited()
    for name in ('snapshot','qualification','boot','smp','watchdog','observation','regression'):
        getattr(prior,name)(evidence)
    __import__('timer_live_evidence').run(evidence)
    return dict(status='PASS')


def production(evidence):
    inherited().production(evidence)
    return __import__('cpu_topology_readback').verify(evidence/'native-clock-boots/production')
def fixtures(evidence):
    inherited().fixtures(evidence)
    return V.module('cpu-topology-fixtures').run(evidence)


def report(evidence):
    obligations=[]
    def check(name,fn):
        try: proof=fn(); status='PASS'; reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError) as error:
            proof=None; status='INCOMPLETE'; reason=str(error)
        obligations.append(dict(obligation=name,status=status,reason=reason,proof=proof))
    check('topology-source',lambda:C.scope('topology-report'))
    check('topology-plan',lambda:plan_provenance(evidence))
    check('runtime-failure-resumption',lambda:V.module('test-runtime-failure-resumption').verify(evidence))
    check('ordinary-binding-selection',lambda:V.module('test-ordinary-binding-selection').verify(evidence))
    check('topology-source-revisions',lambda:V.module('test-topology-source-revisions').verify(evidence))
    check('topology-actual-c',lambda:V.module('cpu-topology-host').verify(evidence/'topology-host'))
    check('topology-independent-oracle-controls',lambda:V.module('cpu-topology-fixtures').verify(evidence))
    check('topology-byte-oracle-controls',lambda:V.module('cpu-topology-readback-fixtures').verify(evidence))
    check('topology-focal-boots',lambda:focal(evidence,set(P.GEOMETRIES),False))
    check('topology-production-bytes',lambda:__import__('cpu_topology_readback').verify(evidence/'native-clock-boots/production'))
    prior=inherited().report(evidence)
    complete=all(v['status']=='PASS' for v in obligations) and prior['status']=='READY_FOR_QEMU_REVIEW'
    return dict(schema=1,status='READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
        contract=C.NAME,branch=C.BRANCH,base=C.BASE,build_input_sha256=E.identity(E.manifest()),
        obligations=obligations,inherited=prior,maintainer_approved=5,total=13,
        comparison='OPTIONAL_NOT_MEASURED',physical='PENDING_PHYSICAL_CAPTURE',
        next_implementation_authorized=False,independent_reviewer_approval_claimed=False)


def verify(evidence):
    result=report(evidence)
    E.require(result['status']=='READY_FOR_QEMU_REVIEW','TOPOLOGY_OBLIGATIONS_INCOMPLETE')
    return result


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('plan','host','build','enumeration','domains','fallback',
        'regression','production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',required=True,type=Path)
    parser.add_argument('--scratch-parent',type=Path)
    args=parser.parse_args()
    inherited().inherited().inherited().environment()
    if args.scratch_parent: __import__('validation_resources').configure_scratch(args.scratch_parent)
    evidence=args.evidence.resolve(); evidence.relative_to(E.ROOT/'backups'); evidence.mkdir(parents=True,exist_ok=True)
    if args.mode=='all':
        plan(evidence)
        for name in ('host','build','enumeration','domains','fallback','regression','production','fixtures'):
            error=V.module('concurrency-baseline').attempt(evidence,'cpu-topology-'+name,lambda name=name:globals()[name](evidence))
            if error: break
        value=report(evidence)
    else: value=globals()[args.mode](evidence)
    if args.mode in ('report','verify','all'):
        E.write(evidence/('cpu-topology-'+args.mode+'-'+__import__('validation_resources').stamp()+'.json'),value)
    print(json.dumps(dict(mode=args.mode,status=value.get('status','PASS') if isinstance(value,dict) else 'PASS')))


if __name__=='__main__': main()
