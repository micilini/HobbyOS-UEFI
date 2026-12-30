#!/usr/bin/env python3
"""Compose current native fixture producers without frozen campaign aggregates."""
import contextlib
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import memory_evidence as E
import validation_resources as R

SUITES=('device-mapping-fixtures','tlb-shootdown-fixtures','kernel-wx-fixtures','stack-guard-fixtures')

def module(name):
    spec=importlib.util.spec_from_file_location('cache_fixture_'+name.replace('-','_'),E.ROOT/'scripts'/(name+'.py'))
    value=importlib.util.module_from_spec(spec);sys.modules[spec.name]=value;spec.loader.exec_module(value);return value

def read(path):return json.loads(path.read_text())

def prepare(evidence):
    """Derive fixture context from native predicates, never launch another VM."""
    stack=module('stack-guard-gate')
    diagnostics=read(evidence/'series.json')['diagnostics']
    E.require(len(diagnostics)==1,'cache fixtures require the selected independent readback')
    name=diagnostics[0];E.safe(name);directory=evidence/name
    stack.DEVICE.V.verify_complete_run(directory)
    import direct_map_evidence as RAM
    owner={'schema':1,'status':'PASS','path':name,'result_sha256':E.sha(directory/'result.json'),
           'result':RAM.owner_readback(directory)}
    path=evidence/'direct-owner-readback.json'
    if path.exists():E.require(read(path)==owner,'cache fixture owner readback changed')
    else:E.write(path,owner)
    actual=stack.runtime_proof(evidence);path=evidence/'stack-runtime.json'
    if path.exists():stack.compare_runtime(read(path)['result'],actual)
    else:stack.receipt(evidence,'runtime',actual)

def summary(results):
    return {'status':'PASS','new_qemu_boots':0,'suites':{
        name:{'cases':len(row['cases']),'names':sorted(c['name'] for c in row['cases'])}
        for name,row in results.items()}}

def coherent_dma_profiles(evidence):
    """Keep absent-PCI compatibility distinct from a missing live-driver proof."""
    verifier=module('verify-device-mapping-cache');native=module('verify-device-mapping')
    selected=read(evidence/'series.json')['runs'];inputs={};cases=[]
    for role,prefix in (('q35','profiles/q35-kvm-smp4-'),('pc','profiles/pc-tcg-smp4-')):
        name=next(name for name in selected if name.startswith(prefix));E.safe(name)
        directory=evidence/name;native.verify_complete_run(directory)
        serial=(directory/'qemu-serial.log').read_text()
        inputs[role]={'path':name,'serial':serial,'sha256':E.sha(directory/'qemu-serial.log')}
    def check(name,serial,expected,positive=False):
        try:proof=verifier.coherent_dma(serial,pci_expected=expected)
        except ValueError as error:
            E.require(not positive,'coherent DMA profile positive rejected: '+name)
            cases.append({'name':name,'status':'NEGATIVE_DETECTED','reason':str(error)})
        else:
            E.require(positive,'coherent DMA profile mutation accepted: '+name)
            cases.append({'name':name,'status':'PASS','proof':proof})
    q35=inputs['q35']['serial'];pc=inputs['pc']['serial']
    marker=next(line for line in q35.splitlines() if line.startswith('[PCI][DMA]'))
    without_dma=q35.replace(marker+'\n','')
    terminal=next(line for line in pc.splitlines() if line.startswith('[BOOT][PROGRESS] ') and
                  line.endswith('status=MCFG_MISSING'))
    check('dma-current-q35',q35,True,True)
    check('dma-native-pc-without-mcfg',pc,False,True)
    check('dma-q35-proof-omitted',without_dma,True)
    check('dma-q35-proof-duplicated',q35+marker+'\n',True)
    check('dma-q35-forged-absent-role',without_dma,False)
    check('dma-pc-missing-cause',pc.replace('[PCI] Error: ACPI MCFG Table not found!\n',''),False)
    check('dma-pc-missing-terminal',pc.replace(terminal+'\n',''),False)
    check('dma-pc-unexpected-driver-proof',pc+marker+'\n',False)
    return {'status':'PASS','new_qemu_boots':0,'cases':cases,
            'inputs':{key:{k:v for k,v in row.items() if k!='serial'} for key,row in inputs.items()}}

