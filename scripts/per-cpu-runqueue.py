#!/usr/bin/env python3
"""CPU-owned queues composed with the existing complete native obligations."""
import argparse
import json
import os
from pathlib import Path

os.environ.update(PER_CPU_RUNQUEUE_CONTRACT='cpu-owned-runqueues',
    TASK_STATE_CONTRACT='task-state-serialization',
    SCHEDULER_REGISTRY_ACCOUNTING_CONTRACT='task-registry-accounting',
    CPU_TOPOLOGY_CONTRACT='descriptive-cpu-topology', TSC_CLOCKSOURCE_CONTRACT='native-tsc-timekeeping',
    LOCK_VALIDATOR_CONTRACT='lock-validation', PER_CPU_PREEMPTION_CONTRACT='per-cpu-preemption',
    HOBBYOS_VALIDATION_CONTRACT='guarded-kernel-stacks')
import memory_evidence as E
import per_cpu_evidence as V
import runqueue_current as C
import runqueue_evidence as O

COMMANDS = ['taskdiag runqueues', 'taskdiag queue-independence', 'clockdiag check',
    'cpulocal migration', 'cpulocal check', 'lockdiag check', 'taskdiag check',
    'taskdiag registry-accounting', 'taskdiag task-state', 'cpu topology',
    'taskdiag runqueues', 'ps']


def inherited(): return V.module('task-state-locks')
def read(path): return json.loads(Path(path).read_text())


def roles():
    return [dict(name=f'{accel}-smp{cpus}-{repeat}', accel=accel, cpus=cpus,
                 repeat=repeat, commands=COMMANDS)
            for accel, cpus in (('kvm', 8), ('tcg', 4)) for repeat in range(1, 4)]


