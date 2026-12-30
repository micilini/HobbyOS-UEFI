#!/usr/bin/env python3
"""Check real lock admission/release instructions and production exclusion."""
import json
from pathlib import Path
import re
import struct
import subprocess
import memory_evidence as E
import per_cpu_evidence as V
import tlb_current as T


def source_contract(sources=None):
    names=['kernel/src/core/'+n for n in ('spinlock.c','lock_validator.c','lock_graph.c','preempt.c')]
    names+=['kernel/src/core/scheduler.c','kernel/src/core/idt.c']
    sources=sources or {n:(E.ROOT/n).read_text() for n in names}
    functions={Path(n).stem:T.functions(text) for n,text in sources.items()}
    spin=functions['spinlock'];adapter=functions['lock_validator'];graph=functions['lock_graph']
    lock=spin['spin_lock'];attempt=spin['spin_trylock'];release=spin['spin_release']
    E.require(all(token in lock for token in ('preempt_disable()','lock_validator_begin(','__atomic_fetch_add(')) and
              lock.index('preempt_disable()')<lock.index('lock_validator_begin(')<
              lock.index('__atomic_compare_exchange_n(')<lock.index('__atomic_fetch_add('),'LOCK_ADMISSION_AFTER_TICKET')
    E.require(attempt.index('lock_validator_begin(')<attempt.index('__atomic_compare_exchange_n(') and
              attempt.count('lock_validator_acquired(validation,false,false,')==2,'LOCK_TRY_FAILURE_COVERAGE')
    publication = ['lock_validator_release_prepare(', '__atomic_load_n(&lock->word',
                   'spinlock_depth(state) != 1u', '__atomic_compare_exchange_n(&lock->word',
                   '__atomic_fetch_sub(&lock->word, SPINLOCK_HELD, __ATOMIC_RELEASE)',
                   'lock_validator_release_finish(']
    E.require(all(token in release for token in publication) and
              [release.index(token) for token in publication] == sorted(release.index(t) for t in publication)
              and not re.search(r'\b(?:while|for|goto)\b',release), 'LOCK_RELEASE_PUBLICATION_ORDER')
    publish, take = spin['queue_publish'], spin['queue_take']
    E.require(attempt.count('__atomic_compare_exchange_n(') == 1 and
              'if (expected != 0)' in attempt and 'queue_publish(' not in attempt and
              'queue_reserve(' not in attempt, 'LOCK_TRY_NOT_BOUNDED')
    E.require('queue_head(state) != rank' in take and 'state & ~pending' in take and
              'desired &= ~QUEUE_TAIL_MASK;' in take and 'queue_tail(state) == code' in take and
              '(state & SPINLOCK_OWNED)' in publish and 'queue_advance(state) | SPINLOCK_PENDING' in publish,
              'LOCK_QUEUE_ORDER')
    E.require('__atomic_store_n(&queue_node(previous)->next, code, __ATOMIC_RELEASE)' in publish and
              'while (!__atomic_load_n(&node->promoted, __ATOMIC_ACQUIRE));' in publish and
              take.index('__atomic_load_n(&node->next, __ATOMIC_ACQUIRE)') <
              take.index('__atomic_store_n(&queue_node(next)->promoted, 1, __ATOMIC_RELEASE)') <
              take.index('__atomic_store_n(&node->active, 0, __ATOMIC_RELEASE)'),
              'LOCK_QUEUE_LIFETIME')
    E.require(spin['spin_unlock'].index('spin_release(')<spin['spin_unlock'].index('preempt_enable('),
              'LOCK_ENABLE_BEFORE_RELEASE')
    E.require(adapter['lock_validator_initialize'].index('lock_graph_register_context(')<
              adapter['lock_validator_initialize'].index('spinlock_quiescent(lock)')<
              adapter['lock_validator_initialize'].index('__atomic_store_n(&lock->word, 0'),'LOCK_REINIT_BEFORE_GUARD')
    E.require(adapter['lock_validator_release_prepare'].index('lock_graph_release_prepare(')<
              adapter['lock_validator_release_prepare'].index('lock_validator_stamp()'),
              'LOCK_RELEASE_WAIT_NOT_MEASURED')
    E.require('geometry.counter_width_bits != 64' in adapter['lock_validator_stamp'] and
              'HPET_COUNTER_READ_SPLIT64_STABLE' in adapter['lock_validator_stamp'],
              'LOCK_RECURSIVE_CLOCK_SEAM')
    stamp=adapter['lock_validator_stamp']
    E.require('if (!(state&1u)) return (lock_stamp_t){0};' in stamp and
              stamp.index('if (!(state&1u))')<stamp.index('irq_save()') and
              '__atomic_load_n(&g_timing_state,__ATOMIC_ACQUIRE)!=state' in stamp,
              'LOCK_TIMING_COLLECTION_BOUNDARY')
    E.require('a.collection != b.collection || !a.collection ||' in graph['duration'],
              'LOCK_TIMING_COLLECTION_IDENTITY')
    E.require('spin_lock(' not in sources[names[2]] and 'spin_lock(' not in sources[names[1]],
              'LOCK_RECURSIVE_GRAPH_GATE')
    E.require('g->held[cpu][n-1] = g->held[cpu][n]' in graph['remove_entry'],
              'LOCK_NON_LIFO_REMOVAL')
    handoff=('lock_validator_runqueue_handoff_' if __import__('runqueue_current').enabled() else
             'lock_validator_task_handoff_' if __import__('task_state_current').enabled() else 'lock_validator_handoff_')
    E.require(handoff+'begin(' in sources['kernel/src/core/scheduler.c'] and
              handoff+'finish(' in sources['kernel/src/core/scheduler.c'],
              'LOCK_HANDOFF_NOT_TRACKED')
    return {'status':'PASS','inputs':{n:E.identity(sources[n]) for n in names},
            'admission':'before fast or ordered admission','release':'private gate spans real release before migration',
            'clock':'Explicit generation-bound windows, existing bounded 64-bit HPET/KVM path; unavailable while disabled or on recursive geometry'}


