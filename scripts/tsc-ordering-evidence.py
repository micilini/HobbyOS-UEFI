"""Replay native counter ordering from the actual retained kernel ELFs."""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import memory_evidence as E
import per_cpu_evidence as V

BASES=('tsc_clocksource_boot_poll','tsc_clocksource_select',
       'tsc_clocksource_read_local','hpet_counter_sample')
ORDER=('mfence','lfence','rdtsc','lfence')


def instruction(line):
    match=re.fullmatch(r'([0-9a-f]+):\s+([^\s]+)(?:\s+.*)?',line.strip())
    E.require(match is not None,'TSC_ORDERING_DISASSEMBLY_SYNTAX')
    return match[1],match[2]


def inspect(text):
    functions=V.module('per-cpu-codegen').bodies(text)
    rows=[]
    for base in BASES:
        names=sorted(name for name in functions if name==base or name.startswith(base+'.'))
        E.require(names,'TSC_ORDERING_FUNCTION_MISSING: '+base)
        sites=[]
        for name in names:
            body=[instruction(line) for line in functions[name]]
            ops=[row[1] for row in body]
            E.require('rdtscp' not in ops,'TSC_ORDERING_UNSUPPORTED_COUNTER')
            for index,opcode in enumerate(ops):
                if opcode!='rdtsc':continue
                E.require(index>=2 and tuple(ops[index-2:index+2])==ORDER,
                          'TSC_ORDERING_FENCES')
                sites.append({'function':name,'address':body[index][0],
                              'ordered_opcodes':list(ORDER)})
        E.require(sites,'TSC_ORDERING_COUNTER_MISSING: '+base)
        rows.extend(sites)
    return {'status':'PASS','sites':rows,'counter_sites':len(rows),
            'authority':'Instruction ordering in retained kernel ELFs; no latency measurement.'}


def controls(text):
    # This concrete replay gap did not alter the kernel: the earlier inspector
    # checked presence of RDTSC, while its ordering assertion used a small
    # separately compiled header probe. Bind the stronger predicate to the ELF.
    baseline=inspect(text)
    symbol='tsc_clocksource_read_local'
    marker=re.search(r'^([0-9a-f]+) <'+symbol+r'>:\n',text,re.M)
    E.require(marker is not None,'TSC_ORDERING_FIXTURE_SYMBOL')
    start=marker.end()
    end=text.find('\n\n',start)
    E.require(end>start,'TSC_ORDERING_FIXTURE_BODY')
    original=text[start:end].splitlines()
    index=next(i for i,line in enumerate(original) if re.search(r'\brdtsc\s*$',line))
    E.require(index>=2,'TSC_ORDERING_FIXTURE_COUNTER')
    cases=[]
    for name,offset,replacement,expected in (
        ('missing-store-fence',-2,'nop','TSC_ORDERING_FENCES'),
        ('missing-leading-load-fence',-1,'nop','TSC_ORDERING_FENCES'),
        ('missing-trailing-fence',1,'nop','TSC_ORDERING_FENCES'),
        ('unsupported-rdtscp',0,'rdtscp','TSC_ORDERING_UNSUPPORTED_COUNTER')):
        body=list(original)
        body[index+offset]=re.sub(r'\b(?:mfence|lfence|rdtsc)\b',replacement,body[index+offset],count=1)
        changed=text[:start]+'\n'.join(body)+text[end:]
        if name=='missing-store-fence':
            V.module('tsc-codegen').inspect_kernel(changed,False)
        try:inspect(changed)
        except ValueError as error:E.require(str(error)==expected,'TSC_ORDERING_NEGATIVE_CAUSE: '+name)
        else:raise ValueError('TSC_ORDERING_FALSE_ACCEPTANCE: '+name)
        cases.append({'name':name,'reason':expected,
                      'mutated_disassembly_sha256':hashlib.sha256(changed.encode()).hexdigest()})
    return {'status':'PASS','positive':baseline,'negatives':cases,
            'predecessor_accepts_missing_store_fence':True,
            'authority':'Mutated actual disassembly; these are decoder controls, not executed kernel mutants.'}


def proof(evidence):
    evidence=Path(evidence)
    previous=json.loads((evidence/'native-clock-codegen.json').read_text())
    required={'selftest','production','lock-observed-workloads','native-clock-rate','native-clock-offset'}
    E.require(set(previous['roles'])==required,'TSC_ORDERING_ROLE_COVERAGE')
    roles={}
    for role,row in sorted(previous['roles'].items()):
        elf=evidence/'candidates'/role/'kernel.elf';capture=evidence/row['disassembly']
        E.require(E.sha(elf)==row['elf_sha256'] and E.sha(capture)==row['disassembly_sha256'],
                  'TSC_ORDERING_CAPTURE_IDENTITY')
        retained=inspect(capture.read_text())
        decoded=subprocess.check_output(['objdump','-d','--no-show-raw-insn',str(elf)],text=True)
        E.require(inspect(decoded)==retained,'TSC_ORDERING_LOCAL_DECODE_DIFFERS')
        roles[role]={'elf_sha256':E.sha(elf),'disassembly_sha256':E.sha(capture),'proof':retained}
    seed=evidence/previous['roles']['selftest']['disassembly']
    return {'status':'PASS','roles':roles,'controls':controls(seed.read_text()),
        'new_vm_boots':0,'new_kernel_builds':0,
        'original_codegen_receipt_sha256':E.sha(evidence/'native-clock-codegen.json'),
        'authority':'ELF ordering proof supplements the preserved original header-probe/codegen receipt.'}


def run(evidence):
    value=proof(evidence);path=Path(evidence)/'native-counter-ordering.json'
    E.require(not path.exists(),'TSC_ORDERING_RECEIPT_EXISTS')
    E.write(path,value);return value


def verify(evidence):
    value=proof(evidence)
    E.require(json.loads((Path(evidence)/'native-counter-ordering.json').read_text())==value,
              'TSC_ORDERING_REPLAY_DIFFERS')
    return value
