"""Exact dependency reuse for the accepted hosted ticket-release component.

No worker is executed and no placement permission is inherited. The original
native predicate still consumes its original records. Preprocessed inputs and
allocated executable sections must remain identical under all recorded roles.
"""
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import struct
import subprocess
import tempfile
import memory_evidence as E

BASE='0797bbbf1232528d6265d37a1150e81ede463afe'
BUILD='92b4900f619f7ed2b01d56d0a16c4c6e4eb89a783e1ca07c741f36873cc4751e'
RELATIVE='local-host/ticket-release-dependencies'


def read(p):return json.loads(Path(p).read_text())
def git(path):return subprocess.check_output(['git','-C',str(E.ROOT),'show',BASE+':'+path])
def local_name(path):return (E.ROOT/path).resolve().relative_to(E.ROOT).as_posix()


def allocated(path):
    data=Path(path).read_bytes()
    E.require(data[:6]==b'\x7fELF\x02\x01','RELEASE_DEPENDENCY_ELF')
    offset=struct.unpack_from('<Q',data,40)[0]
    size,count,names=struct.unpack_from('<HHH',data,58)
    E.require(size==64 and count>0 and names<count,'RELEASE_DEPENDENCY_SECTIONS')
    rows=[struct.unpack_from('<IIQQQQIIQQ',data,offset+i*size) for i in range(count)]
    strings=data[rows[names][4]:rows[names][4]+rows[names][5]];result=[]
    for row in rows:
        name=strings[row[0]:].split(b'\0',1)[0].decode()
        if not row[2]&2 or name=='.note.gnu.build-id':continue
        payload=b'' if row[1]==8 else data[row[4]:row[4]+row[5]]
        E.require(row[1]==8 or len(payload)==row[5],'RELEASE_DEPENDENCY_SECTION_BYTES')
        result.append({'name':name,'type':row[1],'flags':row[2],'address':row[3],
                       'size':row[5],'sha256':hashlib.sha256(payload).hexdigest()})
    return result


def recipes(history):
    selection=read(history/'local-host/ticket-release-successor.json')
    native=history/selection['successor']/'current';commands=read(native/'commands.json')
    jobs=[]
    for row in commands:
        if not row['log'].endswith('-compile.log'):continue
        argv=row['command'];E.require(argv[0]=='gcc' and argv[-2]=='-o','RELEASE_DEPENDENCY_RECIPE')
        sources=[x for x in argv[1:-2] if x.endswith('.c')]
        flags=[x for x in argv[1:-2] if x not in sources and x!='-c']
        if '-iquote' in flags:flags[flags.index('-iquote')+1]='kernel/src/core'
        jobs.append({'name':row['log'].removesuffix('-compile.log'),'flags':flags,
                     'sources':sources,'retained':native/Path(argv[-1]).name,'object':'-c' in argv})
    E.require(len(jobs)==7,'RELEASE_DEPENDENCY_ROLES');return jobs


def closure(manifest):
    E.require(E.identity(manifest)==BUILD,'RELEASE_CONTROL_BUILD_INPUTS')
    for row in manifest['files']:
        raw=git(str(E.safe(row['path'])))
        E.require(len(raw)==row['size'] and hashlib.sha256(raw).hexdigest()==row['sha256'],
                  'RELEASE_DEPENDENCY_BASE_PROVENANCE')


