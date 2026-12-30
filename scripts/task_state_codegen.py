"""Compiled task-state ownership, exact layout and production-role checks."""
import json
from pathlib import Path
import re
import subprocess
import tempfile
import memory_evidence as E
import per_cpu_evidence as V
import tlb_current as T

ROLES=('selftest','production','lock-observed-workloads')


def layout(production,root=E.ROOT):
    frozen=__import__('retained_layouts').lookup('task-production' if production else 'task-test',root)
    if frozen is not None:return frozen
    with tempfile.TemporaryDirectory(prefix='task-state-layout-') as temporary:
        binary=Path(temporary)/'layout'
        flags=['-DHOBBYOS_LOCK_VALIDATOR=0'] if production else ['-DHOBBYOS_LOCK_VALIDATOR=1','-DHOBBYOS_SELFTEST=1']
        subprocess.run(['gcc','-std=gnu11','-O2','-ffunction-sections','-fdata-sections',*flags,
            'scripts/task-state-layout.c','-Wl,--gc-sections','-o',str(binary)],
            cwd=root,check=True,capture_output=True)
        return json.loads(subprocess.check_output([str(binary)],text=True))


def source_contract(root=E.ROOT):
    if __import__('runqueue_current').enabled():
        return __import__('runqueue_codegen').source_contract(root)
    scheduler=T.functions((root/'kernel/src/core/scheduler.c').read_text())
    state=T.functions((root/'kernel/src/core/task_state.c').read_text())
    transaction=scheduler['scheduler_task_enter']
    E.require(transaction.index('irq_save()')<transaction.index('task_state_enter(')<
              transaction.index('spin_lock(&g_scheduler_lock)'),'TASK_STATE_TRANSACTION_ORDER')
    leave=scheduler['scheduler_task_leave_reference']
    E.require(leave.index('spin_unlock(&g_scheduler_lock)')<leave.index('task_state_leave(')<
              leave.index('scheduler_reference_put(')<leave.index('irq_restore('),
              'TASK_STATE_REFERENCE_AFTER_UNLOCK')
    selection=scheduler['scheduler_select_pair_locked']
    E.require(selection.index('spin_unlock(&g_scheduler_lock)')<
              selection.index('task_state_pair_enter(')<selection.index('spin_lock(&g_scheduler_lock)') and
              'attempt<SCHED_SELECT_RANKS' in selection and
              'scheduler_selection_matches(' in selection and
              'observed_rank>=cpu->selection.rank' in selection,
              'TASK_STATE_BOUNDED_SELECTION')
    E.require('task_state_pair_try_selected(' in selection and 'return NULL;' in selection,
              'TASK_STATE_NONBLOCKING_SELECTION')
    for name in ('task_state_transfer_begin','task_state_transfer_finish'):
        E.require('pair_members(pair, outgoing, incoming)' in state[name] and
                  'preempt_count() != pair->count + 1u' in state[name], 'TASK_STATE_TRANSFER_SET')
    finish=scheduler['scheduler_finish_switch']
    E.require(finish.index('task_state_transfer_finish(')<finish.index('scheduler_accounting_switch(')<
              finish.index('prev->on_cpu = 0')<finish.index('cpu->current = next')<
              finish.rindex('spin_unlock(&g_scheduler_lock)')<finish.index('if (finish_fatal)'),
              'TASK_STATE_PHYSICAL_COMMIT_ORDER')
    E.require('task_state_pair_leave(&handoff->state_pair)' in finish and
              'scheduler_registry_enter' not in finish,'TASK_STATE_TRANSFER_RELEASE')
    accounting=scheduler['scheduler_account_local']
    E.require(not re.search(r'\b(?:spin_lock|spin_trylock|task_state_enter|task_state_pair_enter)\s*\(',accounting) and
              'scheduler_accounting_charge(' in accounting,'TASK_STATE_ACCOUNTING_INDEPENDENT')
    __import__('stack_current').verify_retirement(scheduler)
    fixture=T.functions((root/'kernel/src/core/scheduler_registry_test.c').read_text())
    E.require(fixture['local_case'].index('create(local_state_contender,')<
              fixture['local_case'].index('__atomic_store_n(&local_fixture.resources_ready,1,__ATOMIC_RELEASE)') and
              fixture['local_probe'].index('local_workers_ready()')<fixture['local_probe'].index('local_probe_prepare()') and
              fixture['local_holder'].index('local_workers_ready()')<fixture['local_holder'].index('local_state_hold()') and
              fixture['local_state_contender'].index('local_workers_ready()')<fixture['local_state_contender'].index('irq_save()'),
              'TASK_STATE_FIXTURE_RESOURCES_BEFORE_CONTENTION')
    contender=fixture['local_state_contender']
    E.require(fixture['local_holder'].index('local_holder_ready()')<
              fixture['local_holder'].index('local_state_hold()') and
              'wait_flag(&local_fixture.contender_ready,local_fixture.deadline_ns)' in fixture['local_holder_ready'] and
              contender.index('preempt_disable()')<contender.index('__atomic_store_n(&local_fixture.contender_ready,1,__ATOMIC_RELEASE)')<
              contender.index('irq_save()')<contender.index('task_state_enter(')<contender.index('preempt_enable()'),
              'TASK_STATE_AWAKE_CONTENDER_BEFORE_MASKED_HOLDER')
    return dict(status='PASS',blocking_order='object -> ordered task states -> global scheduler -> registry',
        selection_acquisitions=3,irq_pair_attempts=1,task_locks_cross_switch=2,
        registry_crosses_switch=False,global_queues=True,local_accounting_has_task_lock=False,
        authority='Static call and commit order; actual C, emitted instructions and guest evidence remain separate.')


