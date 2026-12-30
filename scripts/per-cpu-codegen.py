#!/usr/bin/env python3
"""CPU-local instruction and writer proof from actual source and executable."""
import argparse
import json
from pathlib import Path
import re
import hashlib
import struct
import subprocess
import tempfile
import memory_evidence as E
import tlb_current as T


def instruction_text(text):
    """Ignore presentation whitespace only; retain every address/opcode/operand."""
    return re.sub(r',\s*', ',', re.sub(r'\s+', ' ', text).strip())


def irq_table(elf):
    """Only the exact array of stub addresses is data inside this .text range."""
    symbol = elf.symbol('irq_vector_stub_table')
    section = elf.sections[symbol['shndx']]
    start = symbol['value']
    size = 224 * 8
    offset = start - section['addr']
    E.require(section['name'] == '.text' and start % 8 == 0 and
              0 <= offset <= section['size'] - size, 'GS_VECTOR_TABLE_BOUNDS')
    raw = elf.section_data(section)[offset:offset + size]
    entries = struct.unpack('<224Q', raw)
    for index, address in enumerate(entries, 32):
        stub = elf.symbol('irq_vector_' + str(index))
        E.require(stub['shndx'] == symbol['shndx'] and section['addr'] <= address < start and
                  address == stub['value'], 'GS_VECTOR_POINTER_MISMATCH')
    E.require(all(a < b for a, b in zip(entries, entries[1:])), 'GS_VECTOR_ORDER')
    following = min(s['value'] for s in elf.symbols() if s['shndx'] == symbol['shndx']
                    and s['value'] > start)
    E.require(following == start + size, 'GS_VECTOR_END')
    return dict(start=start, end=following, entries=len(entries),
                sha256=hashlib.sha256(raw).hexdigest(), file_offset=section['offset'] + offset)


def vector_layout(path):
    import per_cpu_evidence as V
    return irq_table(V.module('verify-section-layout').ElfFile.from_path(path))


def executable_text(text, table):
    """Retain the full raw capture on disk. Resume at the first code symbol."""
    label = f"{table['start']:x} <irq_vector_stub_table>:\n"
    E.require(text.count(label) == 1, 'GS_VECTOR_TABLE_LABEL')
    before, _, after = text.partition(label)
    boundary = re.search(r'(?m)^([0-9a-f]+) <[^>]+>:$', after)
    E.require(boundary and int(boundary[1], 16) == table['end'], 'GS_VECTOR_TEXT_BOUNDARY')
    data = after[:boundary.start()].strip().splitlines()
    addresses = [int(line.partition(':')[0], 16) for line in data]
    E.require(addresses and addresses[0] == table['start'] and
              all(a < b for a, b in zip(addresses, addresses[1:] + [table['end']])),
              'GS_VECTOR_TEXT_RANGE')
    return before + after[boundary.start():]


def captured_seed(evidence):
    """Separate authenticated textual seed from independent local decoding."""
    evidence=Path(evidence);elf=evidence/'candidates/selftest/kernel.elf'
    local=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(elf)],text=True)
    table=vector_layout(elf)
    inspect_kernel(executable_text(local,table))
    directory=evidence/'local-codegen/selftest'
    result=json.loads((directory/'result.json').read_text())
    seed=directory/'kernel.disassembly'
    rows=[r for r in result['commands'] if r['log']==seed.name]
    E.require(result['elf_sha256']==E.sha(elf) and len(rows)==1 and
              rows[0]['exit']==0 and rows[0]['sha256']==E.sha(seed),'GS_FIXTURE_SEED_IDENTITY')
    original=seed.read_text()
    semantic=lambda text:{name:[instruction_text(line) for line in lines]
                          for name,lines in bodies(text).items()}
    E.require(semantic(original)==semantic(local),'GS_FIXTURE_LOCAL_INSTRUCTIONS_DIFFER')
    code=executable_text(original,table)
    inspect_kernel(code)
    return code


def bodies(disassembly):
    result={}
    symbol=None
    for line in disassembly.splitlines():
        match=re.match(r'^[0-9a-f]+ <([^>]+)>:$',line)
        if match:symbol=match[1];result[symbol]=[]
        elif symbol and re.match(r'^\s*[0-9a-f]+:',line):result[symbol].append(line)
    return result


