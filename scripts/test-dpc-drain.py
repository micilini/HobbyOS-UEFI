#!/usr/bin/env python3
"""Run the real DPC producer and worker at seven controlled admission/drain boundaries."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shlex
import signal
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCE = 'kernel/src/core/dpc.c'
HEADER = 'kernel/src/core/dpc.h'
HOST = 'scripts/dpc-drain-host.c'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address']}
EXPECTED = ('PASS DPC windows=7 completed=9 allocated=9 freed=9 signals=9 '
            'allocation_failure=1 nested_refusal=1\n')


def check(ok, detail):
    if not ok:
        raise ValueError(detail)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def save(path, data):
    path.write_text(json.dumps(data,sort_keys=True,indent=2)+'\n')


def mutations():
    # Move the worker retirement without changing its number of references.
    release = 'dpc_retire(1);'
    callback = 'if (job->func)'
    free = 'kfree(job);\n            '+release
    yield 'early-free', [(free,release+'\n            kfree(job);')]
    yield 'early-callback', [(callback,release+'\n            '+callback),(free,'kfree(job);')]
    yield 'early-post', [('sem_signal(&g_dpc_sem);\n    '+release,release+'\n    sem_signal(&g_dpc_sem);')]
    yield 'close-overwrite', [('__atomic_fetch_or(&g_dpc_activity, DPC_CLOSED, __ATOMIC_ACQ_REL);',
                               '__atomic_store_n(&g_dpc_activity, DPC_CLOSED, __ATOMIC_RELEASE);')]
    yield 'reopen-overwrite', [('__atomic_fetch_and(&g_dpc_activity, ~DPC_CLOSED, __ATOMIC_ACQ_REL);',
                                '__atomic_store_n(&g_dpc_activity, 0, __ATOMIC_RELEASE);')]
    yield 'allocation-leak', [('if (!job)\n    {\n        dpc_retire(2);','if (!job)\n    {')]
    test = '__atomic_fetch_add(&g_dpc_activity, 2, __ATOMIC_ACQ_REL) & DPC_CLOSED'
    yield 'stale-pin', [('if ('+test+')','if (('+test+') && false)')]


def run(out):
    env = dict(HOME=str(out),LC_ALL='C',PATH='/usr/bin:/bin',TMPDIR=str(out),
               ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    inputs = {k:sha((ROOT/k).read_bytes()) for k in
              (SOURCE,HEADER,HOST,'scripts/test-dpc-drain.py')}
    commands = []

    def call(tag, argv, kind='build'):
        proc = subprocess.run(argv,cwd=out,env=env,capture_output=True,timeout=30)
        (out/(tag+'.stdout')).write_bytes(proc.stdout)
        (out/(tag+'.stderr')).write_bytes(proc.stderr)
        commands.append(dict(tag=tag,argv=[str(a).replace(str(ROOT),'$TREE') for a in argv],
                             exit=proc.returncode,kind=kind,stdout=sha(proc.stdout),stderr=sha(proc.stderr)))
        if kind=='negative':
            check(proc.returncode==-signal.SIGABRT and b'-host.c:' in proc.stderr and
                  b'Assertion' in proc.stderr and not proc.stdout, tag+' missed its C assertion')
        else:
            check(proc.returncode==0 and not proc.stderr,
                  f'{tag} exit={proc.returncode} '+proc.stderr[:300].decode(errors='replace'))
            if kind=='positive':
                check(proc.stdout==EXPECTED.encode(),tag+' output mismatch')
        return proc.stdout.decode()

    def dependencies(path):
        names = (out/path).read_text().replace('\\\n',' ').split(':',1)[1]
        for item in shlex.split(names):
            source = Path(item).resolve()
            relative = str(source.relative_to(ROOT))
            digest = sha(source.read_bytes())
            check(inputs.setdefault(relative,digest)==digest,relative+' changed')

    try:
        compiler = call('gcc',['gcc','--version']).splitlines()[0]
        flags = ['gcc','-std=gnu11','-Wall','-Wextra','-Werror','-O2','-fno-pie',
                 '-fno-strict-aliasing','-DHOBBYOS_MAX_CPUS=2048u','-fno-omit-frame-pointer',
                 '-g','-ffile-prefix-map='+str(ROOT)+'=TREE']
        call('freestanding',[*flags,'-Wvla','-Wframe-larger-than=2048','-Wmissing-prototypes',
                             '-ffreestanding','-mcmodel=kernel','-mno-red-zone','-mgeneral-regs-only',
                             '-fno-pic','-fno-stack-protector','-fstack-usage','-MMD','-MF','dpc.d',
                             '-c',ROOT/SOURCE,'-o','dpc.o'])
        dependencies('dpc.d')
        frames = (out/'dpc.su').read_text().splitlines()
        check(frames and all(s.endswith('\tstatic') for s in frames),'dynamic stack frame')
        largest = max(int(s.split('\t')[1]) for s in frames)
        asm = call('assembly',['objdump','-dr','--no-show-raw-insn','dpc.o'])
        for name in ('dpc_close_admission','dpc_drained','dpc_reopen'):
            body = asm.split('<'+name+'>:\n',1)[1].split('\n\n',1)[0]
            check(not re.search(r'\b(callq?|pause|hlt|cli|sti)\b',body),name+' calls or waits')
        host = [*flags,'-no-pie','-pthread']
        executed = []
        for mode,opts in MODES.items():
            call(mode+'-build',[*host,*opts,'-MMD','-MF',mode+'.d',ROOT/HOST,'-o',mode])
            dependencies(mode+'.d')
            for n in range(20):
                tag = f'{mode}-{n:02d}'
                call(tag,['./'+mode],'positive')
                executed.append(tag)

        source = (ROOT/SOURCE).read_text()
        harness = (ROOT/HOST).read_text()
        check(harness.count('../'+SOURCE)==1,'host include')
        refused = {}
        for name,edits in mutations():
            candidate = source
            for original,changed in edits:
                check(candidate.count(original)==1,name+' mutation anchor')
                candidate = candidate.replace(original,changed)
            tag = 'mutant-'+name
            (out/(tag+'.c')).write_text(candidate)
            (out/(tag+'-host.c')).write_text(harness.replace('../'+SOURCE,tag+'.c'))
            call(tag+'-build',[*host,'-I',(ROOT/SOURCE).parent,tag+'-host.c','-o',tag])
            call(tag,['./'+tag],'negative')
            refused[name] = sha(candidate.encode())
        check(all(sha((ROOT/k).read_bytes())==v for k,v in inputs.items()),'changed inputs')
    finally:
        save(out/'commands.json',commands)
    result = dict(status='PASS_DPC_DRAIN',executions=len(executed),executed=executed,refused=refused,
                  modes=MODES,compiler=compiler,inputs=inputs,stack_max_bytes=largest,oracle=EXPECTED,
                  commands_sha256=sha((out/'commands.json').read_bytes()))
    save(out/'result.json',result)
    print(result['status'],'executions',len(executed),'mutants_refused',len(refused),'stack_max_bytes',largest)


def main():
    parser = argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    parser.add_argument('--output',required=True,type=Path,help='fresh directory outside source')
    out = parser.parse_args().output.resolve()
    check(not out.is_relative_to(ROOT),'output must be outside source')
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    out.mkdir(parents=True,exist_ok=False)
    try:
        run(out)
    except Exception as exc:
        save(out/'refusal.json',dict(status='REFUSED',error=str(exc)))
        print('REFUSED',exc,file=sys.stderr)
        return 1
    return 0


if __name__=='__main__':
    sys.exit(main())
