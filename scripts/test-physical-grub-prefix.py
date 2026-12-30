#!/usr/bin/env python3
"""Check retained physical credit against original files and damaged copies."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil

p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--plan',type=Path,required=True)
p.add_argument('--output',type=Path,required=True)
args=p.parse_args()
spec=importlib.util.spec_from_file_location('physical_runner',Path(__file__).with_name('run-grub-workloads-physical.py'))
runner=importlib.util.module_from_spec(spec);spec.loader.exec_module(runner)
plan=json.loads(args.plan.read_text());source=plan['source_ids']['c3'];identity=plan['menu_identity']
runner.retained_c3(plan,source,identity)
args.output.mkdir(parents=True,exist_ok=False)
scratch=args.output/'damaged-copy';shutil.copytree(plan['retained_c3'],scratch)
changed=copy.deepcopy(plan);changed['retained_c3']=str(scratch.resolve())
original={str(f.relative_to(scratch)):f.read_bytes() for f in scratch.rglob('*') if f.is_file()}
refused=[]

def restore():
    for name,data in original.items():(scratch/name).write_bytes(data)

def rehash():
    m=json.loads((scratch/'retention.json').read_text())
    m['files']={name:hashlib.sha256((scratch/name).read_bytes()).hexdigest() for name in m['files']}
    (scratch/'retention.json').write_text(json.dumps(m))

def reject(name,candidate=changed):
    try:runner.retained_c3(candidate,source,identity)
    except (AssertionError,ValueError,KeyError):refused.append(name)
    else:raise AssertionError('accepted '+name)

for name,path,key,value in [
        ('failed-role','00-c3/result.json','status','FAIL'),
        ('wrong-source','00-c3/result.json','source_id','0000000000000000'),
        ('virtual-result','00-c3/replay.json','environment','qemu'),
        ('incomplete-capture','00-c3/capture/exit.json','failure','incomplete'),
        ('incomplete-controller','00-c3/capture/control.json','stage','WORKLOAD'),
        ('ack-only-reset','00-c3-reset/capture/control.json','profile','R1_TERMINAL_RESET_ACK_OPERATOR_MENU'),
        ('unconfirmed-reset','00-c3-reset/capture/control.json','stage','GRUB')]:
    restore();f=scratch/path;row=json.loads(f.read_text());row[key]=value;f.write_text(json.dumps(row));rehash();reject(name)
restore();f=scratch/'00-c3/capture/control.json';row=json.loads(f.read_text());row['grub']['thermal_samples'][-1]['millidegrees_c']=49000;f.write_text(json.dumps(row));rehash();reject('out-of-window')
restore();f=scratch/'00-c3/capture/boot.log';f.write_bytes(f.read_bytes()[:-1]);rehash();reject('truncated-original')
restore();f=scratch/'fresh-replay.json';f.write_bytes(f.read_bytes()+b' ');rehash();reject('different-fresh-replay')
restore();f=scratch/'retention.json';row=json.loads(f.read_text());row['files'].pop('00-c3/capture/boot.log');f.write_text(json.dumps(row));reject('unbound-input')
restore();other=copy.deepcopy(changed);other['thermal_range_millidegrees_c']=[36000,46000];reject('different-conditioning',other)
restore();runner.retained_c3(changed,source,identity)
receipt=dict(status='PASS_RETAINED_PHYSICAL_C3_AND_REFUSALS',positive_original=True,
             positive_copy=True,rejected=refused,authority='Retained original physical bytes; no new guest or hardware credit')
(args.output/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
print(json.dumps(receipt))