def inspect(text,production):
    if __import__('runqueue_current').enabled():
        return __import__('runqueue_codegen').inspect(text,production)
    functions=V.module('per-cpu-codegen').bodies(text)
    required={'task_state_init','task_state_destroy','task_state_enter','task_state_leave',
        'task_state_pair_enter','task_state_pair_try_selected','task_state_pair_leave',
        'task_state_transfer_begin','task_state_transfer_finish','task_registry_claim_reference',
        'scheduler_selection_begin','scheduler_selection_matches','scheduler_selection_promote',
        'scheduler_selection_end','scheduler_account_local'}
    E.require(required<=functions.keys(),'TASK_STATE_ELF_MECHANISM')
    entering='\n'.join(functions['task_state_enter'])
    E.require('<spin_lock>' in entering and '<spin_trylock>' in entering,
              'TASK_STATE_ELF_EXISTING_TICKET_ALGORITHM')
    local='\n'.join(functions['scheduler_account_local'])
    E.require('%gs:' in local and '<scheduler_accounting_charge>' in local and
              not re.search(r'<(?:spin_(?:lock|trylock)|task_state_|g_scheduler_lock)',local),
              'TASK_STATE_ELF_LOCAL_ACCOUNTING')
    labs={'scheduler_registry_test_state_run','scheduler_registry_test_state_fault','scheduler_task_state_test_fault'}
    E.require(not labs.intersection(functions) if production else labs<=functions.keys(),
              'TASK_STATE_ELF_LABORATORY_ROLE')
    return dict(status='PASS',required_symbols=sorted(required),production=production,
                laboratories=sorted(labs.intersection(functions)))


def run(evidence):
    evidence=Path(evidence);directory=evidence/'task-state-codegen';directory.mkdir(exist_ok=False)
    rows={}
    for role in ROLES:
        candidate=evidence/'candidates'/role
        text=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(candidate/'kernel.elf')],text=True)
        path=directory/(role+'.disassembly');path.write_text(text)
        rows[role]=dict(elf_sha256=E.sha(candidate/'kernel.elf'),file=path.relative_to(evidence).as_posix(),
            sha256=E.sha(path),inspection=inspect(text,role=='production'),layout=layout(role=='production'))
    E.write(evidence/'task-state-codegen.json',dict(schema=1,source=source_contract(),roles=rows))
    return verify(evidence)


def verify(evidence):
    evidence=Path(evidence);record=json.loads((evidence/'task-state-codegen.json').read_text())
    E.require(record['schema']==1 and record['source']==source_contract() and
              set(record['roles'])==set(ROLES),'TASK_STATE_CODEGEN_POPULATION')
    for role,row in record['roles'].items():
        candidate=evidence/'candidates'/role
        E.safe(row['file']);path=evidence/row['file']
        E.require(row['file']=='task-state-codegen/'+role+'.disassembly' and
                  row['elf_sha256']==E.sha(candidate/'kernel.elf') and E.sha(path)==row['sha256'] and
                  row['inspection']==inspect(path.read_text(),role=='production') and
                  row['layout']==layout(role=='production'),'TASK_STATE_CODEGEN_CANDIDATE')
    return dict(status='PASS',roles=list(ROLES),source=record['source'],guest_boots=0)