def plan(evidence):
    C.scope('runqueue-plan'); C.source_guard()
    value = dict(schema=1, contract=C.NAME, base=C.BASE, tree=C.TREE, branch=C.BRANCH,
        build_inputs=E.manifest(), build_input_sha256=E.identity(E.manifest()), roles=roles(),
        maintainer_approved=6, total=13,
        blocking_order='object -> identity ordered task states -> slot ordered queues -> class/lifecycle coordination -> registry',
        coordination='Exact global interactive admission and committed assignments; shared wait-list links; lifecycle statistics and laboratory control admission.',
        placement='Creator CPU; wake retains queue owner. Bounded local-first cyclic synchronous pull; no topology preference or affinity.',
        selection=dict(queue_probe_budget='3 * online CPUs + 1', class_passes=2,
            interactive_revalidation_passes=1, irq_pair_attempts=1,
            irq_pair_scope='One try per probe. The second pass may recheck one local class after delivery lost S, or search for a promotion.',
            voluntary_task_attempts=1,
            voluntary_busy='Only BUSY uses the pinned reservation and ordered blocking revalidation transaction.',
            class_precheck='No global preview acquisition; bounded per-queue hints precede mandatory exact S admission at commit.',
            laboratory_observation='Voluntary reason cannot publish a preemption event; IRQ/deferred events retain the coordinated observer and exact identity checks.',
            availability='Atomic per-class hint skips empty queues; positive observations still require Q/T and exact S class admission. Reservation remains pending work.',
            failed_try='No wait ticket, reference leak, IF drift, debt consumption or pending request loss.'),
        handoff=dict(local_queue_locks=1, task_locks=2, remote_queue_locks=0,
            coordination_locks=0, registry_locks=0, external_object_locks=0,
            validation='Exact local slot/APIC, queue instance/generation/lease, task identities/lifecycles/leases, sequence and physical stack.',
            physical_witness='Entry samples physical APIC in an uninterrupted IF-clear departure; the previous handoff sequence is revalidated before commit and typed begin consumes the witness. Arrival independently reads physical APIC before publication.'),
        observation=dict(attempts=4, retry='CHANGED or BUSY only',
            output='Complete publication only; first cause and unchanged output on refusal.',
            observer='Preemption disabled only during the bounded staged observation; IRQ accounting and remote writers continue.',
            idle='Same-task idle no-switch uses local Q/S observation without a task-state writer admission; local debt is consumed once.',
            queue_rows='Individually protected observations, not a simultaneous global census.'),
        independence=dict(workers=2, distinct_live_queues=2, pairs_per_worker=32,
            admission_rounds=8, busy='Release every T/Q before the next rendezvous round; first error preserved.',
            prepare_ns=5000000000, overlap_ns=3000000000, cleanup_ns=5000000000),
        local_wait_witness=dict(subject='Own ID/lifecycle, wait generation and execution identity in a pinned scope.',
            hosted_scenarios=9, hosted_mutants=7, modes=['normal','ubsan','asan'],
            peer='Real remote prepare/abort may advance global counters without admitting the subject.',
            diagnostics='Bounded first failure stage after releasing all test locks.'),
        migration_witness=dict(workers='Two unbound workers per discovered CPU, 128 protected identity samples each.',
            pressure='One existing SELFTEST dispatch constraint occupies the source CPU with IF=1 and no spinlock; the subject must actually resume remotely.',
            budget_ms=10000, deadline='Begins before creation; never restarted.',
            record='MIGRATION_PRESSURE schema 1, required by this candidate and independently reconciled with the subject mask.',
            hosted_positive=42, hosted_mutants=27, unfinished='Quarantine persistent worker storage.'),
        request_contention_witness=dict(participants=2, paired_operations='Only the first concurrent INVALIDATE from each fixture worker.',
            observation='A failed real admission with nonzero spin count and the published owner generation.',
            budget_ns=1000000000, atomic_update_attempts=16,
            owner='IF enabled, no task/queue lock or preemption reference; original deadline and stalled-clock budget remain active.',
            hosted_positive=39, hosted_mutants=36, production='Pair module and API absent; ordinary request code preserved.'),
        reaper_observation=dict(classification='Read-only T/Q for referenced members; no write admission for a non-zombie.',
            candidate='Retain the reference while reacquiring write T/Q/S, then revalidate state and every existing mask/claim condition.',
            hosted='Real peer reaper scans preserve unchanged rows. The historical optimistic control still exhausts on genuine changes; the current cut collector preserves the earlier state while writers progress.',
            guest='The exact 257-fixture TASKMAN lifetime population runs before the broad current matrix.'),
        coherent_cut=dict(workspace='One permanent bounded preimage workspace, with immutable handle/index lookup.',
            marker='At most the central 32 Q instances, acquired by slot only for timestamp/epoch activation; no row copy or T/R acquisition inside the marker.',
            writers='Existing T/Q transaction and paired-selection admission preserve the first preimage before mutation.',
            lifetime='Sequentially consistent epoch admission/recheck and in-flight users prevent reuse under a late writer; no task pointers retained in the workspace.',
            accounting='Fixed intervals projected to one cut timestamp; local accounting tick has no new hook/lock.',
            retries='Four CHANGED/BUSY attempts, first cause retained and output untouched on refusal.',
            hosted='Real threads, current C storage/writers/collector, held-writer barrier, late admission, 32-Q capacity, independent interval sums and compiling causal mutants.'),
        churn_observation=dict(refusal_budget='2 * (normal_target + killed_target) + snapshot_target',
            retry='Only typed EXHAUSTED after four CHANGED/BUSY attempts with no published metadata.',
            progress='Discard the page and use the existing outer timer_sleep(1), outside snapshot protection.',
            boundary='Retain a pending removal across pagination restart and corroborate the saved generation before a fresh pagination.',
            deadline_ms=120000, reset_budget=False, refused_pages_complete=False,
            hosted_positive=30, hosted_mutants=24, record_schema=1),
        ordinary_boots=39, ordinary_conditions=13, ordinary_commands=1014, native_families=17,
        scheduler_positive_roles=11, scheduler_negative_control_roles=43,
        retained_task_state_fatals=7,
        native_provider='Q35/KVM/SMP8 selected qualified TSC; unchanged eleven-command workload population.',
        stop='One execution per role. Preserve a failure and diagnose before any finite declared successor.',
        storage=dict(native_floor_bytes=4*1024**3, working_floor_bytes=128*1024**2,
            failure_reserve_bytes=64*1024**2, retention='Existing exact reconstruction and stopped-run retention only.'),
        comparison='OPTIONAL_NOT_MEASURED', physical='PENDING_PHYSICAL_CAPTURE',
        excluded=['reschedule IPI', 'remote MPSC wake queue', 'periodic balancing', 'affinity', 'topology policy'])
    if __import__('reschedule_current').enabled():
        value['excluded'].remove('reschedule IPI')
        value['placement']='Creator CPU; accepted wake destination under the ordered queue set. Bounded local-first cyclic synchronous pull.'
    if __import__('remote_wake_current').enabled():
        value['excluded'].remove('remote MPSC wake queue')
        value['placement']='Creator CPU, exact resident observation and destination-owned wake insertion. Bounded local-first cyclic synchronous pull.'
    if __import__('global_class_current').enabled():
        value['placement']='Creator queue, distinct interactive arrivals and bounded service of unassigned class demand. Destination-owned wake insertion and ordered synchronous selection.'
    path=evidence/'per-cpu-runqueue-plan.json'
    if path.exists(): E.require(read(path)==value, 'RUNQUEUE_PLAN_CHANGED')
    else: E.write(path,value)
    inherited().plan(evidence)
    return dict(status='PASS', **value)