def compute(history,source,output):
    jobs=recipes(history);rows=[];dependencies=set()
    for job in jobs:
        units=[]
        for index,name in enumerate(job['sources']):
            flags=job['flags'];args=['gcc',*flags,'-E','-P',name]
            old=subprocess.check_output(args,cwd=source)
            current=subprocess.check_output(args,cwd=E.ROOT)
            E.require(current==old,'RELEASE_DEPENDENCY_PREPROCESSED_CHANGE: '+name)
            dependency=subprocess.check_output(['gcc',*flags,'-MM','-MT','unit',name],cwd=E.ROOT,text=True)
            names=sorted({local_name(n) for n in shlex.split(dependency.split(':',1)[1].replace('\\\n',' '))})
            dependencies.update(names)
            units.append({'path':name,'sha256':hashlib.sha256(current).hexdigest(),'bytes':len(current),
                          'dependencies':names})
            (output/(job['name']+'-'+str(index)+'.i')).write_bytes(current)
        binary=output/(job['name']+('.o' if job['object'] else '.elf'))
        flags=list(job['flags'])
        if '-iquote' in flags:flags[flags.index('-iquote')+1]=str(E.ROOT/'kernel/src/core')
        argv=['gcc',*flags,*(['-c'] if job['object'] else []),*job['sources'],'-o',str(binary)]
        result=subprocess.run(argv,cwd=E.ROOT,capture_output=True)
        (output/(job['name']+'.compile.log')).write_bytes(result.stdout+result.stderr)
        E.require(result.returncode==0,'RELEASE_DEPENDENCY_COMPILE')
        sections=allocated(binary)
        E.require(sections==allocated(job['retained']),'RELEASE_DEPENDENCY_EXECUTABLE_CHANGE: '+job['name'])
        rows.append({'name':job['name'],'flags':job['flags'],'units':units,'allocated_sections':sections,
                     'retained_sha256':E.sha(job['retained'])})
    return {'roles':rows,'dependencies':sorted(dependencies),'new_worker_executions':0,'affinity_writes':0}


def run(evidence):
    evidence=Path(evidence);directory=evidence/RELATIVE;directory.mkdir(parents=True)
    selection=read(evidence/'local-host/ticket-release-successor.json')
    baseline=read(evidence/selection['successor']/'build-inputs.json');closure(baseline)
    # Materialize only the complete compiler-discovered local dependency set.
    names=set()
    for job in recipes(evidence):
        for name in job['sources']:
            text=subprocess.check_output(['gcc',*job['flags'],'-MM','-MT','unit',name],cwd=E.ROOT,text=True)
            names.update(local_name(n) for n in shlex.split(text.split(':',1)[1].replace('\\\n',' ')))
    source=directory/'source';source.mkdir()
    for name in sorted(names):
        path=source/str(E.safe(name));path.parent.mkdir(parents=True,exist_ok=True);path.write_bytes(git(name))
    output=directory/'recompiled';output.mkdir()
    proof=compute(evidence,source,output)
    value={'schema':1,'status':'PASS_EXACT_COMPONENT_COMPATIBILITY','base':BASE,
           'baseline_build':BUILD,'current_build':E.identity(E.manifest()),'proof':proof,
           'source':{name:E.sha(source/name) for name in sorted(names)},
           'toolchain':{'gcc':subprocess.check_output(['gcc','--version'],text=True),
                        'gcc_sha256':E.sha(Path(shutil.which('gcc')).resolve())},
           'authority':'Historical accepted worker executions retained; current preprocessing and executable allocated sections match. No new worker, VM or placement action.'}
    E.write(directory/'result.json',value);return value


_verified={}
def verify(evidence,manifest):
    import tsc_current
    E.require(tsc_current.enabled() and E.identity(manifest)==BUILD,'RELEASE_CONTROL_BUILD_INPUTS')
    directory=Path(evidence)/RELATIVE;value=read(directory/'result.json')
    E.require(value['status']=='PASS_EXACT_COMPONENT_COMPATIBILITY' and value['base']==BASE and
              value['baseline_build']==BUILD and value['current_build']==E.identity(E.manifest()),
              'RELEASE_DEPENDENCY_IDENTITY')
    source=directory/'source'
    E.require(sorted(p.relative_to(source).as_posix() for p in source.rglob('*') if p.is_file())==
              sorted(value['source']) and not any(p.is_symlink() for p in source.rglob('*')),
              'RELEASE_DEPENDENCY_SOURCE_CLOSURE')
    current={name:E.sha(E.ROOT/name) for name in value['source']}
    old={name:E.sha(source/str(E.safe(name))) for name in value['source']}
    E.require(old==value['source'],'RELEASE_DEPENDENCY_SOURCE')
    retained={job['name']:E.sha(job['retained']) for job in recipes(Path(evidence))}
    key=E.identity([value,current,old,retained,E.sha(Path(shutil.which('gcc')).resolve())])
    if key not in _verified:
        closure(manifest)
        for name in old:E.require(hashlib.sha256(git(name)).hexdigest()==old[name],'RELEASE_DEPENDENCY_GIT')
        with tempfile.TemporaryDirectory(prefix='ticket-dependency-replay-') as temporary:
            proof=compute(Path(evidence),source,Path(temporary))
        E.require(proof==value['proof'],'RELEASE_DEPENDENCY_REPLAY')
        _verified[key]=True
    return {'status':value['status'],'base':BASE,'current_build':value['current_build'],
            'worker_executions_reused':3,'new_worker_executions':0,'affinity_writes':0}