def source_contract(root=E.ROOT):
    local=T.functions((root/'kernel/src/smp/cpu_local.c').read_text())
    gdt=T.functions((root/'kernel/src/memory/gdt.c').read_text())['gdt_flush']
    E.require(gdt.index('cpu_local_gdt_reload_allowed()')<gdt.index('"lgdt'),
              'GS_RELOAD_GUARD_AFTER_MUTATION')
    bind=local['cpu_local_bind']
    E.require(bind.index('gdtr.offset != expected_gdt')<bind.index('"wrmsr"')<
              bind.index('area->base_readback =')<bind.index('__atomic_store_n(&area->bound'),
              'GS_BIND_ORDER')
    E.require('smp_online_cpu_count() != g_cpu_count' in local['cpu_local_publish_runtime'] and
              '!__atomic_load_n(&area->bound' in local['cpu_local_publish_runtime'],
              'GS_GLOBAL_READINESS')
    cpu=T.functions((root/'kernel/src/cpu/cpu.c').read_text())
    for name in ('cpu_write_msr','cpu_write_msr_safe'):
        E.require(cpu[name].index('cpu_local_msr_write_allowed(msr)')<cpu[name].index('wrmsr'),
                  'GS_GENERIC_MSR_WRITER_UNGUARDED')
    boot=T.functions((root/'kernel/src/core/kernel_init.c').read_text())
    # Check calls in their actual enclosing functions, not source line numbers.
    bsp=next(body for body in boot.values() if 'cpu_local_prepare()' in body)
    E.require(bsp.index('smp_topology_init()')<bsp.index('cpu_local_prepare()')<
              bsp.index('cpu_local_bind('),'GS_BSP_BIND_ORDER')
    ap=T.functions((root/'kernel/src/smp/smp_boot.c').read_text())
    bound=next(body for body in ap.values() if 'cpu_local_bind(' in body)
    E.require(bound.index('cpu_local_bind(')<bound.index('smp_mark_cpu_online('),
              'GS_AP_BIND_PUBLICATION')
    E.require('cpu_local_arch_id' in local['cpu_local_emergency_slot'] and
              'cpu_local_self_raw' not in local['cpu_local_validate_current'],
              'GS_UNTRUSTED_EMERGENCY_DEREFERENCE')
    normal=[];slow=[]
    for p in sorted((root/'kernel').rglob('*')):
        if p.suffix not in ('.c','.h','.S'):continue
        for number,line in enumerate(p.read_text().splitlines(),1):
            if re.search(r'\bsmp_current_cpu_slot_slow\s*\(',line):
                slow.append({'path':p.relative_to(root).as_posix(),'line':number,'text':line.strip()})
            if re.search(r'\bsmp_current_cpu_slot\s*\(',line):normal.append(str(p))
    E.require(not normal and len(slow)==2 and
              {r['path'] for r in slow}=={'kernel/src/smp/smp_topology.c','kernel/src/smp/smp_topology.h'},
              'GS_NORMAL_SLOW_LOOKUP_REMAINS')
    return {'slow_lookup_sites':slow,'normal_slow_lookup_calls':0}


def inspect_accessors(access):
    functions=bodies(access)
    E.require(set(functions)=={'probe_self','probe_slot','probe_apic'},'GS_ACCESSOR_COVERAGE')
    for name,lines in functions.items():
        actual=[line for line in lines if not re.search(r'\bnop|\bxchg\s+%ax,%ax|\bendbr64\b',line)]
        E.require(len(actual)==2 and re.search(r'\bmov\s+%gs:',actual[0]) and
                  re.search(r'\bret\b',actual[1]),'GS_ACCESSOR_NOT_SINGLE_LOCAL_LOAD: '+name)