def bounded_paths(lines, name):
    """Walk actual branches, including backward edges to non-loop epilogues."""
    code = {}
    for line in lines:
        address, instruction = line.strip().split(':', 1)
        code[int(address, 16)] = instruction.split('#')[0].strip()
    order = list(code)
    following = dict(zip(order, order[1:]))
    completed = []

    def visit(address, seen, operations):
        E.require(address in code and address not in seen, 'LOCK_ELF_UNBOUNDED_'+name)
        instruction = code[address]
        opcode = instruction.split()[0]
        if opcode in ('lock', 'call') or (opcode == 'jmp' and int(instruction.split()[1], 16) not in code):
            operations = operations + [instruction]
        if opcode.startswith('ret'):
            completed.append(operations)
            return
        if opcode.startswith('j'):
            target = int(instruction.split()[1], 16)
            if target in code:
                visit(target, seen | {address}, operations)
            else:
                E.require(opcode == 'jmp' and '<' in instruction, 'LOCK_ELF_EXIT_'+name)
                completed.append(operations)
            if opcode == 'jmp':
                return
        visit(following[address], seen | {address}, operations)
    visit(order[0], set(), [])
    E.require(completed, 'LOCK_ELF_NO_RETURN_'+name)
    return completed


def instruction_contract(bodies, symbols, enabled):
    def body(name):
        return '\n'.join(bodies[name])
    def rmw(path):
        return [op for op in path if op.startswith('lock ') and '%rip' not in op]
    def cas(op):
        return re.fullmatch(r'lock cmpxchg %(?:e[a-z]{2}|r\d+d),\(%r\w+\)', op)

    E.require(not re.search(r'\b(?:__atomic_|__sync_|queue_probe)\w*', symbols), 'LOCK_ELF_HELPER')
    bank = re.search(r'^([a-f0-9]+) ([a-f0-9]+) b queue_nodes$', symbols, re.M)
    E.require(bank and int(bank[1], 16) % 128 == 0 and int(bank[2], 16) == 32*4*128,
              'LOCK_ELF_NODE_STORAGE')
    fast = body('spin_lock')
    slow = fast + '\n' + '\n'.join(body(n) for n in bodies if n.startswith(
        ('queue_publish', 'queue_take', 'queue_reserve')))
    E.require(fast.index('<preempt_disable>') < fast.index('lock cmpxchg') < fast.index('lock xadd')
              and '$0x8200000,' in fast and '$0x200001,' in fast and
              len(re.findall(r'lock xadd %(?:e[a-z]{2}|r\d+d),\(%r\w+\)', fast)) == 1,
              'LOCK_ELF_ORDERED_ADMISSION')
    E.require('<cpu_local_current_slot>' in slow and slow.count('pause') >= 3 and
              slow.count('lock cmpxchg') >= 5 and '$0x1f0000,' in slow and
              not re.search(r'lock (?:addw|cmpxchg[bw]|xadd[bw])', slow),
              'LOCK_ELF_QUEUE_ACCESS')
    attempt = body('spin_trylock')
    E.require(attempt.count('lock cmpxchg') == 1 and '$0x200001,' in attempt and
              '<cpu_local_current_slot>' not in attempt and 'pause' not in attempt and
              attempt.index('<preempt_disable>') < attempt.index('lock cmpxchg'), 'LOCK_ELF_TRY')
    trials = bounded_paths(bodies['spin_trylock'], 'try')
    E.require(all(not rmw(path) or (len(rmw(path)) == 1 and cas(rmw(path)[0]))
                  for path in trials), 'LOCK_ELF_TRY_BOUND')
    common = 'spin_release' in bodies
    audited = {}
    for name in ('spin_unlock', 'spin_unlock_irqrestore'):
        release = 'spin_release' if common else name
        text = body(release)
        E.require('$0x7e00000,' in text and '$0x200000,' in text and
                  'pause' not in text and 'queue_nodes' not in text, 'LOCK_ELF_DRAIN')
        endings = bounded_paths(bodies[release], name)
        variants = set()
        for path in endings:
            operations = rmw(path)
            kinds = tuple('cas' if cas(op) else 'remove' if re.fullmatch(
                r'lock subl \$0x200001,\(%r\w+\)', op) else '?' for op in operations)
            variants.add(kinds)
            E.require(kinds in (('cas',), ('remove',), ('cas','remove')), 'LOCK_ELF_RELEASE_BOUND')
            if enabled:
                joined = '\n'.join(path)
                E.require(joined.index('<lock_validator_release_prepare>') < joined.index(operations[0])
                          and joined.index(operations[-1]) < joined.index('<lock_validator_release_finish>'),
                          'LOCK_ELF_RELEASE_ORDER')
            E.require(all(op.startswith('lock ') or any('<'+target+'>' in op for target in
                ('lock_validator_release_prepare','lock_validator_release_finish','preempt_enable',
                 'preempt_enable_no_resched','irq_restore','irq_latency_interior_before_unlock',
                 'irq_latency_lock_released')) for op in path), 'LOCK_ELF_RELEASE_CALL')
        E.require(variants == {('cas',),('remove',),('cas','remove')}, 'LOCK_ELF_DRAIN_PATHS')
        for path in bounded_paths(bodies[name], name):
            boundary = '<preempt_enable>' if name == 'spin_unlock' else '<preempt_enable_no_resched>'
            published = '<spin_release>' if common else rmw(path)[-1]
            joined = '\n'.join(path)
            E.require(joined.index(published) < joined.index(boundary), 'LOCK_ELF_UNPIN')
            if name != 'spin_unlock':
                E.require(joined.index(boundary) < joined.index('<irq_restore>'), 'LOCK_ELF_IF')
        audited[name] = len(endings)
    return dict(try_paths=len(trials), release_paths=audited, node_count=128, node_stride=128)



