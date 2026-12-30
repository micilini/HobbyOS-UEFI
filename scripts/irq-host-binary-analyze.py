#!/usr/bin/env python3
"""Replay binary coverage, native identities and conservative local correlations."""
import argparse
from collections import Counter
import gzip
import hashlib
import importlib.util
import json
from pathlib import Path
import re
import memory_evidence as E
import irq_host_binary as B
import irq_host_trace_events as T
import irq_host_resident as R
import irq_observer_maxima as M


def read(path):return json.loads(path.read_text())


def observer(path):
    spec=importlib.util.spec_from_file_location('binary_guest_observer',Path(__file__).with_name('irq-latency-observer-trace.py'))
    module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
    return module.from_serial(path.read_bytes(),8)


def stream(directory, layouts, before, after, consume):
    cpus=range(12)
    T.loss_check(before,after,cpus)
    manifest=read(directory/'manifest.json')
    E.require({r['file'] for r in manifest['files']}=={f'cpu{c}.raw.gz' for c in cpus} and
              len(manifest['files'])==12,'BINARY_CPU_FILE_COVERAGE')
    report=[];kinds=Counter()
    for row in manifest['files']:
        path=directory/row['file'];cpu=int(path.name.split('.')[0][3:])
        E.require(E.sha(path)==row['gzip_sha256'],'BINARY_COMPRESSED_IDENTITY')
        with gzip.open(path,'rb') as source:
            digest=hashlib.sha256();size=0
            while chunk:=source.read(1048576):digest.update(chunk);size+=len(chunk)
        E.require(digest.hexdigest()==row['raw_sha256'],'BINARY_RAW_IDENTITY')
        E.require(size==row['raw_bytes'],'BINARY_RAW_LENGTH')
        count=0;first=last=None
        for event in B.records(path,cpu,layouts):
            kinds[event['kind']]+=1
            if first is None:first=event['tsc']
            last=event['tsc'];count+=1;consume(event)
        def field(state,name):return int(re.search(r'^'+re.escape(name)+r':\s*(\d+)$',state['cpu'+str(cpu)],re.M)[1])
        E.require(field(after,'read events')-field(before,'read events')==count,'BINARY_KERNEL_RECORD_COUNT')
        E.require(field(after,'entries')==0,'BINARY_UNDRAINED_RECORDS')
        E.require(row['raw_bytes']%4096==0,'BINARY_RAW_BYTE_BOUNDARY')
        report.append(dict(cpu=cpu,events=count,first_tsc=first,last_tsc=last,**row))
    receipt=read(directory/'reader-exit.json')
    E.require(receipt['status']==0 and all(receipt['positions'][r['file'].split('.')[0]]==r['raw_bytes'] for r in report),
              'BINARY_READER_RECEIPT')
    return {'files':report,'events':sum(r['events'] for r in report),'kinds':dict(kinds),'losses':0}


