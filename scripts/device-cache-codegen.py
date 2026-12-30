#!/usr/bin/env python3
"""Inspect emitted range instructions and fence paths in real ELF functions."""
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import memory_evidence as E

ROLES=('debug','selftest','production','framebuffer-reference','latency')
FLAGS=['gcc','-O2','-ffreestanding','-mno-red-zone','-mgeneral-regs-only',
       '-fno-pic','-fno-pie','-no-pie','-fno-omit-frame-pointer',
       '-ffunction-sections','-fdata-sections','-nostdlib',
       '-Wl,--gc-sections,-e,cpu_cache_execute','-DHOBBYOS_DEBUG_ASSERT=0']
MUTATIONS=(
    ('native-clflush-omitted','"clflush (%0)"','"nop"','native cache line instruction inventory'),
    ('native-clflushopt-omitted','"clflushopt (%0)"','"nop"','native cache line instruction inventory'),
    ('native-leading-fence-omitted','"mfence" ::: "memory"','"nop" ::: "memory"','native cache fence inventory'),
    ('native-completion-fence-omitted','"sfence; mfence"','"nop; mfence"','native cache fence inventory'),
    ('native-completion-fences-reversed','"sfence; mfence"','"mfence; sfence"','native cache completion fence order'),
)

def inspect(disassembly):
    start=re.search(r'^([0-9a-f]+) <cpu_cache_execute>:\n',disassembly,re.M)
    E.require(start is not None,'native cache primitive symbol absent')
    text=disassembly[start.end():]
    boundary=re.search(r'^(?:[0-9a-f]+ <[^>]+>:|Disassembly of section)',text,re.M)
    if boundary:text=text[:boundary.start()]
    code=[]
    for line in text.splitlines():
        if not line.strip():continue
        match=re.fullmatch(r'\s*([0-9a-f]+):\s+([a-z][a-z0-9]*)\s*(.*?)\s*',line)
        E.require(match is not None,'native cache instruction decode')
        code.append((int(match[1],16),match[2],match[3]))
    E.require(1<=len(code)<=160 and len({p for p,_,_ in code})==len(code),
              'native cache finite instruction inventory')
    by_address={p:i for i,(p,_,_) in enumerate(code)}
    line_indices=[i for i,(_,op,_) in enumerate(code) if op in ('clflush','clflushopt')]
    E.require(sorted(code[i][1] for i in line_indices)==['clflush','clflushopt'],
              'native cache line instruction inventory')
    operands={code[i][2] for i in line_indices}
    E.require(len(operands)==1 and re.fullmatch(r'\(%r[a-z0-9]+\)',next(iter(operands))),
              'native cache line operand is not an indirect virtual register')
    mfences=[i for i,(_,op,_) in enumerate(code) if op=='mfence']
    sfences=[i for i,(_,op,_) in enumerate(code) if op=='sfence']
    E.require(len(mfences)==2 and len(sfences)==1,'native cache fence inventory')
    leading,completion=mfences;sfence=sfences[0]
    E.require(leading<min(line_indices)<=max(line_indices)<sfence<completion,
              'native cache completion fence order')
    edges={}
    forbidden={'wbinvd','invd','clwb','syscall','iret','iretq','ud2'}
    for i,(_,op,operand) in enumerate(code):
        E.require(op not in forbidden,'native cache primitive contains a foreign operation')
        if op.startswith('ret'):edges[i]=[];continue
        if op.startswith('j'):
            target=re.match(r'([0-9a-f]+)\s',operand)
            E.require(target is not None and int(target[1],16) in by_address,
                      'native cache branch escapes the inspected function')
            edges[i]=[by_address[int(target[1],16)]]+([] if op=='jmp' else [i+1])
        else:
            E.require(not op.startswith(('loop','int')) and
                      (not op.startswith('call') or '<cpu_cache_range_valid>' in operand),
                      'native cache unclassified control transfer')
            edges[i]=[i+1]
        E.require(all(j<len(code) for j in edges[i]),'native cache falls outside function')
    # Explore both outcomes of every conditional. Register values are not
    # assumed: invalid-input returns may precede the loop, but no line-to-return
    # path can omit ordered completion. The finite visited set bounds loops.
    pending=[(0,False,False,False,False)];visited=set();reached=set();returns=0
    while pending:
        state=pending.pop()
        if state in visited:continue
        visited.add(state);i,pre,line_seen,sf,done=state
        op=code[i][1]
        if i==leading:pre=True
        if i in line_indices:
            E.require(pre and not sf and not done,'native cache line precedes entry fence or follows completion')
            line_seen=True;reached.add(i)
        if i==sfence:
            E.require(pre and not done,'native cache completion fence order');sf=True
        if i==completion:
            E.require(sf,'native cache completion fence order');done=True
        if op.startswith('ret'):
            E.require(not line_seen or pre and sf and done,'native cache return precedes completion fence')
            returns+=int(line_seen)
        for successor in edges[i]:pending.append((successor,pre,line_seen,sf,done))
    E.require(reached==set(line_indices) and returns,'native cache line/completion path unreachable')
    return {'status':'PASS','instructions':len(code),'control_flow_states':len(visited),
            'line_instructions':['CLFLUSH','CLFLUSHOPT'],'completion':'MFENCE; line loop; SFENCE; MFENCE',
            'line_to_return_paths_ordered':True,'privileged_host_execution':False}