def inspect_kernel(disassembly):
    functions=bodies(disassembly);writers=[];msrs=[]
    for name,lines in functions.items():
        for line in lines:
            E.require(not re.search(r'\b(?:swapgs|wrgsbase[lq]?|wrfsbase[lq]?|lgs[wlq]?|lkgs|wrmsrns)\b|'
                                   r'\bpop[wlq]?\s+%gs\b',line),'GS_UNAUTHORIZED_OPCODE')
            if re.search(r'\bmov[wlq]?\b[^\n]*,\s*%gs\b(?!:)',line):writers.append({'function':name,'instruction':line.strip()})
            if re.search(r'\bwrmsr\b',line):msrs.append({'function':name,'instruction':line.strip()})
    E.require({r['function'] for r in writers}=={'gdt_flush','trampoline_32','trampoline_64'},
              'GS_UNAUTHORIZED_SELECTOR_WRITER')
    E.require({r['function'] for r in msrs}<={'cpu_write_msr','cpu_write_msr_safe_site',
              'cpu_local_bind','cmd_cpulocal','trampoline_write_pat','trampoline_write_efer',
              'trampoline_64','arch_test_unrelated_gp_site'},
              'GS_UNREVIEWED_MSR_WRITER')
    E.require({'cpu_write_msr','cpu_write_msr_safe_site','cpu_local_bind'}<=
              {r['function'] for r in msrs},'GS_REQUIRED_WRITER_MISSING')
    gd='\n'.join(functions['gdt_flush'])
    E.require(gd.index('<cpu_local_gdt_reload_allowed>')<gd.index('lgdt'),
              'GS_ELF_RELOAD_GUARD_AFTER_MUTATION')
    E.require('cpu_local_bind' in functions and 'preempt_disable' in functions and
              'preempt_enable' in functions,'GS_PRODUCTION_MECHANISM_MISSING')
    return writers,msrs


def vector_controls(path, text):
    import per_cpu_evidence as V
    parser=V.module('verify-section-layout').ElfFile
    original=path.read_bytes()
    table=irq_table(parser(original))
    offset=table['file_offset']
    cases=[]
    def reject(case, test, expected):
        try:
            test()
        except ValueError as error:
            E.require(str(error)==expected,'GS_VECTOR_NEGATIVE_WRONG_REASON '+case)
        else:
            raise ValueError('GS_VECTOR_NEGATIVE_ACCEPTED '+case)
        cases.append(dict(case=case,reason=expected))
    for index in (0,80,223):
        altered=bytearray(original)
        altered[offset+8*index]^=1
        reject('pointer-'+str(index),lambda:irq_table(parser(bytes(altered))),
               'GS_VECTOR_POINTER_MISMATCH')
    end=table['end']
    shifted=text.replace(f'\n{end:x} <',f'\n{end+1:x} <',1)
    reject('shifted-end',lambda:executable_text(shifted,table),'GS_VECTOR_TEXT_BOUNDARY')
    # Modify the first two bytes after the table in a private, never booted
    # copy. They must still be decoded and rejected as an actual writer.
    position=offset+end-table['start']
    with tempfile.TemporaryDirectory(prefix='gs-vector-') as tmp:
        test=Path(tmp)/'kernel.elf'
        test.write_bytes(original[:position]+bytes((15,48))+original[position+2:])
        raw=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(test)],text=True)
        E.require(vector_layout(test)==table,'GS_VECTOR_CONTROL_MOVED')
        reject('writer-at-end',lambda:inspect_kernel(executable_text(raw,table)),
               'GS_UNREVIEWED_MSR_WRITER')
    return cases


def writer_controls(evidence, output=None):
    """Reject alternate writers while preserving the original opcode fixtures."""
    elf=Path(evidence)/'candidates/selftest/kernel.elf'
    original=captured_seed(evidence)
    inspect_kernel(original);cases=[]
    for opcode in ('pop %gs','popq %gs','lkgs %ax','wrmsrns','lgsq (%rax),%rax'):
        altered=original+'\n0000000000000001 <unapproved_writer>:\n   1:\t'+opcode+'\n'
        try:inspect_kernel(altered)
        except ValueError as error:reason=str(error)
        else:raise ValueError('GS_ALTERNATE_WRITER_ACCEPTED: '+opcode)
        E.require(reason=='GS_UNAUTHORIZED_OPCODE','GS_WRITER_NEGATIVE_WRONG_REASON: '+opcode)
        cases.append({'opcode':opcode,'reason':reason,'fixture_sha256':E.identity(altered)})
    result={'status':'PASS','elf_sha256':E.sha(elf),'cases':cases,
            'vector_controls':vector_controls(elf,(Path(evidence)/'local-codegen/selftest/kernel.disassembly').read_text()),
            'authority':'Static decoder mutations seeded from the real ELF; no guest execution or boot credit.'}
    if output is not None:E.write(Path(output),result)
    return result


