#!/usr/bin/env python3
"""Run the real ACPI discovery, MADT, console gate and NUMA planner in hosted C."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import shlex
import struct
import subprocess
import sys

HERE = Path(__file__).resolve().parent
ACTUAL = ['acpi/acpi.c','acpi/madt.c','acpi/numa_plan.c','acpi/numa_topology.c','graphics/console.c',
          'acpi/sleep.c','acpi/aml_static.c','libc/string.c']
SYMBOLS = ['acpi_inventory_count','acpi_inventory_at','acpi_enable_mode','acpi_get_pmbase',
           'acpi_find_table','acpi_retained_observe','init_acpi','init_madt','acpi_list_tables',
           'acpi_list_tables_debug','console_set_debug_enabled','console_write_debug',
           'numa_plan_build','numa_topology_prepare_boot','numa_topology_publish_boot',
           'acpi_power_discover','acpi_power_plan','aml_static_s5','kvsnprintf']
FLAGS = ['-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-ffunction-sections',
         '-fdata-sections','-DHOBBYOS_MAX_CPUS=2048','-DHOBBYOS_DEBUG_ASSERT=0']
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined','-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address','-fno-omit-frame-pointer']}
LAYOUTS = ('tail','split','before','watchdog-miss','absent')
CALLS = ('printed','silent','omitted')
STAGES = ('init','listed','queried','madt','published','shell','again')
SNAP = 'acquired released translations debug_chars shell_chars SRAT SLIT MCFG DSDT APIC'.split()
PLAN = 'source reason nodes ranges distance_source distance_reason d01 d10 managed_bytes'.split()


class Refusal(Exception):
    pass


def check(value, reason):
    if not value:
        raise Refusal(reason)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def write_json(path, obj):
    with path.open('x') as stream:
        json.dump(obj,stream,sort_keys=True,indent=2)
        stream.write('\n')


def verify_firmware(fw, root, layout):
    """Decode independently of the C builder. Check every pointer, header and sum."""
    rsdp = next(iter(fw.values()))
    width = 8 if root=='xsdt' else 4
    check(rsdp[:8]==b'RSD PTR ' and len(rsdp)==(36 if width==8 else 20)
          and sum(rsdp[:20])%256==sum(rsdp)%256==0,'RSDP/checksum')
    if width==8:
        check(rsdp[15]==2 and struct.unpack_from('<I',rsdp,20)[0]==36,'RSDP extended')
        ptr=struct.unpack_from('<Q',rsdp,24)[0]
    else:
        check(rsdp[15]==0,'RSDP legacy')
        ptr=struct.unpack_from('<I',rsdp,16)[0]
    names={}
    for address, table in list(fw.items())[1:]:
        check(len(table)>=36 and struct.unpack_from('<I',table,4)[0]==len(table)
              and sum(table)%256==0,'table length/checksum')
        check((address >= 2**32)==(width==8),'address width')
        names[address]=table[:4].decode()
    check(names[ptr]==root.upper(),'root pointer')
    pointers=[p[0] for p in struct.iter_unpack('<Q' if width==8 else '<I',fw[ptr][36:])]
    tags=[names[p] for p in pointers]
    expected=['FACP','WDAT','WDDT']+([] if layout=='watchdog-miss' else ['WDRT'])
    expected+=dict(before=['SRAT','SLIT','APIC'],split=['SRAT','APIC','SLIT'],
                   absent=['APIC']).get(layout,['APIC','SRAT','SLIT'])
    expected+=['MCFG','MCFG']
    check(tags==expected and len(set(pointers))==len(pointers),'directory order')
    fadt=fw[pointers[0]]
    dsdt=struct.unpack_from('<Q',fadt,140)[0] or struct.unpack_from('<I',fadt,40)[0]
    check(names[dsdt]=='DSDT' and set(names)==set(pointers)|{ptr,dsdt},'FADT/DSDT indirection')
    madt=fw[pointers[tags.index('APIC')]]
    check(len(madt)==72 and list(madt[47:60:8])==[7,17],'MADT fixture')
    if layout!='absent':
        srat=fw[pointers[tags.index('SRAT')]]
        slit=fw[pointers[tags.index('SLIT')]]
        check(len(srat)==160 and len(slit)==48 and struct.unpack_from('<Q',slit,36)[0]==2
              and list(slit[44:])==[10,21,37,10],'NUMA firmware')
        for i,apic in enumerate((7,17)):
            pos=48+16*i
            check(srat[pos:pos+4]==bytes((0,16,i,apic)) and struct.unpack_from('<I',srat,pos+4)[0]==1,
                  'SRAT CPU')
            pos=80+40*i
            check(struct.unpack_from('<BBI',srat,pos)==(1,40,i)
                  and struct.unpack_from('<QQ',srat,pos+8)==(0x100000+i*0x80000,0x80000)
                  and struct.unpack_from('<I',srat,pos+28)[0]==1,'SRAT extent')
    check(fw[pointers[-1]]==fw[pointers[-2]] and pointers[-1]!=pointers[-2],'two MCFG views')
    return tags


def parse(raw,root,layout,call):
    fw={}; snapshots={}; plans=[]; maps=[]; firmware_lines=[]; finish=None
    for line in raw.decode('ascii').splitlines():
        parts=line.split()
        if parts[0]=='FW':
            check(len(parts)==3 and int(parts[1],16) not in fw,'duplicate firmware')
            fw[int(parts[1],16)]=bytes.fromhex(parts[2])
            firmware_lines.append(line)
        elif parts[0]=='MAP':
            addr=int(parts[2],16); n=int(parts[3])
            check(n in (36,len(fw[addr])) and 0<n<=len(fw[addr]),'map extent')
            maps.append(dict(stage=parts[1],address=hex(addr),tag=fw[addr][:4].decode(),bytes=n))
        elif parts[0]=='SNAP':
            check(parts[1] not in snapshots and len(parts)==2+len(SNAP),'snapshot format')
            row=dict(zip(SNAP,map(int,parts[2:])))
            check(row['acquired']==len(maps) and row['released']<=row['acquired'],'map receipts')
            snapshots[parts[1]]=row
        elif parts[0]=='PLAN':
            check(len(parts)==1+len(PLAN),'NUMA format')
            plans.append(dict(zip(PLAN,map(int,parts[1:]))))
        elif parts[0]=='DONE':
            check(finish is None and len(parts)==5,'completion')
            finish=dict(zip(('entries','max_live','lock_pairs','madt_reports'),map(int,parts[1:])))
        else:
            raise Refusal('unrecognized output')
    tags=verify_firmware(fw,root,layout)
    check(tuple(snapshots)==STAGES and finish and finish['entries']==len(tags)
          and finish['madt_reports']==1,'stages, entries or MADT count')
    check(len(plans)==2 and plans[0]==plans[1] and plans[0]['managed_bytes']==1048576,
          'publication changed or wrong memory')
    init,listed,published,shell,again=(snapshots[k] for k in ('init','listed','published','shell','again'))
    check(all(row['DSDT']==1 for row in snapshots.values()) and published['APIC']==1,'required retained tables')
    check(listed['debug_chars']>init['debug_chars'] if call=='printed' else
          listed['debug_chars']==init['debug_chars'],'console delivery')
    check(shell['shell_chars']>0 and again['debug_chars']>shell['debug_chars'],'late diagnostics')
    check(snapshots['madt']==published,'NUMA boot changed views')
    check(again['acquired']==shell['acquired'] and again['released']==shell['released'],'repeated listing acquired')
    return dict(root=root,layout=layout,call=call,order=tags,
                fixture_sha256=digest(('\n'.join(firmware_lines)+'\n').encode()),
                snapshots=snapshots,plan=plans[0],post_shell_plan=plans[1],mapping_trace=maps,
                counters=finish,stdout_sha256=digest(raw))


def verify_inventory(row):
    present = int(row['layout']!='absent')
    plan = [2,0,2,2,1,0,21,37] if present else [1,1,1,1,0,1,0,0]
    check(row['plan']==dict(zip(PLAN,plan+[1048576])), 'unexpected NUMA plan')
    count=len(row['order'])
    counters=row['counters']
    check(counters['lock_pairs']==0 and counters['max_live']==count+3, 'mapping or lock lifetime')
    check(all(t['stage']=='boot' for t in row['mapping_trace']), 'late map')
    for stage,snapshot in row['snapshots'].items():
        check(tuple(snapshot[k] for k in ('SRAT','SLIT','MCFG','DSDT','APIC'))==
              (present,present,2,1,1), stage+' inventory changed')
        # One mapping for RSDP and the header-only DSDT. The remaining
        # tables (including the root) require a prefix and an exact view.
        check(snapshot['acquired']==2*(count+1)+2 and snapshot['released']==count+1
              and not snapshot['translations'], stage+' mapping changed')


def port_cases():
    # PMBASE, SMI writes, PM1 reads, waits. Invalid event blocks fall back
    # to the valid control block. Invalid control blocks prevent SMI entirely.
    good = (0x400,1,3,2)
    refused = (0x400,0,0,0)
    fallback = (0x580,1,3,2)
    cases = {'legacy':good, 'legacy-edge':(0xff80,1,3,2), 'gas-valid':good,
             'gas-implicit':good, 'gas-legacy-first':(0x700,1,3,2),
             'timeout':(0x400,1,200000,200000), 'smi-over':refused, 'smi-none':refused,
             'enable-none':refused, 'gas-truncated':refused}
    for block,outcome in [('cnt-',(0,0,0,0)), ('evt-',fallback)]:
        for issue in ('over','range','short','wide'):
            cases[block+issue]=outcome
        for issue in ('space','width','offset','access','over','range'):
            cases['gas-'+block+issue]=outcome
    return cases


def passive_case(key, base):
    # Unlike the historical I/O trace, the active plan rejects conflicting
    # GAS and legacy declarations and the SMI alias of the last PM1 byte.
    control = {
        'legacy-edge':'conflict', 'gas-legacy-first':'conflict', 'gas-truncated':'truncated',
        'cnt-over':'bad_port', 'cnt-range':'bad_port', 'cnt-short':'bad_width', 'cnt-wide':'bad_width',
        'gas-evt-space':'bad_access', 'gas-cnt-width':'bad_width', 'gas-cnt-offset':'bad_width',
        'gas-cnt-access':'bad_access', 'gas-cnt-over':'bad_port', 'gas-cnt-range':'bad_port'
    }.get(key,'ok')
    smi = {'smi-none':'bad_port','smi-over':'bad_port','enable-none':'not_advertised'}.get(key,control)
    port = '0584' if control == 'ok' and key != 'gas-cnt-space' else '0000'
    command = '00b2 a1' if smi == 'ok' else '0000 00'
    return f'PASSIVE {key} {base:04x} {control} {port} {smi} {command}'


def run(out):
    tree=HERE.parent
    source=tree/'kernel/src'
    host=HERE/'acpi-inventory-host.c'
    env=dict(PATH='/usr/bin:/bin',LC_ALL='C',HOME=str(out),TMPDIR=str(out),
             ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1')
    cmds=[]; reference={}; records=[]; ports={}; passive={}
    inputs={'scripts/test-acpi-inventory.py': digest(Path(__file__).read_bytes())}
    def invoke(name,command):
        proc=subprocess.run(command,cwd=out,env=env,capture_output=True,timeout=100)
        for ext,data in [('stdout',proc.stdout),('stderr',proc.stderr)]:
            (out/(name+'.'+ext)).write_bytes(data)
        cmds.append(dict(name=name,command=[str(v).replace(str(tree),'$TREE')
                                             for v in command],exit=proc.returncode,
                         stdout=digest(proc.stdout),stderr=digest(proc.stderr)))
        if proc.returncode or proc.stderr:
            write_json(out/'commands.json',cmds)
            raise Refusal(name+' rc='+str(proc.returncode)+' '+proc.stderr[:500].decode(errors='replace'))
        return proc.stdout
    compiler=invoke('compiler',['gcc','--version']).decode().splitlines()[0]
    for variant,extra in MODES.items():
        objects=[]
        for i,origin in enumerate([host]+[source/f for f in ACTUAL]):
            prefix=variant+'-'+str(i)
            objects.append(prefix+'.o')
            local = []
            if origin==source/'acpi/acpi.c':
                local = ['-DACPI_HOST_IO','-include',host]
            elif origin==source/'libc/string.c':
                # Avoid interposing the hosted libc's string operations.
                local = ['-fno-builtin'] + ['-D'+s+'=kernel_'+s for s in
                                           ('strlen','strcmp','strncmp','strchr','strcpy','strcat')]
            invoke(prefix,['gcc',*FLAGS,*extra,*local,'-I',source,'-MMD','-MF',prefix+'.d',
                           '-ffile-prefix-map='+str(tree)+'=TREE',
                           '-c',origin,'-o',objects[-1]])
            deps=(out/(prefix+'.d')).read_text().replace('\\\n',' ').split(': ',1)[1]
            for path in map(Path,shlex.split(deps)):
                path=path.resolve()
                name=str(path.relative_to(tree))
                sha=digest(path.read_bytes())
                check(inputs.setdefault(name,sha)==sha,'dependency changed')
        invoke(variant+'-link',['gcc','-no-pie',*extra,*objects,
               '-Wl,--gc-sections,--wrap=console_write,--wrap=console_put_char,--wrap=console_print_hex,--wrap=console_print_dec',
               '-o',variant])
        symbols=invoke(variant+'-symbols',['nm','--defined-only',variant]).decode()
        check(all(re.search(r'\bT '+symbol+r'$',symbols,re.M) for symbol in SYMBOLS),'missing kernel symbol')
        disassembly=invoke(variant+'-disassembly',['objdump','-d','--no-show-raw-insn',variant]).decode()
        fn=''
        for line in disassembly.splitlines():
            if m:=re.match(r'^[0-9a-f]+ <(.+)>:',line):
                fn=m[1]
            if m:=re.match(r'^\s*[0-9a-f]+:\s+(in|out|inb|outb|inw|outw|inl|outl|cli|sti|hlt|wrmsr|rdmsr|wbinvd)\b',line):
                check(fn=='_start' and m[1]=='hlt','unexpected instruction '+fn)
        for root in ['xsdt','rsdt']:
            for layout in LAYOUTS:
                trio=[]
                for call in CALLS:
                    key='-'.join((root,layout,call))
                    name=variant+'-'+key
                    raw=invoke(name,['./'+variant,root,layout,call])
                    row=parse(raw,root,layout,call)
                    check(reference.setdefault(key,row)==row,'sanitizer result drift '+key)
                    verify_inventory(row)
                    records.append(name)
                    trio.append(row)
                for key in ('fixture_sha256','plan','mapping_trace','counters'):
                    check(trio[0][key]==trio[1][key]==trio[2][key],key+' changed with listing')
        for key,(base,writes,reads,waits) in port_cases().items():
            name=variant+'-ports-'+key
            raw=invoke(name,['./'+variant,'ports',key])
            lines=raw.decode('ascii').splitlines()
            check(lines and all(s.startswith('MAP boot ') for s in lines[:-1]), name+' mappings')
            check(lines[-1]==f'PORT {key} {base:04x} {writes} {reads} {waits}', name+' I/O trace')
            check(ports.setdefault(key,lines[-1])==lines[-1], name+' I/O drift')
            records.append(name)
            name=variant+'-plan-'+key
            raw=invoke(name,['./'+variant,'plan',key])
            rows=raw.decode('ascii').splitlines()
            check(rows[:-1]==lines[:-1] and rows[-1]==passive_case(key,base),name+' passive discovery')
            check(passive.setdefault(key,rows[-1])==rows[-1],name+' plan drift')
            records.append(name)
    check(len(records)==270 and len(reference)==30 and len(ports)==len(passive)==30,'matrix coverage')
    check(all(digest((tree/k).read_bytes())==sha for k,sha in inputs.items()),'input drift')
    write_json(out/'commands.json',cmds)
    status='PASS_ACPI_INVENTORY_INDEPENDENT'
    result=dict(status=status,executions=len(records),inventory_executions=len(reference)*len(MODES),
                io_executions=len(ports)*len(MODES),compiler=compiler,variants=MODES,
                passive_executions=len(passive)*len(MODES),passive=passive,
                cases=reference,ports=ports,executed=records,inputs=inputs,
                commands_sha256=digest((out/'commands.json').read_bytes()),
                fixture_only=True,hardware_credit=False)
    write_json(out/'result.json',result)
    print(status,'inventory',result['inventory_executions'],'historical ports',result['io_executions'],
          'passive',result['passive_executions'])
    for shape in LAYOUTS:
        print(shape,*[reference['xsdt-'+shape+'-'+k]['plan']['nodes'] for k in CALLS])
    return 0


def main():
    p=argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    p.add_argument('--output',type=Path,required=True,help='new directory for binaries, logs and receipts')
    a=p.parse_args()
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    out=a.output.resolve()
    check(not out.exists(), 'choose a new output directory')
    out.mkdir(parents=True)
    try:
        return run(out)
    except Exception as exc:
        write_json(out/'refusal.json',dict(error=str(exc),status='REFUSED'))
        raise


if __name__=='__main__':
    try:
        sys.exit(main())
    except Refusal as error:
        print('REFUSED',error,file=sys.stderr)
        sys.exit(1)
