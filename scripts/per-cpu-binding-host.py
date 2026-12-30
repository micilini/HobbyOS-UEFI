#!/usr/bin/env python3
"""Real binding C with narrowly substituted privileged instruction delivery."""
import argparse
import json
import os
from pathlib import Path
import resource
import subprocess
import tempfile
import memory_evidence as E


def run(output):
    output=Path(output);output.mkdir(parents=True,exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE,(0,0))
    source=(E.ROOT/'kernel/src/smp/cpu_local.c').read_text()
    read='''    __asm__ volatile("sgdt %0; mov %%cr3,%1; mov %%gs,%2"
                     : "=m"(gdtr), "=r"(root), "=r"(selector) :: "memory");'''
    write='''    __asm__ volatile("wrmsr" :: "c"(CPU_LOCAL_GS_BASE_MSR),
                     "a"((uint32_t)address), "d"((uint32_t)(address >> 32)) : "memory");'''
    E.require(source.count(read)==source.count(write)==1,'privileged binding boundary drift')
    translated=source.replace(read,'    extern void per_cpu_host_descriptors(GdtPtr *, uint64_t *, uint16_t *);\n    per_cpu_host_descriptors(&gdtr,&root,&selector);')
    translated=translated.replace(write,'    extern void per_cpu_host_write_gs(uint64_t);\n    per_cpu_host_write_gs(address);')
    (output/'privileged-substitution.c').write_text(translated)
    mutations=[
        ('global-readiness','return cpu_local_validate_current(NULL, NULL);','return g_cpu_local[1].bound;','!cpu_local_access_ready()'),
        ('wrong-area-slot','.slot = slot, .apic_id = g_cpus[slot].apic_id','.slot = 0, .apic_id = g_cpus[slot].apic_id','cpu_local_bind(1)'),
        ('wrong-base-accepted','observed != (uintptr_t)area || ','','!cpu_local_validate_current(NULL,NULL)'),
        ('late-reload','!__atomic_load_n(&g_cpu_local[slot].bound, __ATOMIC_ACQUIRE)','true','!cpu_local_gdt_reload_allowed()'),
        ('ignore-root','root != paging_kernel_root_physical() || ','','!cpu_local_bind(1)'),
        ('ignore-selector','selector != GDT_KERNEL_DATA ||','false ||','!cpu_local_bind(1)'),
        ('publish-unbound','smp_online_cpu_count() != g_cpu_count || smp_failed_cpu_count()','false','!cpu_local_publish_runtime()'),
        ('undefined-legacy-geometry',' &&\n        (d & (1u << 19))','','!cpu_local_bind(1) && !writes'),
        ('wrong-cache-vendor','b == 0x68747541u && d == 0x69746e65u && c == 0x444d4163u','true','!cpu_local_bind(1) && !writes'),
        ('omit-instruction-cache','if ((d >> 24) && !include_cache_line(d & 255u, largest)) return false;','','!cpu_local_bind(1) && !writes'),
        ('omit-second-level-cache','if ((c >> 16) && !include_cache_line(c & 255u, largest)) return false;','','!cpu_local_bind(1) && !writes'),
        ('omit-last-level-cache','if ((d >> 18) && !include_cache_line(d & 255u, largest)) return false;','','!cpu_local_bind(1) && !writes'),
    ]
    records=[]
    def command(name,argv,negative=None):
        p=subprocess.run(argv,capture_output=True,text=True,cwd=E.ROOT,timeout=90,
            env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:abort_on_error=1',UBSAN_OPTIONS='halt_on_error=1'))
        log=output/(name+'.log');log.write_text(p.stdout+p.stderr)
        row={'argv':list(map(str,argv)),'exit':p.returncode,'log':log.name,'sha256':E.sha(log),'expected_rejection':negative}
        records.append(row);E.write(output/(name+'.json'),row)
        E.require((p.returncode==-6 and negative in p.stderr) if negative else p.returncode==0,
                  'binding execution failed for an unrelated reason: '+name)
    base=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-pie','-no-pie',
          '-iquote',str(E.ROOT/'kernel/src/smp')]
    with tempfile.TemporaryDirectory(prefix='hobbyos-binding-c-') as name:
        work=Path(name);compiled=work/'cpu_local.c';binary=work/'binding'
        for mode,flags in [('normal',[]),('ubsan',['-fsanitize=undefined']),('asan',['-fsanitize=address'])]:
            compiled.write_text(translated)
            command(mode+'-compile',base+flags+['scripts/tests/cpu_local_binding_test.c',str(compiled),'-o',str(binary)])
            command(mode+'-execute',[str(binary)])
        for name,old,new,diagnostic in mutations:
            E.require(translated.count(old)==1,'binding mutation site drift: '+name)
            compiled.write_text(translated.replace(old,new))
            command(name+'-compile',base+['scripts/tests/cpu_local_binding_test.c',str(compiled),'-o',str(binary)])
            command(name+'-execute',[str(binary)],diagnostic)
    result={'status':'PASS','executions':3,'negative_executions':len(mutations),'commands':records,
        'build_inputs':E.manifest(),
        'producer_sha256':E.sha(E.ROOT/'scripts/per-cpu-binding-host.py'),
        'source_sha256':E.sha(E.ROOT/'kernel/src/smp/cpu_local.c'),
        'test_sha256':E.sha(E.ROOT/'scripts/tests/cpu_local_binding_test.c'),
        'authority':'Actual binding C and GS loads; descriptor/root/MSR delivery substituted, no guest boot credit'}
    E.write(output/'result.json',result);return result


if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--evidence',type=Path,required=True);a=p.parse_args()
    r=run(a.evidence);print(json.dumps({k:r[k] for k in ('status','executions','negative_executions')}))