def executable(text, symbols, enabled):
    bodies=V.module('per-cpu-codegen').bodies(text)
    present=bool(re.search(r'\block_validator_begin\b',symbols))
    E.require(present==enabled,'LOCK_EXECUTABLE_PROFILE')
    if enabled:
        lock='\n'.join(bodies['spin_lock'])
        E.require(lock.index('<lock_validator_begin>')<lock.index('lock cmpxchg')<lock.index('lock xadd'),
                  'LOCK_ELF_ADMISSION_AFTER_TICKET')
    else:
        E.require(not re.search(r'\b(?:lock_validator_\w+|lock_graph_\w+|g_lock_graph|g_lock_context|g_class_names|cmd_lockdiag)\b',symbols),
                  'LOCK_PRODUCTION_INSTRUMENTATION')
        E.require(not re.search(r'<(?:lock_validator_|lock_graph_|cmd_lockdiag)',text),
                  'LOCK_PRODUCTION_HOOK')
        E.require(all(n in bodies for n in ('preempt_disable','preempt_enable','cpu_local_bind')),
                  'LOCK_PRODUCTION_LOCAL_MECHANISM_REMOVED')
    return {'enabled':enabled,'production_gs_preemption_preserved':not enabled,
            'paths':instruction_contract(bodies, symbols, enabled)}


