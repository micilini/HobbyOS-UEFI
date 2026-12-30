#!/usr/bin/env python3
"""Compile and execute the real cache algorithms, owner and service transitions."""
import argparse
import importlib.util
import json
from pathlib import Path
import resource
import shutil
import subprocess
import sys
import tempfile
import memory_evidence as E

FLAGS=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-fno-builtin',
       '-fno-pie','-no-pie','-ffunction-sections','-fdata-sections','-Wl,--gc-sections',
       '-DHOBBYOS_DEBUG_ASSERT=0','-DHOBBYOS_CACHE_HOST_TEST','-DHOBBYOS_CONTROL_POLICY_HOST_TEST']
COMMON=['kernel/src/memory/cache_alias_history.c','kernel/src/cpu/cache_maintenance.c',
        'kernel/src/memory/mapping_core.c']
SOURCES={
    'fresh':['scripts/device-fresh-host.c','kernel/src/memory/mapping_core.c'],
    'usb':['scripts/xhci-dma-host.c','kernel/src/drivers/pci_dma.c','-DHOBBYOS_PCI_DMA_HOST'],
    'core':['scripts/device-cache-host.c',*COMMON,'kernel/src/smp/cpu_request_state.c',
            'kernel/src/memory/tlb_interval.c','-pthread'],
    'owner':['scripts/device-cache-owned-host.c',*COMMON,'kernel/src/memory/physical_contract.c',
             'kernel/src/memory/ram_map_plan.c','kernel/src/utils/bitmap.c',
             'kernel/src/cpu/control_policy.c','kernel/src/memory/cache_attributes.c'],
    'runtime':['scripts/device-cache-runtime-host.c','kernel/src/cpu/cache_maintenance.c',
               'kernel/src/apic/lapic_delivery.c','kernel/src/memory/tlb_interval.c',
               'kernel/src/smp/cpu_request_state.c','kernel/src/smp/cpu_request.c','kernel/src/smp/cpu_request_pair.c',
               '-pthread','-DHOBBYOS_SELFTEST=1']}
MODES={'normal':[],'ubsan':['-fsanitize=undefined','-fno-sanitize-recover=all'],
       'asan':['-fsanitize=address','-fno-omit-frame-pointer']}
MUTATIONS=[
 ('fresh-install-accepts-present','fresh','kernel/src/memory/mapping_core.c',
  'flags, true);', 'flags, false);', 'MAPPING_CONFLICT'),
 ('fresh-path-without-seal','owner','kernel/src/memory/owned_mapping.c',
  'g_bootstrap_closed && g_cache_history.sealed;', 'g_bootstrap_closed;', 'unsealed'),
 ('release-invalidation-omitted','owner','kernel/src/memory/owned_mapping.c',
  '!flush(DEVICE_WINDOW_BASE + view.first_page * PAGE_SIZE, view.range.pages * PAGE_SIZE, NULL)',
  'false', 'owned_mapping_release(view.handle)==MAPPING_QUARANTINED'),
 ('usb-cycle-published-before-barrier','usb','kernel/src/drivers/usb/xhci/xhci.c',
  'xhci_dma_write_barrier();\n    ring[idx].Control = control | cycle;',
  'ring[idx].Control = control | cycle;\n    xhci_dma_write_barrier();', 'p->Control == controls[watch_index]'),
 ('usb-event-payload-before-barrier','usb','kernel/src/drivers/usb/xhci/xhci.c',
  'xhci_dma_read_barrier();\n    *out = (xhci_trb_t)',
  '/* Deliberately omitted ownership ordering. */\n    *out = (xhci_trb_t)', 'read_barriers == 1'),
 ('usb-no-snoop-retained','usb','kernel/src/drivers/pci_dma.c',
  'write16(config, control, result.before & (uint16_t)~PCI_EXPRESS_NO_SNOOP);',
  'write16(config, control, result.before);', 'pci_dma_require_snoop(config, sizeof(config), &result)'),
 ('usb-no-snoop-readback-ignored','usb','kernel/src/drivers/pci_dma.c',
  'if (result.after != (result.before & (uint16_t)~PCI_EXPRESS_NO_SNOOP)) return false;',
  '/* Deliberately accepted refused configuration write. */', '!pci_dma_require_snoop'),
 ('mixed-firmware-history-omitted','owner','kernel/src/memory/owned_mapping.c',
  'firmware_history || physical_device_extent_allowed(',
  '(firmware_history && false) || physical_device_extent_allowed(',
  'last_cache_bytes==4096 && sequence_count==2'),
 ('required-cleaning-omitted','owner','kernel/src/memory/owned_mapping.c',
  '(origin && !maintain(', '(origin && false && !maintain(', 'sequence_count==5'),
 ('release-erases-history','owner','kernel/src/memory/owned_mapping.c',
  'g_views[handle.slot].state = VIEW_FREE;', 'g_views[handle.slot].state = VIEW_FREE; g_cache_history.count = 0;', 'sequence_count==2'),
 ('retired-va-operand','owner','kernel/src/memory/owned_mapping.c',
  'virtual_first + r.first - range->first,', 'virtual_first - 4096 + r.first - range->first,', 'page_backing'),
 ('late-handler-va-released','owner','kernel/src/memory/owned_mapping.c',
  'g_views[slot].state = status == MAPPING_OK ? VIEW_LIVE : VIEW_QUARANTINED;',
  'g_views[slot].state = status == MAPPING_OK ? VIEW_LIVE : VIEW_QUARANTINED;\n'
  '    if (status != MAPPING_OK) (void)paging_owned_remove(first, range.first, range.pages, attributes);', 'page_backing'),
 ('completion-fence-omitted','core','kernel/src/cpu/cache_maintenance.c',
  'cpu_cache_test_fence(true);','/* Deliberately absent completion. */', 'fences==2'),
 ('first-line-omitted','core','kernel/src/cpu/cache_maintenance.c',
  'uint64_t offset = 0;', 'uint64_t offset = selected->line_bytes;', 'va == expected_first'),
 ('rounding-loses-last-page','core','kernel/src/memory/mapping_core.c',
  '(end + 4095) & ~UINT64_C(4095)', 'end & ~UINT64_C(4095)', 'mapping_range_checked'),
 ('ack-before-execution','core','kernel/src/smp/cpu_request_state.c',
  'cpu_request_sample_t sample = {.slot = slot, .apic = apic};',
  '__atomic_store_n(&s->publication[slot], (generation << 2) | 3, __ATOMIC_RELEASE);\n'
  '    cpu_request_sample_t sample = {.slot = slot, .apic = apic};','request.publication[0]'),
 ('seal-clears-live-wb','core','kernel/src/memory/cache_alias_history.c',
  'h->sealed = true;', 'h->sealed = true; h->count = 0;', 'h.count==1')]

