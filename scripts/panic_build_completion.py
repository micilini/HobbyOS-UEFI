"""One source-bound production completion after the retained compiler ICE."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import time
import memory_evidence as E
import per_cpu_evidence as V

COMMAND=['scripts/test-foundation-regression.sh','production-panic-policy']
FILES=('started.json','result.json','command-0.json','command-0.stdout.log')
CONSUMERS=('memory-current-regression.py','panic_build_completion.py',
           'test-panic-lock-contention.sh','test-foundation-regression.sh',
           'verify-foundation-regression.py')


def read(path):return json.loads(Path(path).read_text())


def same(actual,expected,reason):
    E.require(E.canonical(actual)==E.canonical(expected),reason)


def compile_argv(path):
    rows=[shlex.split(line) for line in Path(path).read_text().splitlines()
          if line.startswith('gcc ') and ' -c kernel/src/memory/image_walk.c -o ' in line]
    E.require(len(rows)==1,'PANIC_BUILD_COMPILE_POPULATION')
    return rows[0]


def diagnostic(campaign):
    campaign=Path(campaign).resolve()
    directory=campaign/'production-compiler-diagnostic';value=read(directory/'result.json')
    fields={'schema','status','reason','recorded_utc','plan_sha256','build_input_sha256',
        'producer_sha256','independent_reference','commands','files','original_compile_argv',
        'objects','statement','new_guest_boots','production_completion_credit'}
    E.require(set(value)==fields and type(value['schema']) is int and value['schema']==1 and
        value['status']=='PASS_BOUNDED_COMPILER_DIAGNOSTIC' and value['reason'] is None and
        type(value['new_guest_boots']) is int and value['new_guest_boots']==0 and
        type(value['production_completion_credit']) is int and value['production_completion_credit']==0,
        'PANIC_BUILD_DIAGNOSTIC_STATUS')
    names=set()
    for row in value['files']:
        E.safe(row['path']);path=directory/row['path']
        E.require(set(row)=={'path','size','sha256'} and row['path'] not in names and
            path.is_file() and not path.is_symlink() and path.stat().st_size==row['size'] and
            E.sha(path)==row['sha256'],'PANIC_BUILD_DIAGNOSTIC_RAW')
        names.add(row['path'])
    E.require(names|{'result.json'}=={p.name for p in directory.iterdir() if p.is_file()} and
        E.sha(directory/'plan.json')==value['plan_sha256'] and
        E.sha(directory/'producer.py')==value['producer_sha256'] and
        E.identity(read(directory/'build-inputs.json'))==value['build_input_sha256']==E.identity(E.manifest()),
        'PANIC_BUILD_DIAGNOSTIC_SOURCE')
    plan=read(directory/'plan.json');argv=plan['original_compile_argv']
    same(value['original_compile_argv'],argv,'PANIC_BUILD_DIAGNOSTIC_FLAGS')
    expected=[dict(name=name,record=name+'.json',log=name+'.log')
              for name in ('preprocess','identical-1','identical-2','identical-3')]
    same(value['commands'],expected,'PANIC_BUILD_DIAGNOSTIC_POPULATION')
    previous=0
    for row in expected:
        record=read(directory/row['record']);wanted=list(argv)
        if row['name']=='preprocess':
            wanted[wanted.index('-c')]='-E';target='reconstructed-after-failure.i';dep='preprocess.d'
        else:target=row['name']+'.o';dep=row['name']+'.d'
        wanted[wanted.index('-o')+1]=str(directory/target);wanted+=['-MF',str(directory/dep)]
        same(record['argv'],wanted,'PANIC_BUILD_DIAGNOSTIC_FLAGS')
        E.require(set(record)=={'schema','argv','classification','cwd','exit_status','finished_ns',
            'started_ns','stdout_sha256','timeout_seconds'} and type(record['exit_status']) is int and
            record['exit_status']==0 and record['cwd']==str(E.ROOT) and
            type(record['schema']) is int and record['schema']==1 and
            type(record['timeout_seconds']) is int and record['timeout_seconds']==60 and
            record['classification']=='DIAGNOSTIC_COMPILE_ONLY_NO_GUEST_CREDIT' and
            type(record['started_ns']) is int and type(record['finished_ns']) is int and
            previous<record['started_ns']<record['finished_ns'] and
            record['stdout_sha256']==E.sha(directory/row['log']) and
            'internal compiler error:' not in (directory/row['log']).read_text(),
            'PANIC_BUILD_DIAGNOSTIC_COMMAND')
        previous=record['finished_ns']
    objects=[dict(path='identical-'+str(n)+'.o',size=(directory/('identical-'+str(n)+'.o')).stat().st_size,
                  sha256=E.sha(directory/('identical-'+str(n)+'.o'))) for n in range(1,4)]
    same(value['objects'],objects,'PANIC_BUILD_DIAGNOSTIC_OBJECTS')
    reference=read(directory/'reference.json')
    same(value['independent_reference'],reference,'PANIC_BUILD_DIAGNOSTIC_REFERENCE')
    E.require(set(reference)=={'schema','build_input_sha256','build_log_sha256','compile_argv',
        'compiler_same_flags','object_capture','object_sha256','original_build_log'} and
        type(reference['schema']) is int and reference['schema']==1 and
        reference['compiler_same_flags'] is True,'PANIC_BUILD_DIAGNOSTIC_REFERENCE_SCHEMA')
    E.require(len({row['sha256'] for row in objects})==1 and
        objects[0]['sha256']==reference['object_sha256']==E.sha(directory/'reference-image_walk.o') and
        E.sha(directory/'reference-build.log')==reference['build_log_sha256'] and
        reference['build_input_sha256']==value['build_input_sha256'],
        'PANIC_BUILD_DIAGNOSTIC_OBJECTS')
    same(compile_argv(directory/'reference-build.log'),argv,'PANIC_BUILD_DIAGNOSTIC_REFERENCE_FLAGS')
    source=Path(reference['original_build_log'])
    E.require(source.is_relative_to(campaign/'regression-attempts') and
        source.parts[-4:]==('evidence','production-contract','production','build-production-image.log'),
        'PANIC_BUILD_DIAGNOSTIC_REFERENCE_ROLE')
    E.require(source.is_file() and E.sha(source)==reference['build_log_sha256'],
              'PANIC_BUILD_DIAGNOSTIC_REFERENCE_RAW')
    return value,plan


def expected(campaign):
    campaign=Path(campaign).resolve()
    E.require(__import__('wake_current').enabled(),'PANIC_BUILD_COMPLETION_SCOPE')
    value,diagnosis=diagnostic(campaign);relative=diagnosis['original_attempt'];E.safe(relative)
    E.require(relative.startswith('regression-attempts/') and Path(relative).name.endswith('-panic'),
              'PANIC_BUILD_ORIGIN_PATH')
    origin=Path(campaign)/relative;raw=read(origin/'result.json');command=read(origin/'command-0.json')
    E.require(raw['key']=='panic' and raw['status']=='FAIL' and raw['commands']==['command-0.json'] and
        raw['build_input_sha256']==diagnosis['build_input_sha256']==E.identity(E.manifest()) and
        read(origin/'started.json')['build_inputs']==E.manifest() and
        command['argv']==['scripts/test-panic-lock-contention.sh','all'] and
        type(command['exit_status']) is int and command['exit_status']==2 and
        command['stdout_sha256']==E.sha(origin/'command-0.stdout.log'),
        'PANIC_BUILD_ORIGINAL_STATUS')
    same(diagnosis['original_files'],{name:E.sha(origin/name) for name in FILES},
         'PANIC_BUILD_ORIGINAL_RECEIPTS')
    output=(origin/'command-0.stdout.log').read_text()
    log=origin/'evidence/builds/production-image.log';text=log.read_text()
    E.require(text.count('internal compiler error:')==1 and
        'internal compiler error: in try_forward_edges, at cfgcleanup.cc:580' in text and
        'during RTL pass: loop2_done' in text and
        text.endswith('make: *** [makefile:577: production-image] Error 2\n') and
        output.endswith('make: *** [makefile:577: production-image] Error 2\n') and
        E.sha(log)==diagnosis['production_build_log_sha256'] and
        not (origin/'evidence/production-command-policy').exists(),
        'PANIC_BUILD_ORIGINAL_CAUSE')
    same(compile_argv(log),diagnosis['original_compile_argv'],'PANIC_BUILD_ORIGINAL_FLAGS')
    native=V.module('verify-panic-evidence');gate=V.module('memory-current-regression')
    targets=sorted(p.parent for p in (origin/'evidence/runtime').glob('*/result.json'))
    gate.panic_current_inventory([p.name for p in targets])
    for target in targets:E.require(not native.verify_run(target),'PANIC_BUILD_ORIGINAL_NATIVE: '+target.name)
    successors=[p for p in (Path(campaign)/'regression-attempts').glob('*-panic/started.json')
                if p.parent!=origin]
    E.require(len(successors)<=1,'PANIC_BUILD_COMPLETION_POPULATION_EXHAUSTED')
    wanted=dict(schema=2,attempt=relative,build_input_sha256=E.identity(E.manifest()),
        original_files={name:E.sha(origin/name) for name in FILES},
        rejection='production-image-compiler-internal-error',
        diagnostic_sha256=E.sha(Path(campaign)/'production-compiler-diagnostic/result.json'),
        diagnostic_producer_sha256=value['producer_sha256'],
        consumers={name:E.sha(E.ROOT/'scripts'/name) for name in CONSUMERS},
        fresh_boots=1,retries=0,maximum_successor_populations=1,commands=COMMAND,
        original_production_status='BUILD_TOOL_INTERNAL_ERROR',
        stop='One production-only build and boot; any new failure stops without another successor.')
    return origin,wanted


def origin(campaign,plan):
    original,wanted=expected(campaign);same(plan,wanted,'PANIC_BUILD_COMPLETION_DECLARATION_CHANGED')
    return original,plan


def tool_hashes(campaign):
    compiler=read(Path(campaign)/'production-compiler-diagnostic/plan.json')['compiler']
    E.require(Path(shutil.which('gcc')).resolve()==Path(compiler['gcc']),
              'PANIC_BUILD_COMPILER_PATH_CHANGED')
    result={key:E.sha(Path(compiler[key])) for key in ('gcc','cc1')}
    same(result,{key:compiler[key+'_sha256'] for key in ('gcc','cc1')},
         'PANIC_BUILD_COMPILER_BYTES_CHANGED')
    return result


def verify(directory,campaign,original,plan):
    directory=Path(directory);before=original/'evidence';proof=read(directory/'production-completion.json')
    E.require(set(proof)=={'schema','source','raw_files','fresh_boots','compiler_before',
                          'compiler_after'},'PANIC_BUILD_COMPLETION_PROOF_SCHEMA')
    same(proof['source'],plan,'PANIC_BUILD_COMPLETION_SOURCE')
    E.require(type(proof['schema']) is int and proof['schema']==2 and
        type(proof['fresh_boots']) is int and proof['fresh_boots']==1,
        'PANIC_BUILD_COMPLETION_PROOF')
    wanted={p.relative_to(before).as_posix():E.sha(p) for p in before.rglob('*') if p.is_file()}
    same(proof['raw_files'],wanted,'PANIC_BUILD_COMPLETION_RAW_POPULATION')
    for name,digest in wanted.items():
        target=directory/name;E.safe(name)
        E.require(target.is_file() and not target.is_symlink(),'PANIC_BUILD_COMPLETION_RAW_MISSING')
        if name=='service-audits/launches.jsonl':
            old=(before/name).read_bytes();new=target.read_bytes()
            E.require(new.startswith(old),'PANIC_BUILD_COMPLETION_LAUNCH_PREFIX')
            added=[json.loads(line) for line in new[len(old):].splitlines()]
            prior={json.loads(line)['identity'] for line in old.splitlines()}
            E.require(len(added)==1 and added[0]['identity'] not in prior,
                      'PANIC_BUILD_COMPLETION_BOOT_POPULATION')
        else:E.require(E.sha(target)==digest,'PANIC_BUILD_COMPLETION_RAW_CHANGED')
    record=read(directory/'production-completion-command.json')
    E.require(set(record)=={'argv','started_ns','finished_ns','exit_status','stdout_sha256'} and
        record['argv']==COMMAND and type(record['exit_status']) is int and record['exit_status']==0 and
        type(record['started_ns']) is int and type(record['finished_ns']) is int and
        0<record['started_ns']<record['finished_ns'] and
        record['stdout_sha256']==E.sha(directory/'production-completion-command.log'),
        'PANIC_BUILD_COMPLETION_COMMAND')
    compiler=read(Path(campaign)/'production-compiler-diagnostic/plan.json')['compiler']
    wanted_tools={key:compiler[key+'_sha256'] for key in ('gcc','cc1')}
    same(proof['compiler_before'],wanted_tools,'PANIC_BUILD_COMPLETION_COMPILER')
    same(proof['compiler_after'],wanted_tools,'PANIC_BUILD_COMPLETION_COMPILER')
    same(compile_argv(directory/'production-command-policy/production/build-production-image.log'),
         read(Path(campaign)/'production-compiler-diagnostic/plan.json')['original_compile_argv'],
         'PANIC_BUILD_COMPLETION_PRODUCTION_FLAGS')
    V.module('memory-current-regression').panic_current(directory)
    return dict(status='PASS',fresh_boots=1,original_raw_files=len(wanted),
        instrumented_captures_recollected=0,original_production_status='BUILD_TOOL_INTERNAL_ERROR',
        initiating_compiler_cause='UNPROVED')


def resume(directory,campaign,original,plan):
    import validation_resources as resources
    directory=Path(directory);E.require(not directory.exists(),'PANIC_BUILD_COMPLETION_DESTINATION')
    tools_before=tool_hashes(campaign);rows={}
    for source in sorted((original/'evidence').rglob('*')):
        E.require(not source.is_symlink(),'PANIC_BUILD_COMPLETION_SOURCE_SYMLINK')
        if source.is_dir():continue
        name=source.relative_to(original/'evidence').as_posix();target=directory/name
        target.parent.mkdir(parents=True,exist_ok=True);resources.sparse_copy(source,target);rows[name]=E.sha(source)
    environment=dict(os.environ,JOBS='4',FOUNDATION_EVIDENCE_DIR=str(directory/'production-command-policy'),
                     HOBBYOS_STACK_NATIVE_AUDIT=str(directory/'service-audits'))
    log=directory/'production-completion-command.log';record=dict(argv=COMMAND,started_ns=time.monotonic_ns())
    with log.open('xb') as stream:
        process=subprocess.run(COMMAND,cwd=E.ROOT,env=environment,stdout=stream,stderr=subprocess.STDOUT)
    record.update(exit_status=process.returncode,finished_ns=time.monotonic_ns(),stdout_sha256=E.sha(log))
    E.write(directory/'production-completion-command.json',record)
    E.require(process.returncode==0,'PANIC_BUILD_COMPLETION_NATIVE_FAILURE')
    E.write(directory/'production-completion.json',dict(schema=2,source=plan,raw_files=rows,fresh_boots=1,
        compiler_before=tools_before,compiler_after=tool_hashes(campaign)))
    print(json.dumps(verify(directory,campaign,original,plan),sort_keys=True))