def execute(evidence,output):
    output.mkdir(parents=True,exist_ok=False);results={}
    for name in SUITES:
        producer=module(name);row=producer.run(evidence,output/name)
        producer.verify_receipt(row);results[name]=row
    base=next(name for name in read(evidence/'series.json')['runs'] if name.startswith('profiles/q35-kvm-smp4-'))
    for name,args in (('validation-resumption-fixtures',(output/'resumption.json',evidence/base)),
                      ('validation-retention-fixtures',(output/'retention.json',))):
        producer=module(name);row=producer.run(*args);producer.verify_receipt(row);results[name]=row
    architecture=read(evidence/'regression-selection.json')['architecture'];E.safe(architecture)
    attempt=evidence/architecture;captured=read(attempt/'result.json')
    E.require(captured['status']=='PASS' and captured['key']=='architecture' and
              captured['build_input_sha256']==E.identity(E.manifest()),
              'current architecture fixture source/attempt binding')
    # Reuse the complete native fixture producer. A verifier-only revision does
    # not warrant new guest boots or editing the original native receipts.
    row=module('verify-arch-contract').run_fixtures(output/'architecture-driver',attempt/'evidence')
    E.require(row['status']=='PASS' and row['valid_controls']==4 and
              any(r['id']=='dma-current-proof-omitted' and r['status']=='NEGATIVE_DETECTED'
                  for r in row['records']), 'current driver proof omission was not rejected')
    results['architecture-driver-fixtures']={'cases':[{'name':r['id']} for r in row['records']]}
    row=coherent_dma_profiles(evidence)
    E.write(output/'coherent-dma-profiles.json',row)
    results['coherent-dma-profile-fixtures']=row
    return summary(results)

def collect(evidence):
    prepare(evidence);output=evidence/'cache-native-fixtures'/R.stamp()
    result=execute(evidence,output)
    E.write(output/'summary.json',result)
    E.write(evidence/'cache-native-fixtures.json',{'path':output.relative_to(evidence).as_posix(),
            'build_input_sha256':E.identity(E.manifest()),'harness_sha256':E.identity(E.manifest(harness=True)),
            'files':[{'path':p.relative_to(output).as_posix(),'size':p.stat().st_size,'sha256':E.sha(p)}
                     for p in sorted(output.rglob('*')) if p.is_file()]})
    return result

def replay(evidence):
    selection=read(evidence/'cache-native-fixtures.json');E.safe(selection['path']);original=evidence/selection['path']
    E.require(selection['build_input_sha256']==E.identity(E.manifest()) and
              selection['harness_sha256']==E.identity(E.manifest(harness=True)),
              'cache fixture producer identity changed')
    listed=set()
    for row in selection['files']:
        E.safe(row['path']);path=original/row['path']
        E.require(row['path'] not in listed and path.is_file() and not path.is_symlink() and
                  path.stat().st_size==row['size'] and E.sha(path)==row['sha256'],
                  'cache native fixture raw input changed')
        listed.add(row['path'])
    E.require(listed=={p.relative_to(original).as_posix() for p in original.rglob('*') if p.is_file()},
              'cache native fixture inventory is not closed')
    # Read-only fixture context checks. Collection alone creates prerequisite
    # receipts; replay must never repair or add a missing captured input.
    module('direct-map-gate').owner_proof(evidence)
    stack=module('stack-guard-gate')
    transport=object.__new__(module('memory-portable-replay').Transport);transport.paths={}
    for name in read(evidence/'stack-taskman-peak.json')['runs']:
        E.safe(name);directory=evidence/name;launch=read(directory/'launch.json')
        captured_path=Path(launch['cwd'])/evidence.relative_to(E.ROOT)/name/'qemu-serial.log'
        transport.paths[str(captured_path)]=directory/'qemu-serial.log'
    stack.compare_runtime(read(evidence/'stack-runtime.json')['result'],stack.runtime_proof(evidence),transport)
    with tempfile.TemporaryDirectory(prefix='device-cache-native-fixtures-') as temporary:
        with contextlib.redirect_stdout(sys.stderr):
            actual=execute(evidence,Path(temporary)/'results')
    E.require(actual==read(original/'summary.json'),'cache native fixture replay coverage differs')
    return actual
