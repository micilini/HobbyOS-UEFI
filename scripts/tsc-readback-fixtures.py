#!/usr/bin/env python3
"""Causal mutations of the actual stopped-guest native-clock evidence.

Synthetic files are rebound after mutation so the semantic decoder, rather
than a stale digest, must reject the changed field. No VM is executed here.
"""
import json
from pathlib import Path
import shutil
import tempfile
import memory_evidence as E
import tsc_readback as R
import tsc_evidence as T
import clocksource_evidence as C


INPUTS=('scripts/tsc-readback-fixtures.py','scripts/tsc_readback.py',
        'scripts/tsc-readback-layout.c','scripts/tsc_evidence.py',
        'kernel/src/core/tsc_clocksource.c','kernel/src/core/tsc_qualification.h')


def read(path):return json.loads(Path(path).read_text())
def write(path,value):path.write_bytes(E.canonical(value))


def input_names(source):
    receipt=read(source/'native-clock-readback.json')
    names=['native-clock-readback.json','native-clock-readback.gdb','result.json',
           'candidate.json','symbols.txt','elf-facts.json','commands.jsonl','qemu-serial.log']
    names += [r['file'] for r in receipt['captures']]
    if receipt.get('end')=='disconnect':names.append('native-clock-stopped.jsonl')
    return names


def copy_inputs(source,target):
    target.mkdir()
    for name in input_names(source):shutil.copyfile(source/name,target/name)


def field(directory,symbol,offset,size,number):
    path=directory/(symbol+'.bin');raw=bytearray(path.read_bytes())
    raw[offset:offset+size]=number.to_bytes(size,'little');path.write_bytes(raw)
    receipt=read(directory/'native-clock-readback.json')
    next(r for r in receipt['captures'] if r['symbol']==symbol)['sha256']=E.sha(path)
    write(directory/'native-clock-readback.json',receipt)


def update(directory,file,change):
    path=directory/file;value=read(path);change(value);write(path,value)


