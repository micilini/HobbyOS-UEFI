#!/usr/bin/env python3
"""Finite actual-C snapshot/observer regression; no privileged execution."""
import argparse
import hashlib
import json
import os
import signal
import resource
from pathlib import Path
import subprocess
import memory_evidence as E
import tlb_current

FUNCTIONS = ('image_consume', 'image_consume_owner', 'paging_image_observe',
             'paging_image_snapshot_owners', 'paging_image_snapshot',
             'image_attempt', 'paging_image_collect', 'paging_image_boot_check')
MUTANTS = {
    'omit-owner-version': ('if (after==w->stack_sequences[slot]) return true;', 'if (after==w->stack_sequences[slot] || after!=w->stack_sequences[slot]) return true;', 'paging_image_observe(&out,NULL,NULL,NULL,&diagnostic)==expected'),
    'accept-permission-corruption': ('return reject(d,IMAGE_SNAPSHOT_VIOLATION,IMAGE_STAGE_LEAF,IMAGE_REASON_PERMISSIONS);', '(void)0;', 'paging_image_collect(&out,&report)==IMAGE_SNAPSHOT_VIOLATION'),
    'publish-before-validation': ('d->stage=IMAGE_STAGE_FINAL;\n    if (in->stacks)', '*out=result;\n    d->stage=IMAGE_STAGE_FINAL;\n    if (in->stacks)', '!memcmp(a,b,sizeof(*a))'),
    'discard-owner-versions': ('d->sequence_before=w->stack_sequences[slot];d->sequence_after=after;',
        'd->sequence_before=0;d->sequence_after=0;',
        'd.generation==capture_generation && d.sequence_before==capture_sequence && d.sequence_after==capture_sequence+6'),
}
MODULES = ['kernel/src/memory/' + name + '.c' for name in
           ('stack_domain', 'stack_map', 'paging_entry', 'ram_map_plan',
            'physical_contract', 'paging_build', 'image_permissions', 'image_walk', 'mapping_core')]
