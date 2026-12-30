#!/usr/bin/env python3
"""Real bounded exporter and image walker through the existing hosted runner."""
import argparse
import importlib.util
import json
from pathlib import Path
import signal
import tlb_current

ROOT=Path(__file__).resolve().parent.parent
FIXTURE='kernel/src/memory/tlb_fixture.c'
WALK='kernel/src/memory/image_walk.c'
CASES=('transient','epoch','thread','exhausted','no-progress','corrupt',
       'root-guard','capacity','transport','publish-churn')


def module(name):
    spec=importlib.util.spec_from_file_location(name.replace('-','_'),ROOT/'scripts'/f'{name}.py')
    value=importlib.util.module_from_spec(spec);spec.loader.exec_module(value);return value


def extracted(fixture):
    host=module('test-image-snapshot')
    functions=tlb_current.functions((ROOT/'kernel/src/memory/paging.c').read_text())
    paging='\n\n'.join(functions[name] for name in host.FUNCTIONS)
    needle='__asm__ volatile("mov %%cr3,%0" : "=r"(root));'
    assert paging.count(needle)==1
    paging=paging.replace(needle,'root=test_root; /* hosted CR3 boundary */')
    caller='if (!paging_image_boot_check("DEVICES")) kpanic("Device-ready image protection scan failed");'
    assert (ROOT/'kernel/kernel.c').read_text().count(caller)==1
    paging+='\nstatic void actual_boot_site(void) { '+caller+' }\n'
    base=(ROOT/'scripts/image-snapshot-host.c').read_text()
    needle='int main(int argc,char **argv)';assert base.count(needle)==1
    base=base.replace(needle,'int retained_image_snapshot_main(int argc,char **argv)')
    start='/* The invocation guard owns this bounded staging storage.'
    end='\nint tlb_fixture_run(void)'
    assert fixture.count(start)==fixture.count(end)==1
    exporter=fixture[fixture.index(start):fixture.index(end)]
    return {'image-snapshot-extracted.h':paging,'image-snapshot-fixture-base.h':base,
            'tlb-image-export-extracted.h':exporter}


