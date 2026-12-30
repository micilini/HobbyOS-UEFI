"""Inspect the actual owner accounting and registry paths in each candidate."""
import json
from pathlib import Path
import re
import subprocess
import tempfile
import memory_evidence as E
import per_cpu_evidence as V
import tlb_current as T

ROLES=('selftest','production','lock-observed-workloads')


def source_contract(root=E.ROOT):
    source=T.functions((root/'kernel/src/core/scheduler.c').read_text())
    tick=source['scheduler_preempt_from_irq']
    E.require(tick.index('scheduler_account_local(now_ns)')<tick.index('if (preempt_count())')<
              tick.index('schedule_impl_at('),'REGISTRY_ACCOUNTING_ACTIVE_TICK_ORDER')
    local=source['scheduler_account_local']
    E.require('irq_is_enabled()' in local and 'cpu_local_self_raw()' in local and
              'local->scheduler' in local and 'scheduler_accounting_charge(' in local and
              not any(x in local for x in ('spin_lock','spin_trylock','g_scheduler_lock')),
              'REGISTRY_ACCOUNTING_LOCAL_OWNER')
    E.require('scheduler_accounting_project(' in source['scheduler_runtime_at_locked'],
              'REGISTRY_ACCOUNTING_REMOTE_PROJECTION')
    E.require('scheduler_registry_enter' not in source['scheduler_finish_switch'] and
              'scheduler_accounting_switch' in source['scheduler_finish_switch'],
              'REGISTRY_ACCOUNTING_PHYSICAL_HANDOFF')
    return dict(status='PASS',active_tick_function='scheduler_preempt_from_irq',
                queue_lock_retained=True,registry_lock_crosses_switch=False,
                task_locks='task_state_enter(' in source.get('scheduler_task_enter_mode',source.get('scheduler_task_enter','')),
                per_cpu_runqueues=__import__('runqueue_current').enabled())


def layout(production,root=E.ROOT):
    frozen=__import__('retained_layouts').lookup('registry-production' if production else 'registry-test',root)
    if frozen is not None:return frozen
    with tempfile.TemporaryDirectory(prefix='registry-accounting-layout-') as temporary:
        binary=Path(temporary)/'layout'
        flags=['-DHOBBYOS_LOCK_VALIDATOR=0'] if production else ['-DHOBBYOS_LOCK_VALIDATOR=1','-DHOBBYOS_SELFTEST=1']
        subprocess.run(['gcc','-std=gnu11','-O2','-ffunction-sections','-fdata-sections',*flags,
            'scripts/registry-accounting-layout.c','-Wl,--gc-sections','-o',str(binary)],
            cwd=root,check=True,capture_output=True)
        return json.loads(subprocess.check_output([str(binary)],text=True))


def inspect(text,production):
    functions=V.module('per-cpu-codegen').bodies(text)
    required={'task_registry_get','task_registry_get_id','task_registry_put','task_registry_identity',
              'task_registry_claim','scheduler_account_local','scheduler_accounting_charge',
              'scheduler_accounting_switch','scheduler_accounting_read','scheduler_accounting_project'}
    E.require(required<=functions.keys(),'REGISTRY_ACCOUNTING_ELF_MECHANISM')
    account='\n'.join(functions['scheduler_account_local'])
    E.require('%gs:' in account and '<scheduler_accounting_charge>' in account and
              not re.search(r'<(?:spin_(?:lock|trylock)|g_scheduler_lock)',account),
              'REGISTRY_ACCOUNTING_ELF_LOCAL_LOCK')
    tick='\n'.join(functions['scheduler_preempt_from_irq'])
    E.require(tick.index('<scheduler_account_local>')<tick.index('<preempt_count>') and
              'schedule_impl_at' in tick,'REGISTRY_ACCOUNTING_ELF_ACTIVE_CALLER')
    for name in ('task_registry_get','task_registry_get_id','task_registry_identity'):
        E.require('g_scheduler_lock' not in '\n'.join(functions[name]),'REGISTRY_LOOKUP_ELF_GLOBAL_LOCK')
    labs={'scheduler_registry_test_run','scheduler_registry_test_fault','scheduler_registry_accounting_hold'}
    E.require(not labs.intersection(functions) if production else labs<=functions.keys(),
              'REGISTRY_ACCOUNTING_LABORATORY_ROLE')
    return dict(required_symbols=sorted(required),production=production,
                laboratories=sorted(labs.intersection(functions)),
                authority='Compiled callers and local implementation, supplemented by actual C mutations and guest progress with a remotely held queue lock.')


def run(evidence):
    evidence=Path(evidence);directory=evidence/'registry-accounting-codegen';directory.mkdir(exist_ok=False)
    rows={}
    for role in ROLES:
        candidate=evidence/'candidates'/role
        text=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(candidate/'kernel.elf')],text=True)
        path=directory/(role+'.disassembly');path.write_text(text)
        rows[role]=dict(elf_sha256=E.sha(candidate/'kernel.elf'),file=path.relative_to(evidence).as_posix(),
                       sha256=E.sha(path),inspection=inspect(text,role=='production'),layout=layout(role=='production'))
    E.write(evidence/'registry-accounting-codegen.json',dict(schema=1,source=source_contract(),roles=rows))
    return verify(evidence)


def verify(evidence):
    evidence=Path(evidence);value=json.loads((evidence/'registry-accounting-codegen.json').read_text())
    E.require(value['schema']==1 and value['source']==source_contract() and set(value['roles'])==set(ROLES),
              'REGISTRY_ACCOUNTING_CODEGEN_BINDING')
    for role,row in value['roles'].items():
        elf=evidence/'candidates'/role/'kernel.elf';candidate=json.loads((elf.parent/'candidate.json').read_text())
        E.require(E.sha(elf)==row['elf_sha256']==candidate['artifacts']['kernel.elf']['sha256'],
                  'REGISTRY_ACCOUNTING_CODEGEN_ELF')
        facts=layout(role=='production')
        symbols={p[3]:int(p[1],16) for line in subprocess.check_output(['nm','-S','--defined-only',str(elf)],text=True).splitlines()
                 if len(p:=line.split())==4}
        E.require(facts==row['layout'] and symbols['g_scheduler_cpus']==facts['cpu']['size']*facts['maximum_cpus'] and
                  symbols['g_task_registry_lock']==facts['lock']['size'], 'REGISTRY_ACCOUNTING_COMPILED_LAYOUT')
        E.safe(row['file']);capture=evidence/row['file']
        E.require(E.sha(capture)==row['sha256'] and inspect(capture.read_text(),role=='production')==row['inspection'],
                  'REGISTRY_ACCOUNTING_CODEGEN_CAPTURE')
        local=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(elf)],text=True)
        E.require(inspect(local,role=='production')==row['inspection'],'REGISTRY_ACCOUNTING_LOCAL_DECODE')
    return dict(status='PASS',**value)