def verify(output,elf):
    output=Path(output);elf=Path(elf);result=json.loads((output/'result.json').read_text())
    E.require(result['elf_sha256']==E.sha(elf) and result['source']==source_contract() and
        result['trampoline_sha256']==E.sha(E.ROOT/'kernel/src/smp/trampoline.S'),'GS_CODEGEN_SOURCE_IDENTITY')
    for row in result['commands']:
        E.require(row['exit']==0 and E.sha(output/row['log'])==row['sha256'],'GS_CODEGEN_RAW_COMMAND')
    access=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(output/'accessors.o')],text=True)
    inspect_accessors(access)
    text=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(elf)],text=True)
    table=vector_layout(elf)
    E.require(result['irq_vector_data']==table,'GS_VECTOR_RECEIPT')
    writers,msrs=inspect_kernel(executable_text(text,table))
    normalized=lambda rows:[dict(r,instruction=instruction_text(r['instruction'])) for r in rows]
    E.require(normalized(writers)==normalized(result['selector_writers']) and
              normalized(msrs)==normalized(result['msr_writers']),'GS_CODEGEN_WRITER_REPLAY')
    return result


def run(output,elf):
    output=Path(output);output.mkdir(parents=True,exist_ok=False);elf=Path(elf).resolve()
    proof=source_contract()
    source='''#include "cpu_local.h"
cpu_local_t *probe_self(void) { return cpu_local_self_raw(); }
cpu_slot_t probe_slot(void) { return cpu_local_slot_raw(); }
uint32_t probe_apic(void) { return cpu_local_apic_raw(); }
'''
    (output/'accessors.c').write_text(source)
    commands=[]
    def command(argv,name):
        p=subprocess.run(argv,capture_output=True,text=True,timeout=90,cwd=E.ROOT)
        log=output/name;log.write_text(p.stdout+p.stderr)
        commands.append({'argv':list(map(str,argv)),'exit':p.returncode,'log':name,'sha256':E.sha(log)})
        E.require(p.returncode==0,'codegen command failed: '+name);return p.stdout
    obj=output/'accessors.o'
    command(['gcc','-std=gnu11','-O2','-ffreestanding','-mno-red-zone','-mgeneral-regs-only',
        '-I',str(E.ROOT/'kernel/src/smp'),'-c',str(output/'accessors.c'),'-o',str(obj)],'compile.log')
    access=command(['objdump','-d','--no-show-raw-insn',str(obj)],'accessors.disassembly')
    inspect_accessors(access)
    disassembly=command(['objdump','-d','--no-show-raw-insn',str(elf)],'kernel.disassembly')
    table=vector_layout(elf)
    writers,msrs=inspect_kernel(executable_text(disassembly,table))
    # Source fixtures exercise the predicate with actual function bodies. They
    # are static negative evidence, not guest instruction executions.
    result={'schema':1,'status':'PASS','elf_sha256':E.sha(elf),'source':proof,
        'irq_vector_data':table,'selector_writers':writers,'msr_writers':msrs,'commands':commands,
        'boot_writer_scope':'Unchanged trampoline selectors before C entry/binding; WRMSR targets PAT, EFER and APIC_BASE only.',
        'trampoline_sha256':E.sha(E.ROOT/'kernel/src/smp/trampoline.S'),
        'authority':'Generated memory access and restricted writer inventory; no elapsed-time claim'}
    E.write(output/'result.json',result);return result


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--evidence',required=True,type=Path);p.add_argument('--elf',required=True,type=Path)
    a=p.parse_args();r=run(a.evidence,a.elf);print(json.dumps({'status':r['status'],'elf_sha256':r['elf_sha256']}))
