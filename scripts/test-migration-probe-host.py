#!/usr/bin/env python3
"""Run the actual migration probe with simulated scheduling and the real CPUID store."""
import argparse
from hashlib import sha256
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import zlib

ROOT = Path(__file__).resolve().parents[1]
READER = runpy.run_path(str(ROOT/'scripts/test-migration-probe.py'))
COMMANDS = Path('kernel/src/shell/commands')
PROBE = COMMANDS/'migration_probe.c'
HOST = Path('scripts/migration-probe-host.c')
MODEL = [Path('kernel/src/smp')/f'cpu_topology{x}.c' for x in ('','_decode')]
REQUIRED = {PROBE,HOST,*MODEL,Path('scripts/cpu-topology-host.c')}
READERS = {Path('scripts')/r for r in READER['SOURCES']} | {Path(__file__).resolve().relative_to(ROOT)}
MODES = dict(normal=[], ubsan=['-fsanitize=undefined','-fno-sanitize-recover=all'],
             asan=['-fsanitize=address','-fno-omit-frame-pointer'])
TOPOLOGY = {
    'pp': ((0,1),'siblings','P','P',2), 'pe': ((0,2),'cores','P','E',2),
    'ee': ((2,3),'cores','E','E',2), 'intel-b': ((0,1),'siblings','P','P',1),
    'amd': ((0,1),'unclassified','unclassified','unclassified',0),
    'unknown': ((0,1),'siblings','unclassified','unclassified',2),
    'homogeneous': ((0,1),'siblings','unclassified','unclassified',2),
    'wide': ((128,129),'siblings','unclassified','unclassified',2),
    'native': ((0,1),'siblings','P','P',2),
}
ENVIRONMENT = {
    'ambient':'available', 'ambient-model':'unavailable', 'ambient-brand':'unavailable',
    'ambient-vm':'unavailable', 'ambient-id':'unavailable', 'ambient-no-msr':'unavailable',
    'ambient-none':'unavailable', 'ambient-frequency':'partial', 'ambient-core':'partial',
    'ambient-fault':'unavailable', 'ambient-invalid':'partial', 'ambient-stalled':'partial',
    'ambient-no-base':'partial',
}
TOPOLOGY.update({name:TOPOLOGY['pe'] for name in ENVIRONMENT})
NEGATIVE = dict(period=14,asymmetry=14,epoch=15,regression=15,create=4,affinity=4,
                permit=7,slot=2,lifecycle=2)
CASES = (*TOPOLOGY,*NEGATIVE)
MUTANTS = (
    ('low-life','a.lifecycle_generation == b.lifecycle_generation',
     '(uint32_t)a.lifecycle_generation == (uint32_t)b.lifecycle_generation','lifecycle','verdict'),
    ('wrong-slot','t.slot != slot','slot >= g_cpu_count','slot','verdict'),
    ('permit','!= SEM_SIGNAL_WOKE_WAITER','> SEM_SIGNAL_ADDED_PERMIT','permit','verdict'),
    ('affinity','!memcmp(&mask, &policy.allowed, sizeof(mask))','policy.restricted','affinity','verdict'),
    ('epoch','clocksource_epoch() != p->epoch','!clocksource_epoch()','epoch','verdict'),
    ('regression',' || timer.timestamp_regressions','','regression','verdict'),
    ('smt','if (sibling != task_mask_has(&topology[1].domains[CPU_TOPOLOGY_SMT], a)) return false;',
     'sibling = task_mask_has(&topology[1].domains[CPU_TOPOLOGY_SMT], a);','asymmetry','verdict'),
    ('idle','s->switches_before == s->switches_after','s->switches_after != 0','pp','idle_handoff'),
    ('types','if (cpu->core_type_raw == 0x20) return EFFICIENCY;',
     'if (cpu->core_type_raw == 0x20) return PERFORMANCE;', 'pe','peer_type'),
    ('invent-smt','else p->relation = UNKNOWN_RELATION;', 'else p->relation = OTHER_CORE;', 'amd','relation'),
    ('virtual-msr','if (c & (1u<<31)) return "hypervisor";','if (0) return "hypervisor";',
     'ambient-vm','unadvertised_msr'),
    ('model-msr','(s->signature & 0xfffffff0u) != 0x00090670u','false',
     'ambient-model','unadvertised_msr'),
    ('early-read','environment_sample(g,0);','environment_sample(g,0); environment_sample(g,1);',
     'ambient','inside_group'),
    ('unadvertised-thermal','if (a & 1u) s->advertised','if (1) s->advertised',
     'ambient-frequency','unexpected_target'),
)