MODES = {'normal':[], 'ubsan':['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan':['-fsanitize=address', '-fno-omit-frame-pointer']}


def run(output):
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    functions = tlb_current.functions((E.ROOT/'kernel/src/memory/paging.c').read_text())
    source = '\n\n'.join(functions[name] for name in FUNCTIONS)
    privileged = '__asm__ volatile("mov %%cr3,%0" : "=r"(root));'
    assert source.count(privileged) == 1
    source = source.replace(privileged, 'root=test_root; /* hosted CR3 boundary */')
    caller = 'if (!paging_image_boot_check("DEVICES")) kpanic("Device-ready image protection scan failed");'
    assert (E.ROOT/'kernel/kernel.c').read_text().count(caller) == 1
    source += '\nstatic void actual_boot_site(void) { '+caller+' }\n'
    (output/'image-snapshot-extracted.h').write_text(source)
    if os.getuid() == 0:
        os.chown(output,1000,1000)
    prefix = ['runuser','-u','william-lima','--'] if os.getuid()==0 else []
    inputs = [*MODULES, 'scripts/image-snapshot-host.c', 'scripts/direct-map-host.c',
              'kernel/src/memory/image_walk.h', 'kernel/src/memory/paging.c', 'kernel/kernel.c',
              'scripts/test-image-snapshot.py']
    E.write(output/'inputs.json', {name:E.sha(E.ROOT/name) for name in inputs})
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    rows = []
    mutants=[]
    for mode, flags in MODES.items():
        binary = output/mode
        compile_command = [*prefix, 'gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror',
            '-fno-pie','-no-pie','-ffunction-sections','-fdata-sections','-pthread',
            '-I',str(output),*flags,'scripts/image-snapshot-host.c',*MODULES,
            '-Wl,--gc-sections,--wrap=stack_backing_allowed,--wrap=stack_owner_read','-o',str(binary)]
        for stage, command in [('compile',compile_command),('run',[*prefix,str(binary)])]:
            process = subprocess.run(command,cwd=E.ROOT,capture_output=True,timeout=180,
                env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1'))
            name=mode+'-'+stage
            (output/(name+'.stdout')).write_bytes(process.stdout)
            (output/(name+'.stderr')).write_bytes(process.stderr)
            row=dict(mode=mode,stage=stage,command=command,status=process.returncode,
                     stdout_sha256=hashlib.sha256(process.stdout).hexdigest(),
                     stderr_sha256=hashlib.sha256(process.stderr).hexdigest())
            rows.append(row);E.write(output/(name+'.json'),row)
            if process.returncode:
                E.write(output/'result.json',dict(status='FAIL',commands=rows,new_boots=0))
                raise RuntimeError(process.stderr.decode(errors='replace'))
            if stage=='run':
                assert process.stdout.count(b'legal_lifecycle=1 ptes_unchanged=1 bounded=4 real_threads=1')==2
                assert b'IMAGE_SNAPSHOT_HOST checks=' in process.stdout
        for name,(needle,replacement,predicate) in MUTANTS.items():
            original=(E.ROOT/'kernel/src/memory/image_walk.c').read_text()
            if name!='accept-permission-corruption': assert original.count(needle)==1
            else: assert original.count(needle)>=1
            mutated=original.replace(needle,replacement,1)
            if name=='accept-permission-corruption':
                assert mutated.count('(result.nx && result.rwx_bytes)')==1
                mutated=mutated.replace('(result.nx && result.rwx_bytes)','false')
            path=output/(name+'.c')
            if not path.exists(): path.write_text(mutated)
            executable=output/(mode+'-'+name)
            command=[str(path) if x=='kernel/src/memory/image_walk.c' else str(executable) if x==str(binary) else x for x in compile_command]
            command[command.index('-I'):command.index('-I')]=['-I',str(E.ROOT/'kernel/src/memory')]
            compiled=subprocess.run(command,cwd=E.ROOT,capture_output=True,timeout=180)
            (output/(mode+'-'+name+'-compile.stderr')).write_bytes(compiled.stderr)
            assert compiled.returncode==0,compiled.stderr.decode()
            for nx in ('0','1'):
                process=subprocess.run([*prefix,str(executable),nx],cwd=E.ROOT,capture_output=True,timeout=180,
                    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1'))
                stem=mode+'-'+name+'-nx'+nx
                (output/(stem+'.stdout')).write_bytes(process.stdout)
                (output/(stem+'.stderr')).write_bytes(process.stderr)
                # runuser preserves a signalled child's shell-style status. No core-bit dependency.
                expected=(-signal.SIGABRT,128+signal.SIGABRT) if prefix else (-signal.SIGABRT,)
                ok=process.returncode in expected and predicate.encode() in process.stderr and b'check failed at' in process.stderr
                row=dict(mode=mode,mutant=name,nx=int(nx),status='EXPECTED_REJECTION' if ok else 'FAIL',
                    returncode=process.returncode,predicate=predicate,mutated_sha256=E.sha(path),
                    stderr_sha256=hashlib.sha256(process.stderr).hexdigest(),compile_command=command)
                mutants.append(row);E.write(output/(stem+'.json'),row)
                if not ok:
                    E.write(output/'result.json',dict(status='FAIL',commands=rows,mutants=mutants,new_boots=0))
                    raise RuntimeError(stem+': '+process.stderr.decode(errors='replace'))
    result=dict(status='PASS',build_input_sha256=E.identity(E.manifest()),mutants=mutants,mutant_executions=len(mutants),executions=3,nx_modes=2,new_boots=0,commands=rows,
                boundaries=['CR3','scheduler progress','serial/panic'],
                extracted_functions=list(FUNCTIONS),caller_sha256=hashlib.sha256(caller.encode()).hexdigest(),
                historical_cause='NOT_PROVED')
    E.write(output/'result.json',result)
    print(json.dumps({k:v for k,v in result.items() if k!='commands'}))


def verify(output):
    result=json.loads((output/'result.json').read_text())
    E.require(result['status']=='PASS' and result['executions']==3 and result['nx_modes']==2 and
              result['new_boots']==0 and result['mutant_executions']==len(MODES)*len(MUTANTS)*2,'IMAGE_SNAPSHOT_HOST_POPULATION')
    E.require(result['build_input_sha256']==E.identity(E.manifest()),'IMAGE_SNAPSHOT_HOST_BUILD')
    for name,digest in json.loads((output/'inputs.json').read_text()).items():
        E.require(E.sha(E.ROOT/name)==digest,'IMAGE_SNAPSHOT_HOST_SOURCE')
    E.require(len(result['commands'])==6,'IMAGE_SNAPSHOT_HOST_COMMANDS')
    for row in result['commands']:
        stem=row['mode']+'-'+row['stage']
        E.require(row['status']==0 and all(E.sha(output/(stem+'.'+stream))==row[stream+'_sha256']
                  for stream in ('stdout','stderr')),'IMAGE_SNAPSHOT_HOST_BYTES')
        if row['stage']=='run':
            E.require((output/(stem+'.stdout')).read_bytes().count(
                b'legal_lifecycle=1 ptes_unchanged=1 bounded=4 real_threads=1')==2,'IMAGE_SNAPSHOT_HOST_NX')
    for row in result['mutants']:
        stem=row['mode']+'-'+row['mutant']+'-nx'+str(row['nx'])
        raw=(output/(stem+'.stderr')).read_bytes()
        E.require(row['status']=='EXPECTED_REJECTION' and row['returncode'] in (-6,134) and
                  row['predicate']==MUTANTS[row['mutant']][2] and row['predicate'].encode() in raw and
                  b'check failed at' in raw and E.sha(output/(stem+'.stderr'))==row['stderr_sha256'] and
                  E.sha(output/(row['mutant']+'.c'))==row['mutated_sha256'],'IMAGE_SNAPSHOT_HOST_MUTANT')
    E.require({(r['mode'],r['mutant'],r['nx']) for r in result['mutants']}==
              {(m,n,x) for m in MODES for n in MUTANTS for x in (0,1)},'IMAGE_SNAPSHOT_MUTANT_COVERAGE')
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence',type=Path,required=True)
    run(parser.parse_args().evidence)