def controls(evidence):
    """Exercise provenance and cache invalidation against private copied inputs."""
    evidence=Path(evidence)
    selection=read(evidence/'local-host/ticket-release-successor.json')
    manifest=read(evidence/selection['successor']/'build-inputs.json')
    positive=verify(evidence,manifest);cases=[]
    def case(name,reason,mutate):
        with tempfile.TemporaryDirectory(prefix='ticket-dependency-control-') as temporary:
            area=Path(temporary);(area/'local-host').mkdir()
            shutil.copyfile(evidence/'local-host/ticket-release-successor.json',
                            area/'local-host/ticket-release-successor.json')
            shutil.copytree(evidence/selection['successor'],area/selection['successor'])
            shutil.copytree(evidence/RELATIVE,area/RELATIVE)
            value=read(area/RELATIVE/'result.json');mutate(area,value)
            (area/RELATIVE/'result.json').write_bytes(E.canonical(value))
            try:verify(area,manifest)
            except ValueError as error:
                E.require(str(error).startswith(reason),'RELEASE_DEPENDENCY_WRONG_REJECTION: '+name+': '+str(error))
            else:raise ValueError('RELEASE_DEPENDENCY_FALSE_ACCEPTANCE: '+name)
            cases.append({'name':name,'reason':reason})
    case('different-candidate','RELEASE_DEPENDENCY_IDENTITY',lambda a,v:v.update(current_build='0'*64))
    case('extra-source','RELEASE_DEPENDENCY_SOURCE_CLOSURE',
         lambda a,v:(a/RELATIVE/'source/extra.h').write_text('/* unlisted */\n'))
    def forged_source(area,value):
        name='kernel/src/core/spinlock.c';path=area/RELATIVE/'source'/name
        path.write_bytes(path.read_bytes()+b'\nint unreviewed_dependency;\n')
        value['source'][name]=E.sha(path)
    case('forged-baseline-source','RELEASE_DEPENDENCY_GIT',forged_source)
    case('forged-preprocessed-proof','RELEASE_DEPENDENCY_REPLAY',
         lambda a,v:v['proof']['roles'][0]['units'][0].update(sha256='0'*64))
    case('claimed-new-executions','RELEASE_DEPENDENCY_REPLAY',
         lambda a,v:v['proof'].update(new_worker_executions=3))
    def changed_executable(area,value):
        path=recipes(area)[0]['retained'];raw=bytearray(path.read_bytes())
        offset=struct.unpack_from('<Q',raw,40)[0];count=struct.unpack_from('<H',raw,60)[0]
        rows=[struct.unpack_from('<IIQQQQIIQQ',raw,offset+i*64) for i in range(count)]
        code=next(row for row in rows if row[2]&4 and row[1]!=8 and row[5])
        raw[code[4]]^=1;path.write_bytes(raw)
    case('changed-retained-instruction','RELEASE_DEPENDENCY_EXECUTABLE_CHANGE',changed_executable)
    # The source root is the substituted filesystem boundary; the actual
    # preprocessor/compiler and all algorithm predicates remain unchanged.
    with tempfile.TemporaryDirectory(prefix='ticket-current-dependency-') as temporary:
        current=Path(temporary);value=read(evidence/RELATIVE/'result.json')
        for name in value['source']:
            target=current/name;target.parent.mkdir(parents=True,exist_ok=True)
            shutil.copyfile(E.ROOT/name,target)
        path=current/'kernel/src/core/spinlock.c'
        path.write_bytes(path.read_bytes()+b'\nint changed_current_dependency;\n')
        original_root=E.ROOT;original_git=git
        globals()['git']=lambda name:subprocess.check_output(['git','-C',str(original_root),'show',BASE+':'+name])
        E.ROOT=current
        try:
            try:verify(evidence,manifest)
            except ValueError as error:
                E.require(str(error).startswith('RELEASE_DEPENDENCY_PREPROCESSED_CHANGE'),
                          'RELEASE_DEPENDENCY_CURRENT_WRONG_REJECTION: '+str(error))
            else:raise ValueError('RELEASE_DEPENDENCY_CURRENT_FALSE_ACCEPTANCE')
        finally:E.ROOT=original_root;globals()['git']=original_git
    cases.append({'name':'changed-current-after-cached-pass','reason':'RELEASE_DEPENDENCY_PREPROCESSED_CHANGE'})
    return {'status':'PASS','positive':positive,'negatives':cases,'new_worker_executions':0,
            'inputs':{name:E.sha(E.ROOT/name) for name in ('scripts/ticket_release_dependency.py','scripts/release_host_evidence.py')}}