def check(condition, label):
    if not condition:
        raise ValueError(label)


def source(old, new):
    original = (ROOT/PROBE).read_text()
    check(original.count(old)==1, 'ambiguous mutation '+old)
    return original.replace(old,new)


def meters(case,text,raw,result):
    read = READER['environment']
    env = read(text,raw,result)
    status = ENVIRONMENT.get(case,'available' if case=='native' else 'unavailable')
    check(env['status']==status and len(env['windows'])==6,'environment status '+case)
    for window in env['windows']:
        check(window['status']==status,'mixed environment '+case)
        e = window['slot']==2
        mhz = (3000 if e else 4800) if case in ('ambient','native','ambient-frequency','ambient-invalid') else None
        check(window['active_khz_estimate']==(mhz*1000 if mhz else None),'frequency '+case)
        for i,key in enumerate(('opening','closing')):
            row = window[key]
            thermal = case in ('ambient','native','ambient-core','ambient-stalled','ambient-no-base')
            check(row['core_c']==((51 if e else 55)+i if thermal else None),'core temperature '+case)
            check(row['package_c']==(57+i if thermal and case!='ambient-core' else None),
                  'package temperature '+case)
    lines = [s for s in text.splitlines() if s.startswith('[CPU_ENV]')]
    legacy = ''.join(s for s in text.splitlines(True) if '[CPU_ENV]' not in s)
    check(READER['serial'](legacy)==raw and read(legacy,raw,result,False)['reason']=='not_recorded',
          'legacy replay')
    damaged = [legacy,text.replace(lines[0]+'\n',''),text.replace(lines[0],lines[1]),
               text.replace(lines[1],lines[1]+'0')]
    if case=='ambient':
        for name,bad in [('slot','2'),('apic','15'),('sig','b0671'),('probe','100000000'),
                         ('advertised','1'),('read','0'),('last',str(env['windows'][0]['closing']['last']))]:
            body = re.sub(r' '+name+r'=\S+',f' {name}={bad}',lines[0].split(' crc=')[0])
            damaged.append(text.replace(lines[0],body+f' crc={zlib.crc32(body.encode()):x}'))
    for bad in damaged:
        try:
            read(bad,raw,result)
        except RuntimeError:
            continue
        raise RuntimeError('accepted damaged environment '+case)
    return len(damaged)