def host(evidence):
    producer=V.module('per-cpu-runqueue-host').producer()
    directory=evidence/'per-cpu-runqueue-host-current'
    if not directory.exists(): producer.run(directory)
    proof=producer.verify(directory)
    witness=V.module('cpu-local-locks-host').producer()
    local=evidence/'local-lock-witness-host-current'
    if not local.exists(): witness.run(local)
    witness.verify(local)
    for name,folder in (('cpu-local-migration-host','local-migration-host-current'),
                        ('cpu-request-pair-host','request-pair-host-current'),
                        ('tlb-image-export-host','tlb-image-export-host-current'),
                        ('reap-snapshot-host','reap-snapshot-host-current')):
        producer=V.module(name).producer();directory=evidence/folder
        if not directory.exists():producer.run(directory)
        producer.verify(directory)
    controls(evidence)
    inherited().host(evidence)
    return proof


def build(evidence): return inherited().build(evidence)


def focal(evidence, collecting=True, selected=None):
    E.require(read(evidence/'per-cpu-runqueue-plan.json')['roles']==roles(), 'RUNQUEUE_ROLE_PLAN')
    E.require(selected is None or selected in {r['name'] for r in roles()}, 'RUNQUEUE_UNKNOWN_ROLE')
    canonical=evidence/'candidates/selftest'
    candidate_id=E.verify_candidate(read(canonical/'candidate.json'),read(canonical/'build-receipt.json'))
    results=[]; identities=set()
    for role in roles():
        if selected and role['name']!=selected: continue
        directory=evidence/'per-cpu-runqueue-boots'/role['name']
        if collecting and not directory.exists():
            argv=['python3','-B','scripts/memory-qemu.py','--evidence',str(directory),
                '--candidate',str(evidence/'candidates/selftest'),'--machine','q35',
                '--accel',role['accel'],'--smp',str(role['cpus']),
                '--serial-backend','file','--settle-serial']
            for command in role['commands']: argv+=['--command',command]
            V.module('memory-observation-gate').run(evidence,'runqueue-'+role['name'],argv)
        proof=O.positive(directory,role); identity=proof['identity']
        E.require(identity['candidate_id']==candidate_id, 'RUNQUEUE_FOCAL_CANDIDATE')
        key=identity['vm_id'],identity['boot_id']
        E.require(all(key[i] not in {old[i] for old in identities} for i in (0,1)), 'RUNQUEUE_BOOT_REUSE')
        identities.add(key); results.append(dict(role=role,proof=proof))
    return dict(status='PASS', boots=len(results), commands=sum(len(r['role']['commands']) for r in results),
                ordinary_boot_credit=0, results=results)


def controls(evidence):
    value=O.controls(); path=evidence/'per-cpu-runqueue-oracle-controls.json'
    if path.exists(): E.require(read(path)==value, 'RUNQUEUE_ORACLE_CONTROL_DRIFT')
    else: E.write(path,value)
    migration=V.module('test-migration-pressure-records').controls()
    path=evidence/'migration-pressure-record-controls.json'
    if path.exists():E.require(read(path)==migration,'MIGRATION_PRESSURE_CONTROL_DRIFT')
    else:E.write(path,migration)
    request=V.module('test-request-safety-clock-inventory').controls()
    path=evidence/'request-safety-clock-controls.json'
    if path.exists():E.require(read(path)==request,'REQUEST_SAFETY_CLOCK_CONTROL_DRIFT')
    else:E.write(path,request)
    export=V.module('test-image-export-records').controls()
    path=evidence/'image-export-record-controls.json'
    if path.exists():E.require(read(path)==export,'IMAGE_EXPORT_CONTROL_DRIFT')
    else:E.write(path,export)
    observation=V.module('test-reap-snapshot-records').controls()
    path=evidence/'reap-snapshot-record-controls.json'
    if path.exists():E.require(read(path)==observation,'REAP_SNAPSHOT_CONTROL_DRIFT')
    else:E.write(path,observation)
    return value


def regression(evidence):
    inherited().focal(evidence)
    return inherited().regression(evidence)


def production(evidence): return inherited().production(evidence)


def fixtures(evidence):
    value=controls(evidence); inherited().fixtures(evidence)
    return value