def run(directory,candidate,enabled):
    directory=Path(directory);directory.mkdir(parents=True,exist_ok=False)
    elf=Path(candidate)/'kernel.elf';rows=[]
    def command(argv,name):
        r=subprocess.run(argv,cwd=E.ROOT,capture_output=True,text=True,timeout=90)
        path=directory/name;path.write_text(r.stdout+r.stderr)
        rows.append({'argv':argv,'exit':r.returncode,'log':name,'sha256':E.sha(path)})
        E.require(r.returncode==0,'LOCK_CODEGEN_COMMAND: '+name);return r.stdout
    symbols=command(['nm','-S',str(elf)],'symbols.txt')
    text=command(['objdump','-d','--no-show-raw-insn',str(elf)],'kernel.disassembly')
    proof=executable(text,symbols,enabled)
    source=directory/'layout.c'
    source.write_text('#include "spinlock.h"\n#include "../smp/cpu_local.h"\n'
        'const unsigned long long lock_layout[4]={sizeof(spinlock_t),sizeof(cpu_local_t),'
        '__alignof__(cpu_local_t),__builtin_offsetof(spinlock_t,word)};\n')
    obj=directory/'layout.o';raw=directory/'layout.bin'
    command(['gcc','-std=gnu11','-O2','-ffreestanding','-DHOBBYOS_LOCK_VALIDATOR='+str(int(enabled)),
             '-iquote',str(E.ROOT/'kernel/src/core'),'-c',str(source),'-o',str(obj)],'layout-compile.log')
    command(['objcopy','-O','binary','--only-section=.rodata',str(obj),str(raw)],'layout-extract.log')
    layout=list(struct.unpack('<4Q',raw.read_bytes()))
    E.require(layout==[16 if enabled else 4,128,128,0],'LOCK_PRODUCTION_LAYOUT')
    result={'status':'PASS','elf_sha256':E.sha(elf),'profile':proof,'layout':layout,
            'source':source_contract(),'commands':rows,'layout_sha256':E.sha(raw)}
    E.write(directory/'result.json',result);return result