def replay(folder):
    def output(label, reason=None):
        status = json.loads((folder/(label+'.json')).read_text())['status']
        out = (folder/(label+'.stdout')).read_text()
        err = (folder/(label+'.stderr')).read_text()
        check(status == int(bool(reason)) and err == (f'MIGRATION_FAIL {reason}\n' if reason else ''),
              'status or stderr '+label)
        return out

    hashes = json.loads((folder/'sources.json').read_text())
    check({str(f) for f in REQUIRED|READERS} <= hashes.keys(), 'missing source')
    for filename, digest in hashes.items():
        path = (ROOT/filename).resolve()
        check(path.is_relative_to(ROOT) and sha256(path.read_bytes()).hexdigest()==digest,
              'source drift '+filename)
    controls = []
    for mode in MODES:
        check(not output(mode+'-build'), 'compiler output')
        for case in CASES:
            text = output(mode+'-'+case)
            if case in NEGATIVE:
                check(text == ('' if NEGATIVE[case]==14 else '[MIGRATION] BEGIN\n')+
                      f'[MIGRATION] REFUSED reason={NEGATIVE[case]}\n', 'bad refusal '+case)
                continue
            pair,relation,t0,t1,provider = TOPOLOGY[case]
            raw = READER['serial'](text)
            result = READER['decode'](raw,pair)
            check(result['relation'] == relation and [e['kind'] for e in result['endpoints']] == [t0,t1]
                  and all(e['source'] == provider for e in result['endpoints']) and
                  result['source'] == (4 if case=='native' or case in ENVIRONMENT else 2), 'classification '+case)
            refusals = READER['challenge'](raw,pair)
            rejected_meters = meters(case,text,raw,result)
            for bad in (text.replace('offset=64 ','offset=0 '), text.replace('data=01','data=02',1),
                        text.split('[MIGRATION] COMPLETE')[0],text+text):
                try:
                    READER['serial'](bad)
                except RuntimeError:
                    refusals += 1
                else:
                    raise RuntimeError('accepted serial drift')
            controls.append(dict(case=case,mode=mode,refusals=refusals,environment_refusals=rejected_meters,
                                 sha256=sha256(raw).hexdigest()))
    for label,old,new,_,reason in MUTANTS:
        check((folder/(label+'.c')).read_text() == source(old,new), 'mutant source '+label)
        check(not output(label+'-build'), 'mutant compiler output')
        output(label,reason)
    return dict(status='PASS_MIGRATION_HOST',executions=len(CASES)*len(MODES),cases=list(CASES),
                modes=list(MODES),mutants=[x[0] for x in MUTANTS],controls=controls)


def run(folder):
    folder.mkdir(parents=True,exist_ok=False)
    env = dict(os.environ,LC_ALL='C',TMPDIR=str(folder),
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    gcc = ['gcc','-std=gnu11','-O2','-fno-builtin','-no-pie','-Wall','-Wextra','-Werror','-pthread',
           '-Wl,--gc-sections','-fdata-sections','-ffunction-sections','-DHOBBYOS_SCALING_PROBE=1',
           '-DHOBBYOS_SELFTEST=1','-DHOBBYOS_LOCK_VALIDATOR=1','-DHOBBYOS_IRQ_LATENCY=0',
           '-iquote',str(COMMANDS)]
    deps = subprocess.check_output([*gcc,'-MM','-MT','unit',HOST,*MODEL],cwd=ROOT,env=env,text=True)
    files = {(ROOT/x).resolve().relative_to(ROOT) for x in deps.split() if x.endswith(('.c','.h'))}
    check(REQUIRED <= files,'dependencies')
    hashes = {str(f):sha256((ROOT/f).read_bytes()).hexdigest() for f in sorted(files|READERS)}
    (folder/'sources.json').write_text(json.dumps(hashes,indent=2)+'\n')

    def execute(label, args, expected=0):
        argv = list(map(str,args))
        result = subprocess.run(argv,capture_output=True,timeout=50,cwd=ROOT,env=env)
        (folder/(label+'.stdout')).write_bytes(result.stdout)
        (folder/(label+'.stderr')).write_bytes(result.stderr)
        (folder/(label+'.json')).write_text(json.dumps(dict(argv=argv,status=result.returncode))+'\n')
        check(result.returncode == expected, label+': '+result.stderr.decode()[-500:])

    for mode,options in MODES.items():
        binary = folder/mode
        execute(mode+'-build', [*gcc,*options,HOST,*MODEL,'-o',binary])
        for case in CASES:
            execute(mode+'-'+case,[binary,case])
    for label,old,new,case,_ in MUTANTS:
        altered,binary = folder/(label+'.c'),folder/label
        altered.write_text(source(old,new))
        execute(label+'-build', [*gcc,f'-DPROBE_SOURCE="{altered}"',HOST,*MODEL,'-o',binary])
        execute(label,[binary,case],1)
    result = replay(folder)
    (folder/'receipt.json').write_text(json.dumps(result,indent=2)+'\n')
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(allow_abbrev=False,description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument('--output',type=Path)
    action.add_argument('--replay',type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    if args.output:
        result = run(args.output.resolve())
    else:
        result = replay(args.replay.resolve())
        check(result == json.loads((args.replay/'receipt.json').read_text()), 'different receipt')
    print(result['status'],result['executions'],len(result['mutants']),len(result['controls']))