def report(evidence):
    obligations=[]
    def check(name, operation):
        try: proof=operation(); status='PASS'; reason=None
        except (ValueError,KeyError,OSError,AssertionError,RuntimeError) as error:
            proof=None; status='INCOMPLETE'; reason=str(error)
        obligations.append(dict(obligation=name,status=status,reason=reason,proof=proof))
    check('runqueue-source',lambda:C.scope('runqueue-report'))
    check('runqueue-plan',lambda:plan(evidence))
    check('runqueue-actual-c',lambda:V.module('per-cpu-runqueue-host').producer().verify(evidence/'per-cpu-runqueue-host-current'))
    check('local-lock-subject-witness',lambda:V.module('cpu-local-locks-host').producer().verify(evidence/'local-lock-witness-host-current'))
    check('local-migration-witness',lambda:V.module('cpu-local-migration-host').producer().verify(evidence/'local-migration-host-current'))
    check('request-admission-witness',lambda:V.module('cpu-request-pair-host').producer().verify(evidence/'request-pair-host-current'))
    check('transactional-image-export',lambda:V.module('tlb-image-export-host').producer().verify(evidence/'tlb-image-export-host-current'))
    check('churn-snapshot-consumer',lambda:V.module('reap-snapshot-host').producer().verify(evidence/'reap-snapshot-host-current'))
    check('runqueue-six-focal-boots',lambda:focal(evidence,False))
    def checked_controls():
        value=O.controls()
        E.require(read(evidence/'per-cpu-runqueue-oracle-controls.json')==value,'RUNQUEUE_ORACLE_CONTROL_REPLAY')
        E.require(read(evidence/'migration-pressure-record-controls.json')==
            V.module('test-migration-pressure-records').controls(),'MIGRATION_PRESSURE_CONTROL_REPLAY')
        E.require(read(evidence/'request-safety-clock-controls.json')==
            V.module('test-request-safety-clock-inventory').controls(),'REQUEST_SAFETY_CLOCK_CONTROL_REPLAY')
        E.require(read(evidence/'image-export-record-controls.json')==
            V.module('test-image-export-records').controls(),'IMAGE_EXPORT_CONTROL_REPLAY')
        E.require(read(evidence/'reap-snapshot-record-controls.json')==
            V.module('test-reap-snapshot-records').controls(),'REAP_SNAPSHOT_CONTROL_REPLAY')
        return value
    check('runqueue-oracle-controls',checked_controls)
    prior=inherited().report(evidence)
    complete=all(row['status']=='PASS' for row in obligations) and prior['status']=='READY_FOR_QEMU_REVIEW'
    return dict(schema=1,status='READY_FOR_QEMU_REVIEW' if complete else 'INCOMPLETE_FUNCTIONAL_VALIDATION',
        contract=C.NAME,branch=C.BRANCH,base=C.BASE,build_input_sha256=E.identity(E.manifest()),
        obligations=obligations,inherited=prior,maintainer_approved=6,total=13,
        whole_scheduler_split_complete=False,next_implementation_authorized=False,
        comparison='OPTIONAL_NOT_MEASURED',physical='PENDING_PHYSICAL_CAPTURE')


def verify(evidence):
    value=report(evidence)
    E.require(value['status']=='READY_FOR_QEMU_REVIEW','RUNQUEUE_OBLIGATIONS_INCOMPLETE')
    return value


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('plan','host','build','focal','regression','production','fixtures','verify','report','all'))
    parser.add_argument('--evidence',type=Path,required=True)
    parser.add_argument('--scratch-parent',type=Path)
    parser.add_argument('--role',choices=[r['name'] for r in roles()])
    args=parser.parse_args(); E.require(not args.role or args.mode=='focal','RUNQUEUE_ROLE_MODE')
    V.module('per-cpu-area').environment()
    if args.scratch_parent: __import__('validation_resources').configure_scratch(args.scratch_parent)
    evidence=args.evidence.resolve(); evidence.relative_to(E.ROOT/'backups'); evidence.mkdir(parents=True,exist_ok=True)
    if args.mode=='all':
        plan(evidence)
        for mode in ('host','build','focal','regression','production','fixtures'):
            error=V.module('concurrency-baseline').attempt(evidence,'runqueue-'+mode,lambda mode=mode:globals()[mode](evidence))
            if error: break
        value=report(evidence)
    elif args.mode=='focal': value=focal(evidence,selected=args.role)
    else: value=globals()[args.mode](evidence)
    if args.mode in ('report','verify','all'):
        E.write(evidence/('per-cpu-runqueue-'+args.mode+'-'+__import__('validation_resources').stamp()+'.json'),value)
    print(json.dumps(dict(mode=args.mode,status=value.get('status','PASS'))))


if __name__=='__main__': main()