def analyze(native,capture,contract,*,calibration_maxima=False):
    original=read(native/'result.json');launch=read(native/'launch.json');boot=read(native/'boot-receipt.json')
    candidate=read(native/'candidate.json')
    E.require(E.verify_candidate(candidate,read(native/'build-receipt.json'))==original['candidate_id'],'NATIVE_CANDIDATE')
    for key in ('candidate_id','vm_id','boot_id','launch_id'):
        E.require(original[key]==launch[key]==boot[key],'NATIVE_BOOT_IDENTITY')
    receipt=read(capture/'capture.json');start=read(capture/'start.json')
    E.require(receipt['trace_enabled'] and receipt['binary_capture'] and receipt['stop_cause'] is None and
              receipt['global_configuration_unchanged'] and receipt['instance_removed'],'INCOMPLETE_BINARY_CAPTURE')
    config=read(capture/'configuration.json');wc=read(capture/'window-configuration.json')
    for c in (config,wc):
        E.require('[x86-tsc]' in c['trace_clock'] and c['current_tracer'].strip()=='nop','BINARY_CLOCK_DOMAIN')
    for name,sha in contract['format_sha256'].items():
        E.require(E.sha(capture/'formats'/name/'format')==sha,'BINARY_FORMAT_IDENTITY')
    E.require(read(capture/'event-filters.json')['syscalls/sys_enter_ioctl'].strip()==contract['ioctl_filter'],
              'CONFIGURATION_FILTER')
    E.require(E.sha(capture/'header_page')==contract['header_page_sha256'],'BINARY_PAGE_ABI')
    identity=read(capture/'qmp-identity.json');cpus=identity['cpus']
    E.require(identity['vm_id']==original['vm_id'] and len(cpus)==8,'QMP_VM_IDENTITY')
    tids={r['thread-id']:r['apic-id'] for r in cpus}
    E.require(len(tids)==len(set(tids.values()))==len({r['cpu-index'] for r in cpus})==8,'QMP_CPU_IDENTITY')
    for c in cpus:
        E.require(int(c['proc-stat'].split('(',1)[0])==c['thread-id'] and int(c['proc-identity']['Tgid'])==boot['pid'],
                  'QMP_LIFETIME_IDENTITY')
    guest=observer(native/'qemu-serial.log')
    serial=(native/'qemu-serial.log').read_text()
    slots={int(a):int(b) for a,b in re.findall(r'\[CPU_STATE\]\[READY\] slot=(\d+) apic=(\d+)',serial)}
    E.require(set(slots)==set(range(8)) and set(slots.values())==set(tids.values()),'GUEST_APIC_IDENTITY')
    by_apic={r['apic-id']:r for r in cpus}
    allowances={r['cpu']:r['unchanged_allowance_cycles'] for r in guest['cpu_roles'] if r['role']==1}
    probes=[dict(p,tid=by_apic[slots[p['cpu']]]['thread-id']) for p in guest['probes'] if p['valid'] and p['role']==1 and
            p['segments_cycles']['envelope']>allowances[p['cpu']]]
    selection = M.select(guest) if calibration_maxima else []
    selected_probes = [dict(r['probe'],tid=by_apic[slots[r['probe']['cpu']]]['thread-id']) for r in selection]
    meta=[];scheduler=[]
    def control(event):
        if event['kind'].startswith('sched_') and event['kind'] not in ('sched_process_fork','sched_process_exit','sched_process_free'):
            if event['kind']=='sched_switch' and (event['prev'] in tids or event['next'] in tids):
                scheduler.append({k:v for k,v in event.items() if k!='fields'})
        else:meta.append(event)
    layouts=B.formats(capture/'formats')
    continuous=stream(capture/'continuous',layouts,read(capture/'stats-before.json'),read(capture/'stats-after.json'),control)
    ancestry=T.descendants(meta,start['seed_pid'],{boot['pid'],*tids})
    owned={start['seed_pid']}
    for _ in range(len(meta)+1):
        expanded=owned|{e['child'] for e in meta if e['kind']=='sched_process_fork' and e['parent'] in owned}
        if expanded==owned:break
        owned=expanded
    ioctls=[e for e in meta if e['kind']=='sys_enter_ioctl' and e['pid'] in owned]
    E.require(sum(e['cmd']==0xae01 for e in ioctls)==1,'UNIQUE_VM_CREATION')
    E.require(sorted(e['arg'] for e in ioctls if e['cmd']==0xae41)==sorted(tids.values()),'VCPU_CREATION_COVERAGE')
    host=read(native/'host-before.json')
    flags=re.findall(r'^flags\s*:\s*(.*)$',host['cpuinfo'],re.M)
    frequency=contract.get('native_frequency_proof')
    khz=None
    if frequency is not None:
        E.require(frequency['boot_id']==host['host_boot_id'].strip() and
                  frequency['kernel_release']==contract['kernel_release'] and
                  'CONFIG_SMP=y' in frequency['kernel_config'] and
                  'CONFIG_X86_64=y' in frequency['kernel_config'] and not frequency['tsc_early_override_present'],
                  'NATIVE_FREQUENCY_HOST_BINDING')
        E.require(flags and all('tsc_known_freq' in f.split() for f in flags),'UNKNOWN_NATIVE_TSC_FREQUENCY')
        khz=frequency['tsc_khz']
        E.require(isinstance(khz,int) and khz>0 and
                  any(f'Detected {khz//1000}.{khz%1000:03d} MHz TSC' in line for line in frequency['tsc_boot_messages']),
                  'NATIVE_FREQUENCY_READBACK')
    scale=T.unit_scale(meta,owned,bool(flags) and all('constant_tsc' in f.split() for f in flags),khz)
    windows=read(capture/'windows.json')
    E.require(windows['instance_removed'] and [r['role'] for r in windows['records']]==[0,1] and
              all(r['stop_cause']=='JOINED_CALIBRATION_REPORT' for r in windows['records']),'INCOMPLETE_BINARY_WINDOWS')
    begins=windows['records'][0]['continuous_raw_begin']
    offsets=[e for e in meta if e['kind']=='kvm_write_tsc_offset']
    E.require(offsets and {e['vcpu'] for e in offsets}==set(tids.values()) and
              all(e['raw_offset']<begins['cpu'+str(e['cpu'])] for e in offsets),'OFFSET_NOT_CAPTURED_BEFORE_CALIBRATION')
    values={e['next'] for e in offsets}
    E.require(len(values)==1,'UNSUPPORTED_CHANGING_OFFSET_EPOCH')
    offset=values.pop()
    E.require(all(e['previous'] in (0,offset) for e in offsets) and
              all(sum(e['previous']==0 and e['vcpu']==a for e in offsets)==1 for a in tids.values()),'INITIAL_OFFSET_CHAIN')
    model=R.Windows(probes,tids,offset)
    maxima_models = {role:R.Windows([p for p in selected_probes if p['role']==role],tids,offset)
                     for role in (0,1)} if calibration_maxima else {}
    window_reports=[];reasons=Counter()
    for row in windows['records']:
        def consume(event):
            E.require(event['kind'] in ('kvm_entry','kvm_exit') and event['pid'] in tids and
                      event['vcpu']==tids[event['pid']],'KVM_THREAD_IDENTITY')
            if event['kind']=='kvm_exit':
                reasons[event['reason']]+=1
                E.require(event['reason'].split()[0] not in ('RDTSC','RDTSCP','VMON','VMLAUNCH','VMRESUME','VMPTRLD'),
                          'TRAPPED_OR_NESTED_COUNTER')
            if row['role']==1:model.observe(event)
            if calibration_maxima:maxima_models[row['role']].observe(event)
        report=stream(capture/f"kvm-window-{row['role']}",layouts,row['stats_before'],row['stats_after'],consume)
        E.require(sum(f['raw_bytes'] for f in report['files'])==row['raw_bytes'],'WINDOW_RAW_BYTES')
        window_reports.append(report)
    correlations=[]
    for probe in probes:
        row=model.correlate(probe,allowances[probe['cpu']],scheduler)
        cpu=by_apic[slots[probe['cpu']]]
        row.update(vm_id=original['vm_id'],boot_id=original['boot_id'],candidate_id=original['candidate_id'],
                   apic=cpu['apic-id'],vcpu_index=cpu['cpu-index'],tid=cpu['thread-id'],
                   thread_start_ticks=int(cpu['proc-stat'].rsplit(')',1)[1].split()[19]))
        correlations.append(row)
    statuses=Counter(r['status'] for r in correlations)
    status=('NOT_REPRODUCED_IN_FINITE_DIAGNOSTIC' if not correlations else
            'CAUSAL_INTERFERENCE_OBSERVED' if statuses['CAUSAL_INTERSECTION'] else
            'BLOCKED_CROSS_DOMAIN_ALIGNMENT' if statuses['INSUFFICIENT_LOCAL_ALIGNMENT'] else 'UNRESOLVED_WITH_COMPLETE_TRACE')
    result = dict(schema=1,status=status,vm_id=original['vm_id'],boot_id=original['boot_id'],candidate_id=original['candidate_id'],
        continuous=continuous,windows=window_reports,exit_reasons=dict(reasons),scale=scale,offset_events=offsets,
        ancestry=ancestry,correlations=correlations,correlation_statuses=dict(statuses),guest=guest,
        host_cpus_by_tid={str(k):sorted(v) for k,v in model.activity.items()},losses=0,
        timing_acceptance=False,product_status='BLOCKED_TIMING_AUTHORITY',qualified_series='INCOMPLETE_QUALIFIED_SERIES',
        limits=['Binary transport success does not qualify timing. All original guest probes and allowances remain intact.',
                'Probe-local residency handles migration outside a probe; probes containing a scheduler switch remain unresolved here.',
                'No cross-CPU clock bridge, scheduler cost subtraction or constant instrumentation overhead is claimed.'])
    if calibration_maxima:
        expanded=[]
        for chosen,probe in zip(selection,selected_probes):
            row=maxima_models[probe['role']].correlate(probe,chosen['allowance_guest_cycles'],scheduler)
            cpu=by_apic[slots[probe['cpu']]]
            row.update(selection=chosen['selection'],vm_id=original['vm_id'],boot_id=original['boot_id'],
                       candidate_id=original['candidate_id'],apic=cpu['apic-id'],vcpu_index=cpu['cpu-index'],
                       tid=cpu['thread-id'],thread_start_ticks=int(cpu['proc-stat'].rsplit(')',1)[1].split()[19]))
            expanded.append(row)
        result['calibration_maxima'] = dict(selection='All CPU/role maxima including ties, plus every original post exceedance',
            correlations=expanded,statuses=dict(Counter(r['status'] for r in expanded)),new_boots=0,timing_acceptance=False)
    return result


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    for name in ('native','capture','contract','output'):parser.add_argument('--'+name,type=Path,required=True)
    parser.add_argument('--calibration-maxima',action='store_true',help='Add all pre/post maxima; preserve original post diagnostic and native gate')
    args=parser.parse_args()
    result=analyze(args.native,args.capture,read(args.contract),calibration_maxima=args.calibration_maxima)
    with args.output.open('x') as target:json.dump(result,target,sort_keys=True);target.write('\n')
    print(json.dumps({k:result[k] for k in ('status','vm_id','correlation_statuses','losses','timing_acceptance')}))