def verify(directory,candidate,enabled):
    directory=Path(directory);elf=Path(candidate)/'kernel.elf'
    r=json.loads((directory/'result.json').read_text())
    E.require(r['elf_sha256']==E.sha(elf) and r['source']==source_contract(),'LOCK_CODEGEN_INPUTS')
    for row in r['commands']:
        E.require(row['exit']==0 and E.sha(directory/row['log'])==row['sha256'],'LOCK_CODEGEN_RECORD')
    text=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(elf)],text=True)
    symbols=subprocess.check_output(['nm','-S',str(elf)],text=True)
    E.require(executable(text,symbols,enabled)==r['profile'],'LOCK_CODEGEN_REPLAY')
    E.require(E.sha(directory/'layout.bin')==r['layout_sha256'] and
              list(struct.unpack('<4Q',(directory/'layout.bin').read_bytes()))==r['layout'],
              'LOCK_LAYOUT_BYTES')
    return r


def controls():
    paths=['kernel/src/core/'+n for n in ('spinlock.c','lock_validator.c','lock_graph.c','preempt.c','scheduler.c','idt.c')]
    sources={p:(E.ROOT/p).read_text() for p in paths};source_contract(sources);cases=[]
    changes=[('late-admission',paths[0],'lock_validator_begin(lock,false,','lock_validator_omitted(lock,false,','LOCK_ADMISSION_AFTER_TICKET'),
        ('release-before-guard',paths[0],'lock_validator_release_prepare(lock)','lock_validator_omitted(lock)','LOCK_RELEASE_PUBLICATION_ORDER'),
        ('recursive-clock',paths[1],'geometry.counter_width_bits != 64','false','LOCK_RECURSIVE_CLOCK_SEAM'),
        ('timing-disabled-clock',paths[1],'if (!(state&1u)) return (lock_stamp_t){0};','if (false) return (lock_stamp_t){0};','LOCK_TIMING_COLLECTION_BOUNDARY'),
        ('timing-mixed-generations',paths[2],'a.collection != b.collection ||','false ||','LOCK_TIMING_COLLECTION_IDENTITY'),
        ('handoff-omitted',paths[4],'lock_validator_handoff_finish(','lock_validator_omitted(','LOCK_HANDOFF_NOT_TRACKED')]
    if __import__('task_state_current').enabled():
        changes[-1]=('handoff-omitted',paths[4],'lock_validator_task_handoff_finish(',
                     'lock_validator_omitted(','LOCK_HANDOFF_NOT_TRACKED')
    if __import__('runqueue_current').enabled():
        changes[-1]=('handoff-omitted',paths[4],'lock_validator_runqueue_handoff_finish(',
                     'lock_validator_omitted(','LOCK_HANDOFF_NOT_TRACKED')
    changes += [
        ('erase-pending', paths[0], 'queue_advance(state) | SPINLOCK_PENDING',
         'queue_advance(state)', 'LOCK_QUEUE_ORDER'),
        ('retry-release', paths[0], '__atomic_fetch_sub(&lock->word, SPINLOCK_HELD, __ATOMIC_RELEASE)',
         'while (1) {}', 'LOCK_RELEASE_PUBLICATION_ORDER'),
        ('try-barge', paths[0], 'if (expected != 0)', 'if (expected & SPINLOCK_OWNED)',
         'LOCK_TRY_NOT_BOUNDED')]
    for name,path,old,new,expected in changes:
        altered=dict(sources);E.require(old in altered[path],'LOCK_STATIC_MUTANT_SITE');altered[path]=altered[path].replace(old,new)
        try:source_contract(altered)
        except ValueError as error:reason=str(error)
        else:raise ValueError('LOCK_STATIC_MUTATION_ACCEPTED: '+name)
        E.require(reason==expected,'LOCK_STATIC_NEGATIVE_REASON: '+name+': '+reason)
        cases.append({'name':name,'reason':reason,'fixture_sha256':E.identity(altered[path])})
    return {'status':'PASS','cases':cases,'authority':'Source controls only; actual C mutations are separate.'}
