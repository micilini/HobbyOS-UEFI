#!/usr/bin/env python3
"""Portable C16-A replay: raw guests, complete hosted populations, no new VM."""
import argparse
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import zipfile
from numa_replay import sha, disk_payloads, PAYLOADS
from numa_verify import require
from numa_integration_verify import check
import numa_integration_host_verify as hosted
from numa_integration_host_runner import SUITES

LAB_PROFILES = ('up-512','up-1024','single-2','single-4','single-24','pair-default','pair-slit',
                'four-default','four-slit','four-inverted','wide-33','wide-65','wide-129',
                'ram-32','ram-64','ram-128')
EXPECTED = {('c16-'+p,False) for p in LAB_PROFILES} | \
           {('c16-'+p,True) for p in ('up-512','four-slit','wide-129')}


def command(suite, output):
    if suite in SUITES:
        return ['python3','-B','scripts/numa_integration_host_runner.py','run','--suite',suite,
                '--evidence',str(output)]
    scripts = {
        'capacity':('bash','scripts/test-capacity-host.sh',None),
        'numa-discovery':('python3','scripts/test-numa-host.py','--output'),
        'numa-allocation':('python3','scripts/test-numa-allocation-host.py','--output'),
        'allocator':('python3','scripts/per-cpu-allocator-host.py',None),
        'rcu':('python3','scripts/rcu-host.py',None),
        'numa-stack':('python3','scripts/test-numa-stack-host.py','--output'),
        'serial':('python3','scripts/test-serial-console.py',None),
        'serial-proof':('python3','scripts/test-serial-proof.py','--output'),
        'serial-proof-control':('python3','scripts/test-serial-proof-control.py','--output'),
        'tlb-capacity':('python3','scripts/test-tlb-capacity-host.py','--output'),
        'allocator-startup':('python3','scripts/test-allocator-startup-host.py','--output'),
        'reader-preparation':('python3','scripts/test-reader-preparation-host.py','--output'),
        'serial-defer':('python3','scripts/test-serial-defer-host.py','--output'),
        'tlb-notifications':('python3','scripts/test-tlb-notifications-host.py','--output'),
    }
    if suite in scripts:
        program, script, flag = scripts[suite]
        return [program,*(['-B'] if program=='python3' else []),script,*([flag] if flag else []),str(output)]
    if suite in ('topology','clock','stack'):
        script = {'topology':'cpu-topology-host.py','clock':'tsc-host.py','stack':'test-numa-stack-regressions.py'}[suite]
        return ['python3','-B','scripts/'+script,'run','--output' if suite=='stack' else '--evidence',str(output)]
    require(suite=='command-policy','UNKNOWN_HOST_SUITE')
    return ['python3','-B','scripts/test-command-policy.py']