def controls(seeds):
    selections={name:C.boot((directory/'qemu-serial.log').read_text(),4,4)
                for name,directory in seeds.items()}
    arm=T.records((seeds['counter']/'qemu-serial.log').read_text().splitlines(),'[TSC_FAULT_ARM]')[0]
    checks={'healthy':lambda d:R.verify(d,selections['healthy']),
            'counter':lambda d:R.failure(d,selections['counter'],arm,1,10),
            'pause':lambda d:R.pause_failure(d,selections['pause'])}
    positives={name:checks[name](path) for name,path in seeds.items()}
    facts=read(seeds['healthy']/'native-clock-readback.json')['layout'];results=[]
    cpu=next(r['cpu'] for r in positives['healthy']['cpus'] if not r['busy'])
    stride=facts['cpu']['size'];fault=read(seeds['counter']/'native-clock-readback.json')['layout']
    slot=arm['cpu']

    def case(name,role,reason,mutation):
        with tempfile.TemporaryDirectory(prefix='native-clock-byte-negative-') as temporary:
            area=Path(temporary)/'evidence';copy_inputs(seeds[role],area);mutation(area)
            try:checks[role](area)
            except ValueError as error:E.require(str(error)==reason,'TSC_READBACK_FIXTURE_CAUSE: '+name+': '+str(error))
            else:raise ValueError('TSC_READBACK_FIXTURE_ACCEPTED: '+name)
        results.append({'name':name,'role':role,'reason':reason})

    def local(d,key,value):
        off,size=facts['cpu'][key];field(d,'g_tsc_cpu',cpu*stride+off,size,value)
    def record(d,key,value):field(d,'g_tsc_fault_record',*fault['fault'][key],value)
    case('wrong-source','healthy','TSC_READBACK_SELECTED_STATE',lambda d:field(d,'g_source',0,4,2))
    case('recycled-epoch','healthy','TSC_READBACK_SELECTED_STATE',lambda d:field(d,'g_source_epoch',0,8,2))
    case('changed-conversion','healthy','TSC_READBACK_CONFIGURATION',
         lambda d:field(d,'g_tsc_conversion',*facts['conversion']['multiplier'],1))
    case('foreign-apic','healthy','TSC_READBACK_CPU_STATE',lambda d:field(d,'g_tsc_cpu',
         cpu*stride+facts['cpu']['capability'][0]+facts['capability']['apic'][0],4,0xffffffff))
    case('unknown-reader-state','healthy','TSC_READBACK_CPU_STATE',lambda d:local(d,'busy',2))
    case('unexecuted-reader','healthy','TSC_READBACK_CPU_STATE',lambda d:local(d,'reads',0))
    case('wrong-counter-conversion','healthy','TSC_READBACK_COUNTER_CONVERSION',lambda d:local(d,'last_ns',1))
    case('foreign-boot','healthy','TSC_READBACK_ROLE_IDENTITY',lambda d:update(d,'native-clock-readback.json',
         lambda v:v.update(boot_id='foreign-boot')))
    case('incorrect-layout','healthy','TSC_READBACK_LAYOUT',lambda d:update(d,'native-clock-readback.json',
         lambda v:v['layout']['cpu'].update(size=stride+128)))
    case('missing-capture','healthy','TSC_READBACK_COVERAGE',lambda d:update(d,'native-clock-readback.json',
         lambda v:v['captures'].pop()))
    case('absent-bytes','healthy','TSC_READBACK_INPUT_MISSING',lambda d:(d/'g_source.bin').unlink())
    case('escaped-input','healthy','TSC_READBACK_FILE_ROLE',lambda d:update(d,'native-clock-readback.json',
         lambda v:v['captures'][0].update(file='../outside.bin')))

    def gdb_write(d):
        p=d/'native-clock-readback.gdb';p.write_text(p.read_text().replace('disconnect\n','set {int}0x1000 = 1\ndisconnect\n'))
        update(d,'native-clock-readback.json',lambda v:v.update(script_sha256=E.sha(p)))
    case('debugger-write','healthy','TSC_READBACK_READ_ONLY_COMMANDS',gdb_write)
    def resumed(d):
        p=d/'native-clock-stopped.jsonl';rows=[json.loads(l) for l in p.read_text().splitlines()]
        for r in rows:
            if r['direction']=='receive' and 'running' in r['message'].get('return',{}):
                r['message']['return']['running']=True
        p.write_text(''.join(json.dumps(r)+'\n' for r in rows))
        update(d,'native-clock-readback.json',lambda v:v.update(stopped_sha256=E.sha(p)))
    case('guest-resumed','healthy','TSC_READBACK_STOP_STATE',resumed)
    case('fault-not-entered','counter','TSC_FAULT_ARM_IDENTITY',lambda d:record(d,'state',1))
    case('wrong-injection','counter','TSC_FAULT_ARM_IDENTITY',lambda d:record(d,'kind',2))
    case('fault-foreign-apic','counter','TSC_FAULT_APIC',lambda d:record(d,'apic',0xffffffff))
    case('fault-recycled-epoch','counter','TSC_FAULT_PERMANENT_STATE',lambda d:field(d,'g_source_epoch',0,8,3))
    case('output-modified','counter','TSC_FAULT_OUTPUT_CHANGED',lambda d:field(d,'g_tsc_fault_record',
         fault['fault']['sample'][0]+fault['sample']['counter'][0],8,18))
    def sentinel(d):
        for key in ('original','sample'):field(d,'g_tsc_fault_record',
            fault['fault'][key][0]+fault['sample']['counter'][0],8,18)
    case('fake-sentinel','counter','TSC_FAULT_OUTPUT_SENTINEL',sentinel)
    def return_claim(d):record(d,'state',4);record(d,'first',1)
    case('false-successful-return','counter','TSC_FAULT_FIRST_RETURN',return_claim)
    case('missing-counter-cause','counter','TSC_FAULT_COUNTER_CAUSE',lambda d:field(d,'g_tsc_cpu',
         slot*fault['cpu']['size']+fault['cpu']['last_counter'][0],8,1))
    pause=facts;failed=positives['pause']['failures'][0]['cpu'];base=failed*pause['cpu']['size']
    case('pause-with-injection','pause','TSC_PAUSE_PERMANENT_UNINJECTED_FAILURE',lambda d:field(d,'g_tsc_fault_record',0,4,1))
    case('pause-unrelated-failure','pause','TSC_PAUSE_UNEXPLAINED_REASON',lambda d:field(d,'g_tsc_cpu',
         base+pause['cpu']['reason'][0],4,10))
    case('pause-missing-reference','pause','TSC_PAUSE_REFERENCE_COVERAGE',lambda d:field(d,'g_tsc_cpu',
         base+pause['cpu']['reference_count'][0],4,0))
    case('pause-malformed-endpoint','pause','TSC_REFERENCE_GEOMETRY',lambda d:field(d,'g_tsc_cpu',
         base+pause['cpu']['reference'][0]+pause['reference']['before'][0],8,0))
    case('pause-wrong-decision','pause','TSC_PAUSE_REFERENCE_DECISION',lambda d:field(d,'g_tsc_cpu',
         base+pause['cpu']['reference_result'][0],4,1))
    return {'positive':positives,'negatives':results,'new_boots':0,
            'authority':'Original stopped bytes and semantic mutations; no temporal acceptance or new runtime execution.'}


