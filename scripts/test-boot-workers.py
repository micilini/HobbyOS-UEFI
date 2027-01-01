#!/usr/bin/env python3
"""Guarded worker stacks with the UART reader and architecture observer."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import per_cpu_evidence as V

PROFILES = {'default': (8, []), 'serial': (9, ['SERIAL_CONSOLE']),
            'arch': (9, ['ARCH_TEST']), 'both': (10, ['SERIAL_CONSOLE','ARCH_TEST'])}
HEADER = 'kernel/src/memory/stack_domain.h'


def run(out):
    out=out.resolve()
    out.mkdir(parents=True,exist_ok=False)
    stack=V.module('stack-guard-host')
    text,receipt=stack.paging_source()
    (out/'stack-paging-extracted.h').write_text(text)
    sources=['scripts/boot-workers-host.c',*[p for p in stack.SUBJECTS['runtime']
                                          if p!='scripts/stack-runtime-host.c']]
    files=sources+['scripts/stack-runtime-host.c','kernel/src/memory/kernel_stack.c',
                   'scripts/test-boot-workers.py','scripts/stack-guard-host.py',HEADER]
    files+=sorted(str(p) for root in ('kernel','shared') for p in Path(root).rglob('*.h'))
    def inventory():
        return {p:hashlib.sha256(Path(p).read_bytes()).hexdigest() for p in files}
    initial=inventory()
    rows=[]
    env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    def call(label,argv,expected=b'',refusal=None):
        r=subprocess.run(argv,capture_output=True,timeout=100,env=env)
        (out/(label+'.stdout')).write_bytes(r.stdout)
        (out/(label+'.stderr')).write_bytes(r.stderr)
        rows.append(dict(argv=argv,exit=r.returncode,label=label))
        if refusal:
            ok=r.returncode==1 and not r.stdout and refusal in r.stderr
        else:
            ok=r.returncode==0 and not r.stderr and r.stdout==expected
        if not ok:
            raise ValueError((label,r.returncode,r.stdout,r.stderr[-1200:]))

    for profile,(n,features) in PROFILES.items():
        flags=['-DHOBBYOS_'+f+'=1' for f in features]
        if features:
            flags+=['-DHOBBYOS_SELFTEST=1']
        for mode,extra in stack.MODES.items():
            label=profile+'-'+mode
            binary=out/label
            command=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
                     '-ffunction-sections','-fdata-sections','-I'+str(out),*flags,*extra,*sources,
                     '-Wl,--gc-sections']
            call(label+'-compile',command+['-o',str(binary)])
            call(label,[str(binary)],f'BOOT_WORKERS PASS count={n} rollback={n} reaper_orders=2\n'.encode())
            if mode=='normal':
                for delta,reason in [(-1,b'missing prepared stack for usb-activation'),(1,b'!kernel_stack_acquire(&extra')]:
                    fault=out/(label+f'-fault{delta:+d}')
                    replacement=fault.with_suffix('.h')
                    replacement.write_text(f'#include "{Path(HEADER).resolve()}"\n'
                                           f'#undef STACK_PREPARED_TASKS\n#define STACK_PREPARED_TASKS {n+delta}u\n')
                    call(fault.name+'-compile',command+['-include',str(replacement),'-o',str(fault)])
                    call(fault.name,[str(fault)],refusal=reason)
    if initial!=inventory():
        raise ValueError('source changed')
    result=dict(status='PASS',executions=12,refused=8,profiles=PROFILES,commands=rows,
                paging_source=receipt,inputs=initial)
    (out/'receipt.json').write_text(json.dumps(result,indent=2)+'\n')
    print('BOOT_WORKERS PASS profiles=4 modes=3 controls=8')


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output',type=Path,required=True)
    run(parser.parse_args().output)
