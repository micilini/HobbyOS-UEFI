#!/usr/bin/env python3
"""One intrusive early-binding negative using the native VM collector."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import time
import memory_evidence as E
import per_cpu_evidence as V

DEBUGGER='''set pagination off
set confirm off
set breakpoint pending off
python
import gdb,json
layout=LAYOUT_DATA
def address(symbol):return int(gdb.parse_and_eval('(unsigned long long)&'+symbol))
def read_value(address,size):return int.from_bytes(gdb.selected_inferior().read_memory(address,size).tobytes(),'little')
def word(symbol):return read_value(address(symbol),layout['word_size'])
class RejectBinding(gdb.Breakpoint):
 def stop(self):
  slot=int(gdb.parse_and_eval('$rdi'))&0xffffffff
  area=address('g_cpu_local')+slot*layout['area_size']
  row=dict(slot=slot,base=int(gdb.parse_and_eval('$gs_base'))&((1<<64)-1),bound=read_value(area+layout['bound'],layout['word_size']),prepared=word('g_cpu_local_prepared'),cpus=word('g_cpu_count'))
  assert row['cpus']==4 and row['prepared']==1 and row['bound']==0 and row['base']==0
  gdb.selected_inferior().write_memory(area+layout['self'],bytes(layout['pointer_size']))
  row['injected_self']=read_value(area+layout['self'],layout['pointer_size'])
  gdb.write('EARLY_BINDING_INJECTION '+json.dumps(row)+'\\n');self.enabled=False;return False
class PanicTargets(gdb.Breakpoint):
 def stop(self):
  count=word('g_cpu_count');base=address('g_cpus')
  rows=[dict(slot=i,state=read_value(base+i*layout['cpu_size']+layout['state'],layout['word_size']),apic=read_value(base+i*layout['cpu_size']+layout['apic'],layout['word_size'])) for i in range(count)]
  gdb.write('EARLY_PANIC_TARGETS '+json.dumps(rows)+'\\n');return False
RejectBinding('cpu_local_bind',internal=True)
PanicTargets('lapic_send_broadcast_halt',internal=True)
gdb.Breakpoint('panic_do_action',internal=True)
end
continue
python
assert int(gdb.parse_and_eval('$pc'))==address('panic_do_action')
gdb.write('EARLY_DUMP_COMPLETED_ACTION_BOUNDARY\\n')
end
info registers rip gs_base cr3 eflags
thread apply all info registers rip cs cr3 gs_base
delete breakpoints
disconnect
quit
'''


def read(path):return json.loads(Path(path).read_text())


def predicate(serial,trace,debugger):
    def records(prefix):
        return [json.loads(line[len(prefix):]) for line in debugger.splitlines() if line.startswith(prefix)]
    injection=records('EARLY_BINDING_INJECTION ');targets=records('EARLY_PANIC_TARGETS ')
    E.require(len(injection)==1 and injection[0]['cpus']==4 and injection[0]['prepared']==1 and
        injection[0]['bound']==0 and injection[0]['base']==0 and injection[0]['injected_self']==0,
        'EARLY_BINDING_INJECTION_MISSING')
    E.require(len(targets)==1 and len(targets[0])==4 and {r['slot'] for r in targets[0]}==set(range(4)) and
        len({r['apic'] for r in targets[0]})==4 and all(r['state']==1 for r in targets[0]),
        'EARLY_PANIC_TARGET_POPULATION')
    E.require('BSP CPU-local binding failed' in serial and serial.count('[PANIC][DUMP_BEGIN]')==1 and
        serial.count('[PANIC][DUMP_END] status=complete channel=serial')==1 and
        'EARLY_DUMP_COMPLETED_ACTION_BOUNDARY' in debugger,'EARLY_PANIC_DUMP_INCOMPLETE')
    E.require('Triple fault' not in trace and 'v=02 e=' not in trace and 'v=08 e=' not in trace,
        'EARLY_PANIC_FIRMWARE_FAULT')
    E.require('[CPU_LOCAL][BIND]' not in serial and '[BOOT][RUNTIME_READY]' not in serial,
        'EARLY_PANIC_NOT_EARLY')
    return {'injection':injection[0],'targets':targets[0],'complete_dump':True,
            'authority':'Intrusive early-boot guard and emergency path; no ordinary boot or temporal credit.'}


def collector_exit(vm, commands, other_stop):
    stops=[row for row in commands if row['name']=='stop']
    E.require(not other_stop and len(stops)==1 and
              stops[0]['argv']==['scripts/qemu-agent.sh','stop'] and stops[0]['exit_status']==0 and
              vm['cleanup'] and 'cleanup_error' not in vm and
              vm['started_ns'] < stops[0]['start_ns'] < stops[0]['end_ns'] <=
              vm.get('exit_wait_started_ns',0) <= vm.get('exit_observed_ns',0) <= vm['finished_ns'],
              'EARLY_PANIC_COLLECTOR_EXIT')


def verify(evidence):
    out=evidence/'local-early-panic-layout';native=out/'native';candidate=evidence/'candidates/selftest'
    V.module('stack-guard-gate').G.verify_local_candidate(candidate)
    result=read(out/'capture.json');vm=read(native/'result.json');launch=read(native/'launch.json')
    E.require(result['gdb_exit']==0 and result['collector_exit']==1 and vm['status']=='FAIL' and vm['cleanup'],
        'EARLY_PANIC_NATIVE_ROLE')
    E.require(vm['candidate_id']==E.identity(read(candidate/'candidate.json')) and
        vm['vm_id']==launch['vm_id']==result['vm_id'] and vm['boot_id']==launch['boot_id']==result['boot_id'] and
        vm['readback'] and vm['trace_enabled'] and vm['cache_profile']=='no-lines',
        'EARLY_PANIC_VM_IDENTITY')
    E.require('-S' in launch['argv'] and '-no-reboot' in launch['argv'],'EARLY_PANIC_LAUNCH_MODE')
    layout=read(out/'layout.json')
    E.require(layout['source_sha256']==E.sha(E.ROOT/'scripts/per-cpu-readback-layout.c') and
        layout['header_sha256']==E.sha(E.ROOT/'kernel/src/smp/cpu_local.h') and
        layout['topology_sha256']==E.sha(E.ROOT/'kernel/src/smp/smp_topology.h') and
        layout['binary_sha256']==E.sha(out/'layout') and layout['compile_exit']==0,
        'EARLY_PANIC_LAYOUT_SOURCE')
    decoded=json.loads(subprocess.check_output([str(out/'layout')],text=True))
    E.require(decoded==layout['values'],'EARLY_PANIC_LAYOUT_REPLAY')
    serial=(native/'qemu-serial.log').read_text();trace=(native/'qemu-trace.log').read_text()
    debugger=(out/'debugger.log').read_text()
    proof=predicate(serial,trace,debugger)
    commands=[json.loads(line) for line in (native/'commands.jsonl').read_text().splitlines()]
    collector_exit(vm,commands,(out/'stop-qmp.jsonl').exists())
    cases=[('missing-injection',serial,trace,debugger.replace('EARLY_BINDING_INJECTION ','REMOVED '),'EARLY_BINDING_INJECTION_MISSING'),
        ('missing-dump',serial.replace('[PANIC][DUMP_END] status=complete channel=serial',''),trace,debugger,'EARLY_PANIC_DUMP_INCOMPLETE'),
        ('firmware-fault',serial,trace+'\nTriple fault\n',debugger,'EARLY_PANIC_FIRMWARE_FAULT'),
        ('wrong-context',serial+'\n[CPU_LOCAL][BIND]\n',trace,debugger,'EARLY_PANIC_NOT_EARLY')]
    rejected=[]
    for name,s,t,d,expected in cases:
        reason=None
        try:predicate(s,t,d)
        except ValueError as error:reason=str(error)
        E.require(reason==expected,'EARLY_PANIC_NEGATIVE_UNRELATED: '+name)
        rejected.append({'name':name,'reason':reason})
    for name,changed,steps,other in [
        ('competing-stop',vm,commands,True),
        ('second-stop',vm,commands+commands,False),
        ('stop-error',vm,[dict(c,exit_status=1) if c['name']=='stop' else c for c in commands],False),
        ('missing-exit',dict(vm,exit_observed_ns=0),commands,False)]:
        try:collector_exit(changed,steps,other)
        except ValueError as exc:
            E.require(str(exc)=='EARLY_PANIC_COLLECTOR_EXIT','EARLY_PANIC_EXIT_CAUSE')
            rejected.append(dict(name=name,reason=str(exc)))
        else:raise ValueError('EARLY_PANIC_FALSE_EXIT '+name)
    for name,digest in result['files'].items():E.require(E.sha(out/name)==digest,'EARLY_PANIC_RAW_HASH')
    return {'status':'PASS','boots':1,'ordinary_credit':0,'proof':proof,'negatives':rejected,
            'vm_id':vm['vm_id'],'boot_id':vm['boot_id'],'native_result':'FAIL is expected before runtime-ready; original status preserved.'}


def run(evidence):
    out=evidence/'local-early-panic-layout';candidate=evidence/'candidates/selftest'
    if (out/'capture.json').exists():return verify(evidence)
    E.require(not out.exists(),'Early panic attempt is incomplete; diagnose before any successor')
    out.mkdir();native=out/'native'
    previous=evidence/'local-early-panic';history=None
    if previous.exists():
        record=read(previous/'capture.json');text=(previous/'debugger.log').read_text()
        E.require("'g_cpu_local' has unknown type; cast it to its declared type" in text and
            'EARLY_BINDING_INJECTION ' not in text and read(previous/'native/result.json')['cleanup'],
            'EARLY_PANIC_PREDECESSOR_NOT_LAYOUT_FAILURE')
        history={'path':previous.name,'receipt_sha256':E.sha(previous/'capture.json'),
            'vm_id':record['vm_id'],'boot_id':record['boot_id'],'valid_credit':0,
            'diagnosis':'The frozen ELF has symbols without C debug types. The injection never happened. Use offsets generated from the actual headers; verify the action PC before emitting its marker.'}
    E.write(out/'plan.json',{'schema':2,'boots':1,'profile':'q35-tcg-smp4-no-lines-2G',
        'candidate_id':E.identity(read(candidate/'candidate.json')),'build_inputs':E.identity(E.manifest()),
        'injection':'Clear only the unbound BSP area self pointer at the binding entry, after verifying GS=0 and local bound=0.',
        'capture':'Debugger disconnects at the complete dump. The native collector owns the only stop and observes exit on its original pidfd.',
        'deadline_seconds':90,'ordinary_credit':0,'predecessor':history,
        'stop':'One explicitly diagnosed layout successor; no automatic replacement. No timeout extension.'})
    source=E.ROOT/'scripts/per-cpu-readback-layout.c';binary=out/'layout'
    argv=['gcc','-std=gnu11','-O2','-Wall','-Wextra','-Werror',str(source),'-o',str(binary)]
    built=subprocess.run(argv,capture_output=True,text=True);(out/'layout-build.log').write_text(built.stdout+built.stderr)
    E.require(built.returncode==0,'EARLY_PANIC_LAYOUT_BUILD')
    values=json.loads(subprocess.check_output([str(binary)],text=True))
    E.write(out/'layout.json',{'argv':argv,'compile_exit':built.returncode,'values':values,
        'source_sha256':E.sha(source),'header_sha256':E.sha(E.ROOT/'kernel/src/smp/cpu_local.h'),
        'topology_sha256':E.sha(E.ROOT/'kernel/src/smp/smp_topology.h'),'binary_sha256':E.sha(binary)})
    argv=['python3','-B','scripts/memory-qemu.py','--candidate',str(candidate),'--evidence',str(native),
          '--machine','q35','--accel','tcg','--smp','4','--cache-profile','no-lines','--serial-backend','file',
          '--readback','--fault-trace','--command','cpulocal check']
    record={'argv':argv}
    with (out/'collector.log').open('wb') as log:
        process=subprocess.Popen(argv,env=dict(os.environ,QEMU_START_PAUSED='1'),stdout=log,stderr=subprocess.STDOUT)
        try:
            deadline=time.monotonic()+30
            while not (native/'boot-receipt.json').exists():
                E.require(process.poll() is None and time.monotonic()<deadline,'EARLY_PANIC_LAUNCH_UNAVAILABLE')
                time.sleep(.05)
            launch=read(native/'launch.json');record.update(vm_id=launch['vm_id'],boot_id=launch['boot_id'])
            runtime=Path(launch['argv'][launch['argv'].index('-chardev')+1].split('path=',1)[1].split(',',1)[0]).parent
            script=out/'debugger.gdb'
            script.write_text('target remote '+str(runtime/'gdb.sock')+'\n'+DEBUGGER.replace('LAYOUT_DATA',repr(values)))
            with (out/'debugger.log').open('wb') as stream:
                debug=subprocess.run(['gdb','-q','-nx','-batch','-x',str(script),str(candidate/'kernel.elf')],
                    stdout=stream,stderr=subprocess.STDOUT,timeout=90)
            record['gdb_exit']=debug.returncode
            # The collector already owns a pidfd. A second quit can invalidate
            # its live process check between reading the PID and opening it.
        except Exception as error:record['error']=str(error)
        record['collector_exit']=process.wait(timeout=270)
    record['files']={p.relative_to(out).as_posix():E.sha(p) for p in out.rglob('*') if p.is_file()}
    E.write(out/'capture.json',record)
    result=verify(evidence);E.write(out/'proof.json',result);return result


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--evidence',type=Path,required=True);p.add_argument('--verify',action='store_true')
    a=p.parse_args();V.module('per-cpu-area').environment()
    print(json.dumps(verify(a.evidence.resolve()) if a.verify else run(a.evidence.resolve()),sort_keys=True))