def bind_watchdog(sources,report):
    """Require the actual watchdog identities before using any of the three snapshots."""
    expected={'counter':report['proofs'][0], 'pause':report['diagnostics'][0],
              'healthy':report['diagnostics'][1]}
    E.require(report['status']=='PASS' and set(sources)==set(expected),'TSC_BYTE_FIXTURE_ROLES')
    for role,proof in expected.items():
        raw=read(sources[role]/'result.json')
        E.require(all(raw[key] and raw[key]==proof[key] for key in ('candidate_id','vm_id','boot_id')),
                  'TSC_BYTE_FIXTURE_BOOT')


def seed_sources(evidence):
    import per_cpu_evidence as V
    names={'healthy':'readback','counter':'counter-regression','pause':'pause'}
    names['counter']=__import__('tsc_diagnostic_successor').counter_capture(evidence)[0]
    if (evidence/'native-fault-capture-successor.json').exists():
        names['counter']='counter-regression-quiet'
    if __import__('runqueue_current').enabled():
        names['pause']=__import__('tsc_diagnostic_successor').capture(evidence)[0]
        names['healthy']=__import__('tsc_diagnostic_successor').capture(evidence,'readback')[0]
    for key,record in (('counter','native-readback-repair.json'),('pause','native-pause-capture-repair.json')):
        if (evidence/record).exists():names[key]=read(evidence/record)['successor']
    sources={name:evidence/'native-clock-boots'/source for name,source in names.items()}
    bind_watchdog(sources,V.module('tsc-clocksource').watchdog(evidence,False))
    return sources


def verify_seeds(sources,manifest):
    E.require(set(manifest)==set(sources),'TSC_BYTE_FIXTURE_ROLES')
    for role,path in sources.items():
        E.require({name:E.sha(path/name) for name in input_names(path)}==manifest[role],
                  'TSC_BYTE_FIXTURE_SOURCE')


def run(evidence):
    evidence=Path(evidence);directory=evidence/'native-clock-readback-fixtures'
    sources=seed_sources(evidence)
    directory.mkdir()
    seeds={name:directory/name for name in sources}
    for name,source in sources.items():copy_inputs(source,seeds[name])
    manifest={name:{p.name:E.sha(p) for p in path.iterdir()} for name,path in seeds.items()}
    verify_seeds(sources,manifest)
    result={'status':'PASS','inputs':{p:E.sha(E.ROOT/p) for p in INPUTS},'seeds':manifest,
            'proof':controls(seeds)}
    E.write(evidence/'native-clock-readback-fixtures.json',result);return result


def verify(evidence):
    evidence=Path(evidence);value=read(evidence/'native-clock-readback-fixtures.json')
    verify_seeds(seed_sources(evidence),value['seeds'])
    for p,sha in value['inputs'].items():E.require(E.sha(E.ROOT/p)==sha,'TSC_BYTE_FIXTURE_INPUT')
    seeds={name:evidence/'native-clock-readback-fixtures'/name for name in value['seeds']}
    for name,path in seeds.items():
        E.require({p.name:E.sha(p) for p in path.iterdir()}==value['seeds'][name],'TSC_BYTE_FIXTURE_SEED')
    E.require(controls(seeds)==value['proof'],'TSC_BYTE_FIXTURE_REPLAY');return value
