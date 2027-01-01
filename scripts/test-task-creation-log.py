#!/usr/bin/env python3
"""Check actual formatting and UART submission of the post-unlock task creation message."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess


def run(out):
    out=out.resolve()
    out.mkdir(parents=True,exist_ok=False)
    source=Path('kernel/src/core/scheduler.c')
    host='scripts/task-creation-log-host.c'
    formatter='kernel/src/libc/string.c'
    def inputs():
        return {str(f):hashlib.sha256(f.read_bytes()).hexdigest() for f in
                (source,Path(host),Path(formatter),Path('kernel/src/libc/string.h'),Path('scripts')/Path(__file__).name)}
    before=inputs()
    s=source.read_text()
    fn=s[s.index('bool thread_create_ex_handle('):s.index('bool thread_create_named_with_class_flags_handle(')]
    body=fn[fn.rindex('    irq_restore(lock_flags);')+len('    irq_restore(lock_flags);'):fn.rindex('    return true;')]
    if fn.rindex('scheduler_coordination_unlock();')>fn.rindex('    irq_restore(lock_flags);'):
        raise ValueError('report before unlock')
    prefix='''static void publish(uint64_t id,const char *log_name,uint32_t log_flags,int log_class)
{
    struct { uint64_t id; } handle={id};
'''
    rows={}
    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    def execute(case,code,flags,negative=False):
        folder=out/case
        folder.mkdir()
        (folder/'creation.inc').write_text(prefix+code+'\n}\n')
        binary=folder/'host'
        cmd=['gcc','-std=gnu11','-Wall','-Wextra','-Werror','-O2','-fno-pie','-no-pie',
             '-fno-builtin',*flags,'-I',str(folder),host,formatter,'-o',str(binary)]
        subprocess.run(cmd,check=True,timeout=45)
        r=subprocess.run([str(binary)],env=env,capture_output=True,timeout=20)
        (folder/'stdout').write_bytes(r.stdout)
        (folder/'stderr').write_bytes(r.stderr)
        if negative:
            ok=r.returncode==1 and r.stderr.startswith(b'creation report mismatch') and not r.stdout
        else:
            ok=not r.returncode and r.stdout==b'TASK_CREATE_LOG PASS reports=3 silent=3\n' and not r.stderr
        if not ok:
            raise ValueError((case,r.returncode,r.stdout,r.stderr))
        rows[case]=dict(exit=r.returncode,command=cmd)
    for mode,flags in [('normal',[]),('asan',['-fsanitize=address']),
                       ('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all'])]:
        execute(mode,body,flags)
    for name,old,new in [('split','serial_write_all(n>0','serial_write_all(""); serial_write_all(n>0'),
                         ('short','char line[160]','char line[100]'),
                         ('silent','if (!__atomic_load_n','if (__atomic_load_n'),
                         ('flags','%016llX','%016llx')]:
        if body.count(old)!=1:
            raise ValueError(name)
        execute(name,body.replace(old,new),[],True)
    if before!=inputs():
        raise ValueError('changed sources')
    (out/'receipt.json').write_text(json.dumps(dict(inputs=before,rows=rows,status='PASS'),indent=2)+'\n')
    print('TASK_CREATE_LOG PASS cases=18 negatives=4')


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    run(parser.parse_args().output)