def current_controls(evidence):
    """Fresh ordinary workers require no retained-placement or binary-reuse claim."""
    import per_cpu_evidence as V
    evidence=Path(evidence);native=V.module('per-cpu-area')
    E.require(not (evidence/'local-host/ticket-release-successor.json').exists(),
              'RELEASE_CURRENT_HAS_HISTORICAL_SELECTOR')
    positive=native.verify_release_host(evidence);original=evidence/'local-host/ticket-release'
    cases=[]
    def case(name,mutate):
        with tempfile.TemporaryDirectory(prefix='ticket-current-control-') as temporary:
            area=Path(temporary);target=area/'local-host/ticket-release'
            shutil.copytree(original,target);receipt=read(target/'receipt.json')
            mutate(target,receipt);(target/'receipt.json').write_bytes(E.canonical(receipt))
            try:native.verify_release_host(area)
            except (ValueError,FileNotFoundError) as error:reason=str(error)
            else:raise ValueError('RELEASE_CURRENT_FALSE_ACCEPTANCE: '+name)
        cases.append({'name':name,'status':'EXPECTED_REJECTION','reason':reason})
    case('wrong-source',lambda p,r:r.update(source_sha256='0'*64))
    case('missing-execution',lambda p,r:r.update(actual_executions=2))
    case('incoming-control',lambda p,r:r.update(incoming_control=True))
    case('changed-native-result',lambda p,r:(p/'normal-execute.log').write_text('PASS\n'))
    case('failed-compile',lambda p,r:(p/'commands.json').write_bytes(E.canonical(
        [dict(row,exit=1) if i==0 else row for i,row in enumerate(read(p/'commands.json'))])))
    # Normalize temporary-only diagnostics; no path from a previous replay is an input.
    for row in cases:E.require(not row['reason'].startswith('[Errno'), 'RELEASE_CURRENT_CONTROL_CAUSE')
    return {'status':'PASS_CURRENT_HOSTED_EXECUTIONS','positive':positive,'negatives':cases,
            'new_worker_executions':3,'new_vm_boots':0,'affinity_writes':0,
            'historical_placement':'CLOSED; no reuse or new authorization claimed',
            'inputs':{name:E.sha(E.ROOT/name) for name in ('scripts/ticket_release_dependency.py',
                'scripts/test-spinlock-release.py','scripts/per-cpu-area.py','scripts/ticket_reference.py',
                'scripts/lock-reference/spinlock.c','scripts/lock-reference/spinlock.h',
                'kernel/src/core/preempt.c','scripts/spinlock-release-host.c','scripts/per-cpu-host-boundary.c')}}
