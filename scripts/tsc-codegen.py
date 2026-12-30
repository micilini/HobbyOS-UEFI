#!/usr/bin/env python3
"""Inspect the native counter sequence and real provider ELF/profile closure."""
import json
from pathlib import Path
import re
import subprocess
import tempfile
import memory_evidence as E
import per_cpu_evidence as V
import tlb_current as T


def source_contract(root=E.ROOT):
    functions=T.functions((root/'kernel/src/core/tsc_clocksource.c').read_text())
    source=(root/'kernel/src/core/tsc_clocksource.c').read_text()
    E.require(not re.search(r'\bcpu_write_msr(?:_safe)?\s*\(|\bwrmsr\b',source),'TSC_UNAUTHORIZED_ADJUSTMENT')
    body=functions['tsc_clocksource_read_local']
    E.require(body.index('counter < cpu->last_counter')<body.index('repeated_counter(')<body.index('tsc_convert(')<
              body.index('ns - cpu->last_reference_ns >= TSC_REFERENCE_NS')<body.index('reference(&cpu->reference[i])'),
              'TSC_LOCAL_GUARD_REFERENCE_ORDER')
    E.require('cpu_read_msr' not in body and 'cpu_get_cpuid' not in body and 'spin_lock' not in body,
              'TSC_FAST_PATH_RECURSIVE_SERVICE')
    E.require('cpu->last_reference_ns = ns;' in body and 'clocksource_epoch() == TSC_NATIVE_EPOCH' in body,
              'TSC_REFERENCE_STATE_DOMAIN')
    clock=T.functions((root/'kernel/src/core/clocksource.c').read_text())['clocksource_select']
    E.require(clock.index('tsc_clocksource_select()')<clock.index('CLOCKSOURCE_KVM'),
              'TSC_PROVIDER_PRIORITY')
    public=T.functions((root/'kernel/src/core/clock.c').read_text())
    caller=next(v for v in public.values() if 'tsc_clocksource_global_floor' in v)
    # The earlier classifier belongs only to the interrupted HPET branch.
    # Native sampling must precede its skew guard and the common classifier;
    # the common publication must follow both guards.
    E.require(caller.index('clocksource_read_local(index,&local)') <
              caller.index('tsc_clocksource_global_floor') <
              caller.index('if (!preclassified && !clock_classify_sample') <
              caller.index('clock_publish_max(&state->last_ns'),
              'TSC_FLOOR_HIDES_LOCAL_VALIDATION')
    return {'tsc_msr_writes':0,'cpuid16_frequency_use':False,
            'common_read':'Ordered advancing local TSC and checked conversion; HPET only for due reference or repeated-counter progress qualification.'}


def inspect_kernel(text,production):
    functions=V.module('per-cpu-codegen').bodies(text)
    required={'tsc_clocksource_read_local','tsc_clocksource_select','tsc_clocksource_prepare_local',
              'tsc_clocksource_boot_poll','tsc_convert','hpet_read_counter_tsc_bracket'}
    E.require(required<=functions.keys(),'TSC_RUNTIME_COMPILED_OUT')
    instructions='\n'.join(functions['tsc_clocksource_read_local'])
    E.require(re.search(r'\brdtsc\b',instructions) and 'tsc_convert' in instructions,
              'TSC_ELF_NATIVE_READER_ABSENT')
    E.require(not re.search(r'\b(?:rdmsr|wrmsr|cpuid)\b',instructions),'TSC_ELF_READER_PRIVILEGED_RECONFIGURATION')
    E.require(not any('__udivti3' in name or '__divti3' in name for name in functions),'TSC_FREESTANDING_DIVISION_HELPER')
    labs={'cmd_clockdiag','tsc_clocksource_diagnostic','tsc_clocksource_fault'}
    if production:E.require(not labs.intersection(functions),'TSC_LABORATORY_IN_PRODUCTION')
    else:E.require(labs<=functions.keys(),'TSC_SELFTEST_LABORATORY_MISSING')
    return {'required_symbols':sorted(required),'production':production,'laboratory_symbols':sorted(labs.intersection(functions))}


def ordered_probe():
    with tempfile.TemporaryDirectory(prefix='tsc-ordered-codegen-') as temporary:
        path=Path(temporary);source=path/'probe.c';obj=path/'probe.o'
        source.write_text('#include "kernel/src/cpu/tsc_ordered.h"\nuint64_t native_counter_probe(void){return tsc_ordered();}\n')
        argv=['gcc','-std=gnu11','-O2','-ffreestanding','-mno-red-zone','-mgeneral-regs-only',
              '-fno-pic','-fno-pie','-I',str(E.ROOT),'-c',str(source),'-o',str(obj)]
        subprocess.run(argv,check=True,capture_output=True)
        text=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(obj)],text=True)
        body=V.module('per-cpu-codegen').bodies(text)['native_counter_probe']
        opcodes=[line.split(':',1)[1].strip().split()[0] for line in body]
        index=opcodes.index('rdtsc')
        E.require(opcodes[index-2:index+2]==['mfence','lfence','rdtsc','lfence'] and
                  not any(op in ('call','cpuid','rdmsr') for op in opcodes),'TSC_ORDERED_COUNTER_SEQUENCE')
        return {'assembly':text,'object_sha256':E.sha(obj),'opcodes':opcodes}


def verify(evidence):
    evidence=Path(evidence);result=json.loads((evidence/'native-clock-codegen.json').read_text())
    E.require(result['source']==source_contract(),'TSC_SOURCE_CODEGEN_DRIFT')
    for role,proof in result['roles'].items():
        candidate=evidence/'candidates'/role;manifest=json.loads((candidate/'candidate.json').read_text())
        E.require(E.sha(candidate/'kernel.elf')==proof['elf_sha256']==manifest['artifacts']['kernel.elf']['sha256'],
                  'TSC_CODEGEN_ELF_IDENTITY')
        path=evidence/proof['disassembly'];E.require(E.sha(path)==proof['disassembly_sha256'],'TSC_CODEGEN_CAPTURE')
        E.require(inspect_kernel(path.read_text(),role=='production')==proof['inspection'],'TSC_CODEGEN_PREDICATE')
        local=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(candidate/'kernel.elf')],text=True)
        E.require(inspect_kernel(local,role=='production')==proof['inspection'],'TSC_LOCAL_DISASSEMBLY')
    return result


def run(evidence):
    evidence=Path(evidence);source=source_contract();probe=ordered_probe();roles={}
    directory=evidence/'native-clock-codegen';directory.mkdir(exist_ok=False)
    for role in ('selftest','production','lock-observed-workloads','native-clock-rate','native-clock-offset'):
        candidate=evidence/'candidates'/role;elf=candidate/'kernel.elf'
        text=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(elf)],text=True)
        path=directory/(role+'.disassembly');path.write_text(text)
        roles[role]={'elf_sha256':E.sha(elf),'disassembly':str(path.relative_to(evidence)),
            'disassembly_sha256':E.sha(path),'inspection':inspect_kernel(text,role=='production')}
    value={'status':'PASS','source':source,'probe':probe,'roles':roles,
           'authority':'Instruction/control-flow mechanism, not a nanosecond benchmark.'}
    E.write(evidence/'native-clock-codegen.json',value);return verify(evidence)