def disassemble(elf):
    return subprocess.check_output(['objdump','-d','--no-show-raw-insn',
                                   '--disassemble=cpu_cache_execute',str(elf)],text=True)

def candidates(evidence):
    return {role:dict(inspect(disassemble(evidence/'candidates'/role/'kernel.elf')),
                      elf_sha256=E.sha(evidence/'candidates'/role/'kernel.elf')) for role in ROLES}

def host(output):
    output.mkdir(parents=True,exist_ok=False);results=[]
    with tempfile.TemporaryDirectory(prefix='cache-native-codegen-') as temporary:
        source=Path(temporary)/'source'
        for prefix in ('kernel','shared'):
            shutil.copytree(E.ROOT/prefix,source/prefix,ignore=shutil.ignore_patterns('*.o','*.d','*.su'))
        path=source/'kernel/src/cpu/cache_maintenance.c';original=path.read_text()
        for name,old,new,expected in (('positive',None,None,None),*MUTATIONS):
            directory=output/name;directory.mkdir()
            if old:E.require(original.count(old)==1,'native cache mutation anchor');path.write_text(original.replace(old,new,1))
            else:path.write_text(original)
            elf=directory/'primitive.elf';argv=[*FLAGS,str(path),'-o',str(elf.resolve())]
            build=subprocess.run(argv,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
            (directory/'build.log').write_bytes(build.stdout)
            E.require(build.returncode==0,'native cache fixture compilation failed: '+name)
            assembly=disassemble(elf);(directory/'disassembly.txt').write_text(assembly)
            try:proof=inspect(assembly)
            except ValueError as error:
                E.require(expected and expected in str(error),'native cache mutation reached unrelated boundary: '+str(error))
                proof={'status':'REJECTED','reason':str(error)}
            else:E.require(expected is None,'native cache mutation escaped: '+name)
            row={'name':name,'synthetic':old is not None,'source_sha256':E.sha(path),
                 'elf_sha256':E.sha(elf),'argv':argv,'compile_status':build.returncode,'proof':proof}
            E.write(directory/'result.json',row);results.append(row)
    result={'status':'PASS','positive':1,'native_mutations':len(MUTATIONS),'cases':results,
            'authority':'COMPILED_NATIVE_INSTRUCTIONS_AND_CONTROL_FLOW; NO_HOST_PRIVILEGED_EXECUTION'}
    E.write(output/'result.json',result);return result
