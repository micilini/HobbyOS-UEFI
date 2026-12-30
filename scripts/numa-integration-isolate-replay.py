#!/usr/bin/env python3
"""C16-A filesystem-confined replay; includes /proc for the hosted sanitizer runtime.

This is not network or namespace isolation. Original source reads are denied
in both the parent and a child, including through /proc/self/root.
"""
import argparse
import ctypes
import errno
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import validation_resources as resources


class Ruleset(ctypes.Structure):
    _fields_=[('handled_access_fs',ctypes.c_uint64)]


class Beneath(ctypes.Structure):
    _pack_=1
    _fields_=[('allowed_access',ctypes.c_uint64),('parent_fd',ctypes.c_int32)]


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--bundle',type=Path,required=True)
    p.add_argument('--output-root',type=Path,required=True)
    p.add_argument('--original-file',type=Path,required=True)
    a=p.parse_args();bundle=a.bundle.resolve();output=a.output_root.resolve();original=a.original_file.resolve()
    assert platform.machine()=='x86_64' and bundle.is_dir() and not output.exists()
    assert not original.is_relative_to(bundle) and not bundle.is_relative_to(output) and not output.is_relative_to(bundle)
    before=hashlib.sha256(original.read_bytes()).hexdigest()
    launcher=hashlib.sha256(Path(__file__).read_bytes()).hexdigest()
    output.mkdir();(output/'tmp').mkdir()
    resources.configure_scratch(output/'tmp')
    resources.admit(output,stages={'replay':{'state':'MISSING','reason':'fresh extracted C16-A replay'}},
        durable={'replay':2048*resources.MIB},temporary=128*resources.MIB,
        minimum=resources.NATIVE_FLOOR,scratch_path=output/'tmp',working_path=output/'tmp',purpose='before-C16-A-replay')
    libc=ctypes.CDLL(None,use_errno=True);libc.syscall.restype=ctypes.c_long
    def call(number,*values):
        result=libc.syscall(number,*values)
        if result<0:raise OSError(ctypes.get_errno(),os.strerror(ctypes.get_errno()))
        return result
    abi=call(444,0,0,1);assert abi>=3
    handled=(1<<15)-1;rules=Ruleset(handled)
    fd=call(444,ctypes.byref(rules),ctypes.sizeof(rules),0)
    read=(1<<0)|(1<<2)|(1<<3)
    allowed=[('/usr',read),('/etc',read),('/proc',read),(str(bundle),read),(str(output),handled),
             ('/dev/null',(1<<1)|(1<<2)),('/dev/urandom',1<<2)]
    for name,rights in allowed:
        pathfd=os.open(name,os.O_PATH|os.O_CLOEXEC)
        try:call(445,fd,1,ctypes.byref(Beneath(rights,pathfd)),0)
        finally:os.close(pathfd)
    if libc.prctl(38,1,0,0,0)!=0:raise OSError(ctypes.get_errno(),'no_new_privs')
    call(446,fd,0);os.close(fd)
    aliases=[str(original),'/proc/self/root'+str(original)]
    for name in aliases:
        try:Path(name).read_bytes()
        except PermissionError as exc:assert exc.errno==errno.EACCES
        else:raise AssertionError('Original project readable: '+name)
    code='from pathlib import Path; import errno,sys\nfor p in sys.argv[1:]:\n try: Path(p).read_bytes()\n except PermissionError as e: assert e.errno==errno.EACCES\n else: raise AssertionError("Original project readable in child")\n'
    subprocess.run([sys.executable,'-B','-c',code,*aliases],cwd=bundle,check=True,timeout=10)
    receipt=dict(status='PASS_ORIGINAL_READS_DENIED_PARENT_AND_CHILD',landlock_abi=abi,
                 original_file=str(original),original_sha256=before,launcher_sha256=launcher,
                 allowed_filesystem_paths=allowed,aliases_tested=aliases,network_namespace_isolated=False,
                 namespace_isolated=False)
    (output/'confinement.json').write_text(json.dumps(receipt,indent=2)+'\n')
    env=dict(os.environ,TMPDIR=str(output/'tmp'),PYTHONDONTWRITEBYTECODE='1',
             ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    argv=[sys.executable,'-B',str(bundle/'source/scripts/numa_integration_replay.py'),'--bundle',str(bundle),'--output',str(output/'replay')]
    result=subprocess.run(argv,cwd=bundle,env=env)
    (output/'exit.json').write_text(json.dumps(dict(argv=argv,exit=result.returncode),indent=2)+'\n')
    return result.returncode


if __name__=='__main__':
    raise SystemExit(main())