HOST_SUITES = ('capacity','numa-discovery','numa-allocation','allocator',*SUITES,'rcu','topology','clock',
               'stack','numa-stack','serial','serial-proof','serial-proof-control','command-policy','tlb-capacity',
               'allocator-startup','reader-preparation','serial-defer','tlb-notifications')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle',type=Path,default=Path.cwd())
    parser.add_argument('--output',type=Path,required=True)
    parser.add_argument('--retained-only',action='store_true')
    args = parser.parse_args()
    root = args.bundle.resolve(); out = args.output.resolve(); out.mkdir(parents=True,exist_ok=False)
    source, evidence = root/'source', root/'evidence'
    manifest = json.loads((root/'manifest.json').read_text())
    for name, row in manifest['files'].items():
        path = root/name
        require(path.resolve().is_relative_to(root) and path.is_file() and not path.is_symlink(), 'MANIFEST_PATH')
        require(path.stat().st_size==row['bytes'] and sha(path)==row['sha256'], 'MANIFEST_BYTES '+name)
    require({str(p.relative_to(root)) for p in root.rglob('*') if p.is_file()}==set(manifest['files'])|{'manifest.json'},
            'MANIFEST_CLOSURE')
    runtime = (evidence/'final-runtime-commit.txt').read_text().strip()
    require(manifest['runtime_commit']==runtime, 'RUNTIME_COMMIT')
    frozen = json.loads((evidence/'final-runtime-sources.json').read_text())
    for name, digest in frozen.items(): require(sha(source/name)==digest, 'RUNTIME_SOURCE '+name)
    runs = json.loads((evidence/'final-runs.json').read_text())
    require(len(runs)==len(set(runs))==len(EXPECTED), 'GUEST_POPULATION')
    candidates = {}; payloads = {}
    selected = json.loads((evidence/'candidate-selection.json').read_text())
    require(set(selected)=={'lab','production'}, 'CANDIDATE_ROLES')
    for role, name in selected.items():
        require(Path(name).name==name and name.startswith('candidate-'), 'CANDIDATE_PATH')
        candidate = evidence/name; candidates[role] = candidate
        identity = json.loads((evidence/(name+'.json')).read_text())
        for filename, row in identity['files'].items():
            require(sha(candidate/filename)==row['sha256'] and (candidate/filename).stat().st_size==row['bytes'],
                    'CANDIDATE_IDENTITY')
        payloads[role] = disk_payloads(candidate/'hobbyos.img',out/('payload-'+role))
        require(payloads[role]['kernel.elf']['sha256']==sha(candidate/'kernel.elf') and
                payloads[role]['BOOTX64.EFI']['sha256']==sha(candidate/'BOOTX64.EFI'), 'CANDIDATE_FAT')
    results, disks, roles = [], [], set()
    for name in runs:
        require(Path(name).name==name, 'GUEST_PATH')
        directory = evidence/name; result = check(directory)
        require(json.loads(json.dumps(result))==json.loads((directory/'result.json').read_text()), 'GUEST_RESULT '+name)
        meta = json.loads((directory/'launch.json').read_text())
        key = meta['profile'],meta['production']; require(key not in roles, 'DUPLICATE_GUEST_ROLE'); roles.add(key)
        role = 'production' if meta['production'] else 'lab'
        require(meta['source_files']==frozen and meta['kernel']==sha(candidates[role]/'kernel.elf') and
                meta['image']==sha(candidates[role]/'hobbyos.img'), 'GUEST_SOURCE_AND_IMAGE')
        disk = json.loads((directory/'postrun-image.json').read_text())
        with tempfile.TemporaryDirectory(prefix='disk-',dir=out) as temp:
            temp = Path(temp)
            with zipfile.ZipFile(directory/'postrun-image.zip') as archive:
                require(archive.namelist()==['guest.img'] and archive.testzip() is None, 'POSTRUN_ZIP')
                with archive.open('guest.img') as stream, (temp/'guest.img').open('xb') as target:
                    shutil.copyfileobj(stream,target)
            require(sha(temp/'guest.img')==disk['sha256'] and (temp/'guest.img').stat().st_size==disk['bytes'],
                    'POSTRUN_BYTES')
            observed = disk_payloads(temp/'guest.img',temp/'payloads')
            require({k:observed[k] for k in PAYLOADS}=={k:payloads[role][k] for k in PAYLOADS}, 'POSTRUN_PAYLOADS')
        results.append(result); disks.append(dict(run=name,sha256=disk['sha256']))
    require(roles==EXPECTED, 'GUEST_ROLE_CLOSURE')
    allocation = {r['discovery']['profile']:r['allocation']['remote'] for r in results if 'allocation' in r}
    require(allocation['c16-four-slit']==1 and allocation['c16-four-inverted']==2, 'DISTANCE_INVERSION')
    gates = json.loads((evidence/'final-gates.json').read_text())
    expected_gates = {
        'deps':(['make','deps-check'],'[INFO] scope=all'),
        'kernel':(['make','kernel-check','JOBS=3','SELFTEST=1','DEBUG_ASSERT=1','SERIAL_CONSOLE=1',
                   'KERNEL_EXTRA_CFLAGS=-fstack-usage'],'kernel-check'),
        'stack':(['make','stack-check','JOBS=3','SELFTEST=1','DEBUG_ASSERT=1','SERIAL_CONSOLE=1'],'stack-check: PASS'),
        'image':(['make','image','SELFTEST=1','DEBUG_ASSERT=1','SERIAL_CONSOLE=1','KERNEL_EXTRA_CFLAGS=-fstack-usage'],'mcopy'),
        'production':(['make','production-image','JOBS=3'],'production'),
    }
    require(set(gates)==set(expected_gates), 'BUILD_GATE_POPULATION')
    for key, (argv, marker) in expected_gates.items():
        name = gates[key]; receipt = json.loads((evidence/(name+'.json')).read_text()); log = evidence/(name+'.log')
        require(receipt['exit']==0 and receipt['argv']==argv and sha(log)==receipt['log_sha256'] and
                receipt['started']<receipt['ended'] and marker in log.read_text(), 'BUILD_GATE '+key)
    producer = Path(json.loads((evidence/runs[0]/'receipt.json').read_text())['cwd'])
    calls = []
    def invoke(name, argv, seconds=7200):
        with (out/(name+'.log')).open('xb') as log:
            result = subprocess.run(argv,cwd=source,stdout=log,stderr=subprocess.STDOUT,timeout=seconds)
        calls.append(dict(name=name,argv=argv,exit=result.returncode,log_sha256=sha(out/(name+'.log'))))
        (out/'commands.json').write_text(json.dumps(calls,indent=2)+'\n')
        require(result.returncode==0, 'REPLAY_COMMAND '+name)
    serial_selection = json.loads((evidence/'serial-qemu-selection.json').read_text())
    require(set(serial_selection)=={'capture','candidates'} and
            all(Path(v).name==v for v in serial_selection.values()), 'SERIAL_SELECTION')
    serial_root = evidence/serial_selection['capture']
    serial_candidates = evidence/serial_selection['candidates']
    for role in ('human','automatic','production'):
        candidate = serial_candidates/role
        identity = json.loads((candidate/'identity.json').read_text())
        require(identity['source_files']==frozen, 'SERIAL_CANDIDATE_SOURCE')
        for filename, row in identity['files'].items():
            require(sha(candidate/filename)==row['sha256'] and (candidate/filename).stat().st_size==row['bytes'],
                    'SERIAL_CANDIDATE_BYTES')
        observed = disk_payloads(candidate/'hobbyos.img',out/('serial-payload-'+role))
        require(observed['kernel.elf']['sha256']==sha(candidate/'kernel.elf') and
                observed['BOOTX64.EFI']['sha256']==sha(candidate/'BOOTX64.EFI'), 'SERIAL_CANDIDATE_FAT')
    for role in ('human','automatic','smp24','production','smp65'):
        directory = serial_root/role
        bound = json.loads((directory/'source.json').read_text())
        require(bound['campaign']=='c16-integration-v1' and bound['files']==frozen and
                bound['collector_sha256']==sha(source/'scripts/test-serial-qemu.py'), 'SERIAL_GUEST_SOURCE')
        admissions = list((directory/'resource-attempts').glob('*/storage.json'))
        require(len(admissions)==1, 'SERIAL_ADMISSION_POPULATION')
        admission = json.loads(admissions[0].read_text())
        require(admission['status']=='AVAILABLE' and admission['purpose']=='before-native' and
                admission['admission_floor_bytes']==4*1024**3 and not admission['failed_filesystems'], 'SERIAL_ADMISSION')
        candidate = serial_candidates/('automatic' if role in ('smp24','smp65') else role)
        disk = json.loads((directory/'postrun-image.json').read_text())
        with tempfile.TemporaryDirectory(prefix='serial-disk-',dir=out) as temp:
            temp = Path(temp)
            with zipfile.ZipFile(directory/'postrun-image.zip') as archive:
                require(archive.namelist()==['guest.img'] and archive.testzip() is None,'SERIAL_POSTRUN_ZIP')
                with archive.open('guest.img') as stream,(temp/'guest.img').open('xb') as target:
                    shutil.copyfileobj(stream,target)
            require(sha(temp/'guest.img')==disk['sha256'] and (temp/'guest.img').stat().st_size==disk['bytes'],
                    'SERIAL_POSTRUN_BYTES')
            actual = disk_payloads(temp/'guest.img',temp/'actual')
            original = disk_payloads(candidate/'hobbyos.img',temp/'original')
            require({k:actual[k] for k in PAYLOADS}=={k:original[k] for k in PAYLOADS},'SERIAL_POSTRUN_PAYLOADS')
    invoke('retained-serial-qemu',['python3','-B','scripts/test-serial-qemu.py','--verify','--with-wide',
        '--output',str(serial_root),'--candidates',str(serial_candidates)])
    invoke('serial-prompt-order',['python3','-B','scripts/test-serial-prompt-order.py',
        '--capture',str(evidence/'serial-qemu03/human'),'--output',str(out/'serial-prompt-order')])
    require(json.loads((out/'serial-prompt-order/result.json').read_text())==
            json.loads((evidence/'serial-prompt-order01/result.json').read_text()),'SERIAL_PROMPT_REPLAY')
    # Replay the previous single-response records under their source selection.
    # It remains outside the nineteen current roles.
    old=evidence/'qemu26'
    require(check(old)==json.loads((old/'result.json').read_text()),'LEGACY_CAPACITY_REPLAY')
    # Mandatory legacy bring-up families have their own complete populations.
    # This is separate from the per-boot IRQ queries in the NUMA matrix.
    bringup = json.loads((evidence/'bringup-selection.json').read_text())
    require(set(bringup)=={'interrupts','clockevent'},'BRINGUP_SELECTION')
    for family,name in bringup.items():
        require(Path(name).name==name,'BRINGUP_PATH')
        invoke('retained-'+family,['python3','-B','scripts/numa-integration-bringup.py','verify',
            '--family',family,'--evidence',str(evidence/name),'--source-root',str(source)])
    selection = json.loads((evidence/'host-selection.json').read_text())
    require(set(selection)==set(HOST_SUITES), 'HOST_SUITE_CLOSURE')
    retained = {'lock-graph':hosted.graph(source,producer,evidence/'reader-graph02')}
    local_readers = {
        'capacity':lambda d:hosted.capacity(d),
        'numa-discovery':lambda d:hosted.discovery(source,producer,d),
        'numa-allocation':lambda d:hosted.allocators(source,producer,d),
        'allocator':lambda d:hosted.allocators(source,producer,d,True),
        'rcu':lambda d:hosted.rcu(source,producer,d),
        'numa-stack':lambda d:hosted.stack(source,producer,d),
        'serial':lambda d:hosted.serial(source,producer,d),
        'serial-proof':lambda d:hosted.serial_proof(source,producer,d),
        'serial-proof-control':lambda d:hosted.serial_control(source,producer,d),
        'tlb-capacity':lambda d:hosted.tlb_capacity(source,producer,d),
    }
    for suite in HOST_SUITES:
        selected = selection[suite]; name = selected['gate']
        gate = json.loads((evidence/(name+'.json')).read_text()); log = evidence/(name+'.log')
        require(gate['exit']==0 and gate['started']<gate['ended'] and sha(log)==gate['log_sha256'], 'HOST_GATE '+suite)
        expected = command(suite,'OUTPUT')
        require(len(gate['argv'])==len(expected) and all(a==b for a,b in zip(gate['argv'],expected) if b!='OUTPUT'),
                'HOST_GATE_COMMAND '+suite)
        if suite=='command-policy':
            require(log.read_text().count('command-policy: PASS role=')==33 and
                    'actual_registry_executions=33' in log.read_text(), 'COMMAND_POLICY')
            retained[suite] = dict(status='PASS',executions=33)
            continue
        name = selected['directory']; require(Path(name).name==name and Path(gate['argv'][-1]).name==name, 'HOST_PATH')
        directory = evidence/name
        if suite in ('allocator-startup','reader-preparation','serial-defer','tlb-notifications'):
            argv = command(suite,directory) + ['--verify']
            invoke('retained-'+suite,argv)
            retained[suite] = dict(status='PASS',verification_log='retained-'+suite+'.log')
        elif suite in local_readers: retained[suite] = local_readers[suite](directory)
        else:
            argv = command(suite,directory); argv[argv.index('run')] = 'verify'
            invoke('retained-'+suite,argv)
            retained[suite] = dict(status='PASS',verification_log='retained-'+suite+'.log')
    captures = {(json.loads((evidence/n/'launch.json').read_text())['profile'],
                 json.loads((evidence/n/'launch.json').read_text())['production']):evidence/n for n in runs}
    for tool, profile in [('test-numa-records.py','c16-four-slit'),
                          ('test-numa-allocation-records.py','c16-four-slit'),
                          ('test-numa-allocation-records.py','c16-four-inverted'),
                          ('test-numa-scheduler-records.py','c16-four-slit'),
                          ('test-numa-integration-records.py','c16-single-4'),
                          ('test-numa-topology-records.py','c16-wide-33'),
                          ('test-numa-topology-records.py','c16-wide-65'),
                          ('test-numa-topology-records.py','c16-wide-129'),
                          ('test-tlb-capacity-records.py','c16-wide-65'),
                          ('test-tlb-capacity-records.py','c16-wide-129')]:
        name = Path(tool).stem+'-'+profile
        invoke(name,['python3','-B','scripts/'+tool,'--capture',str(captures[profile,False]),'--output',str(out/name)])
    invoke('export-watch-controls',['python3','-B','scripts/test-numa-export-watch.py',
        '--output',str(out/'export-watch-controls')])
    for profile in ('c16-up-512','c16-wide-129'):
        invoke('reader-preparation-'+profile,['python3','-B','scripts/test-reader-preparation-records.py',
            '--native',str(captures[profile,False]),'--output',str(out/('reader-preparation-'+profile+'.json'))])
        invoke('allocator-budget-'+profile,['python3','-B','scripts/test-allocator-budget-records.py',
            '--native',str(captures[profile,False]),'--output',str(out/('allocator-budget-'+profile+'.json'))])
    if not args.retained_only:
        invoke('fresh-lock-graph',['python3','-B','scripts/lock-graph-tests.py',
                                  '--evidence',str(out/'fresh-lock-graph')])
        require(hosted.graph(source,source,out/'fresh-lock-graph')==retained['lock-graph'],'GRAPH_REPLAY')
        for suite in HOST_SUITES:
            invoke('fresh-'+suite,command(suite,out/('fresh-'+suite)))
    report = dict(status='PASS_C16_A_OFFLINE_REPLAY',runtime_commit=runtime,guests=results,disks=disks,
                  retained_hosted=retained,commands=calls,retained_only=args.retained_only,
                  new_guest_boots=0,new_kernel_builds=0,new_physical_runs=0,timing_authority=False)
    (out/'result.json').write_text(json.dumps(report,indent=2)+'\n')
    print(json.dumps(dict(status=report['status'],guest_roles=len(results),commands=len(calls))))
    return 0


if __name__=='__main__': raise SystemExit(main())