def producer():
    native=module('task-state-locks-host');host=module('test-image-snapshot')
    native.HARNESS={'export':'scripts/tlb-image-export-host.c'}
    native.MARKERS={'export':'TLB_IMAGE_EXPORT_HOST case='}
    specs=[
        ('retain-rejected-rows',FIXTURE,
         'g_image_export.leaf_count=0;g_image_export.owner_count=0;g_image_export.capacity=false;',
         'g_image_export.capacity=false;','transient',
         'emitted_leaves==leaves && emitted_owners==stacks && emitted_summaries==1'),
        ('publish-provisional-leaf',FIXTURE,
         'g_image_export.leaves[g_image_export.leaf_count++]=*leaf;\n    return true;',
         'g_image_export.leaves[g_image_export.leaf_count++]=*leaf;\n'
         '    return record("[TLB][RIGHTS] invocation=%llu stage=%u va=0x%llx physical=0x%llx bytes=%llu\\n",'
         '(unsigned long long)g_invocation,0u,(unsigned long long)leaf->address,'
         '(unsigned long long)leaf->physical,(unsigned long long)leaf->bytes);',
         'exhausted','leaves && stacks==2 && emitted_summaries==1 && emitted_bytes==summary_bytes'),
        ('accept-rejected-capture',FIXTURE,'if (status!=IMAGE_SNAPSHOT_OK) return false;',
         'if (false) return false;','exhausted','!image_scan_record(1)'),
        ('retry-stable-corruption',WALK,'if (report->status!=IMAGE_SNAPSHOT_TRANSIENT) return report->status;',
         'if (report->status!=IMAGE_SNAPSHOT_TRANSIENT && report->status!=IMAGE_SNAPSHOT_VIOLATION) return report->status;',
         'corrupt','image_scan_capture(&out,&report)==IMAGE_SNAPSHOT_VIOLATION'),
        ('accept-full-leaf-buffer',FIXTURE,
         'if (g_image_export.leaf_count>=IMAGE_WALK_TABLES) {\n        g_image_export.capacity=true;return false;',
         'if (g_image_export.leaf_count>=IMAGE_WALK_TABLES) {\n        g_image_export.capacity=true;return true;','capacity',
         '!image_leaf_stage(NULL,&leaf) && g_image_export.capacity'),
        ('accept-full-owner-buffer',FIXTURE,
         'if (g_image_export.owner_count>=STACK_OWNER_COUNT) {\n        g_image_export.capacity=true;return false;',
         'if (g_image_export.owner_count>=STACK_OWNER_COUNT) {\n        g_image_export.capacity=true;return true;','capacity',
         '!image_owner_stage(NULL,&owner) && g_image_export.capacity'),
        ('omit-accepted-owner',FIXTURE,'i<g_image_export.owner_count;++i',
         'i+1<g_image_export.owner_count;++i','transient',
         'leaves && stacks==2 && emitted_summaries==1 && emitted_bytes==summary_bytes')]
    native.MUTANTS=[(name,path,before,after,'export',(case,),-signal.SIGABRT,cause)
        for name,path,before,after,case,cause in specs]
    def inputs():
        names={FIXTURE,'kernel/src/memory/paging.c','kernel/kernel.c',*host.MODULES,
            'scripts/tlb-image-export-host.py','scripts/tlb-image-export-host.c',
            'scripts/image-snapshot-host.c','scripts/direct-map-host.c',
            'scripts/test-image-snapshot.py','scripts/task-state-locks-host.py','scripts/tlb_current.py'}
        names.update(p.relative_to(ROOT).as_posix() for base in ('kernel','shared')
            for p in (ROOT/base).rglob('*.h'))
        return {name:native.sha(ROOT/name) for name in sorted(names)}
    creating=False
    def compile_arguments(target,mode,binary,mutation=None,source_root=ROOT):
        assert target=='export'
        headers=binary.with_name(binary.name+'.headers')
        if creating:
            fixture=(mutation[1] if mutation and mutation[0]==FIXTURE else ROOT/FIXTURE).read_text()
            headers.mkdir(exist_ok=False)
            for name,text in extracted(fixture).items():(headers/name).write_text(text)
        units=[str(mutation[1]) if mutation and name==mutation[0] else name for name in host.MODULES]
        return ['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-pthread',
            '-fno-pie','-no-pie','-ffunction-sections','-fdata-sections',
            '-I',str(headers),'-I',str(Path(source_root)/'scripts'),
            '-I',str(Path(source_root)/'kernel/src/memory'),*native.MODES[mode],
            native.HARNESS[target],*units,
            '-Wl,--gc-sections,--wrap=stack_backing_allowed,--wrap=stack_owner_read','-o',str(binary)]
    def population():
        rows=[]
        for mode in native.MODES:
            rows.extend(('export-'+case+'-'+mode,'export',mode,(case,),0,None,None) for case in CASES)
            rows.extend((name+'-'+mode,target,mode,args,status,reason,(path,name+'.c'))
                for name,path,before,after,target,args,status,reason in native.MUTANTS)
        return rows
    original_run,original_verify=native.run,native.verify
    def run(directory):
        nonlocal creating
        creating=True
        try:return original_run(directory)
        finally:creating=False
    def verify(directory):
        proof=original_verify(directory);directory=Path(directory)
        for name,target,mode,args,status,reason,mutation in population():
            fixture=(directory/mutation[1] if mutation and mutation[0]==FIXTURE else ROOT/FIXTURE).read_text()
            for header,text in extracted(fixture).items():
                if (directory/(name+'.headers')/header).read_text()!=text:
                    raise ValueError('IMAGE_EXPORT_EXTRACTED_SOURCE: '+name)
            if status==0:
                expected=''.join(f'TLB_IMAGE_EXPORT_HOST case={args[0]} nx={nx} status=PASS staged=1 attempts_max=4 guest_boots=0\n' for nx in (0,1))
                if (directory/(name+'-execute.stdout')).read_text()!=expected:
                    raise ValueError('IMAGE_EXPORT_NX_COVERAGE: '+name)
        return dict(proof,nx_modes_per_positive=2,production_functions='Actual exporter, bounded collector, walker, ownership and mapping construction.',
            boundaries=['CR3','scheduler progress/context','transport output'],historical_guest_reason='NOT_CAPTURED')
    native.inputs,native.compile_arguments,native.population=inputs,compile_arguments,population
    native.run,native.verify=run,verify
    return native


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('mode',choices=('run','verify'))
    parser.add_argument('--evidence',type=Path,required=True)
    args=parser.parse_args();native=producer()
    if args.mode=='run':native.run(args.evidence)
    print(json.dumps(native.verify(args.evidence),sort_keys=True))