def module():
    s=importlib.util.spec_from_file_location('cache_host_gate',E.ROOT/'scripts/memory-observation-gate.py')
    g=importlib.util.module_from_spec(s);s.loader.exec_module(g);return g

def no_core(): resource.setrlimit(resource.RLIMIT_CORE,(0,0))

def run(output):
    output.mkdir(parents=True,exist_ok=False);g=module();rows=[]
    for mode,flags in MODES.items():
        for subject,sources in SOURCES.items():
            binary=output/(subject+'-'+mode)
            build=g.run(output,binary.name+'-build',[*FLAGS,*flags,*sources,'-o',str(binary)])
            execute=g.run(output,binary.name,[str(binary)],
                          {'ASAN_OPTIONS':'detect_leaks=1:abort_on_error=1','UBSAN_OPTIONS':'halt_on_error=1'})
            text=(execute/'stdout.log').read_text()
            marker={'fresh':'DEVICE_FRESH_HOST','usb':'XHCI_DMA_HOST','core':'DEVICE_CACHE_HOST','owner':'DEVICE_CACHE_OWNED_HOST',
                    'runtime':'DEVICE_CACHE_RUNTIME_HOST'}[subject]
            E.require(marker in text and
                      'status=PASS' in text,'cache actual C producer result')
            rows.append({'subject':subject,'mode':mode,'binary_sha256':E.sha(binary),
                         'summary':text,'build':build.relative_to(output).as_posix(),
                         'execute':execute.relative_to(output).as_posix()})
    negatives=[]
    with tempfile.TemporaryDirectory(prefix='hobbyos-cache-host-') as scratch:
        scratch=Path(scratch)
        shutil.copytree(E.ROOT/'kernel',scratch/'kernel',ignore=shutil.ignore_patterns('*.o','*.d','*.su'))
        shutil.copytree(E.ROOT/'shared',scratch/'shared')
        (scratch/'scripts').mkdir()
        for name in ('device-cache-host.c','device-cache-owned-host.c','device-origin-host.c','xhci-dma-host.c',
                     'device-fresh-host.c','device-mapping-host.c'):
            shutil.copyfile(E.ROOT/'scripts'/name,scratch/'scripts'/name)
        for name,subject,path,old,new,expected in MUTATIONS:
            target=scratch/path;original=target.read_text()
            E.require(original.count(old)==1,'cache mutation unique anchor: '+name)
            target.write_text(original.replace(old,new,1));directory=output/'mutations'/name;directory.mkdir(parents=True)
            binary=directory/'fixture';argv=[*FLAGS,*SOURCES[subject],'-o',str(binary.resolve())]
            build=subprocess.run(argv,cwd=scratch,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
            (directory/'build.log').write_bytes(build.stdout)
            E.require(build.returncode==0,'cache mutation did not compile: '+name)
            execute=subprocess.run([str(binary.resolve())],cwd=scratch,stdout=subprocess.PIPE,
                                   stderr=subprocess.STDOUT,preexec_fn=no_core)
            (directory/'execute.log').write_bytes(execute.stdout)
            E.require(execute.returncode!=0 and expected.encode() in execute.stdout,
                      'cache mutation escaped intended causal assertion: '+name)
            target.write_text(original)
            row={'name':name,'subject':subject,'path':path,'before':old,'after':new,'expected':expected,
                 'compile_argv':argv,'compile_status':build.returncode,'status':execute.returncode,
                 'binary_sha256':E.sha(binary),'build_sha256':E.sha(directory/'build.log'),
                 'execute_sha256':E.sha(directory/'execute.log')}
            E.write(directory/'result.json',row);negatives.append(row)
    s=importlib.util.spec_from_file_location('cache_native_codegen',E.ROOT/'scripts/device-cache-codegen.py')
    codegen=importlib.util.module_from_spec(s);s.loader.exec_module(codegen)
    native=codegen.host(output/'native-codegen')
    s=importlib.util.spec_from_file_location('xhci_dma_codegen',E.ROOT/'scripts/xhci-dma-codegen.py')
    usb=importlib.util.module_from_spec(s);s.loader.exec_module(usb)
    result={'schema':1,'status':'PASS','authority':'HOSTED_REAL_C_PRIVILEGED_SEAMS_SUBSTITUTED',
            'source':E.manifest(),'harness':E.manifest(harness=True),'runs':rows,'mutations':negatives}
    result['native_codegen']=native
    result['usb_codegen']=usb.host(output/'usb-codegen')
    E.write(output/'cache-host.json',result);return result

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--output',type=Path,required=True);a=p.parse_args()
    result=run(a.output.resolve());print(json.dumps({'status':result['status'],'executions':len(result['runs']),
                                                  'causal_mutations':len(result['mutations'])}))
