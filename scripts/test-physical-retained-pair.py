#!/usr/bin/env python3
"""Actual retained-byte controls and a no-device resume boundary exercise."""
import argparse
import copy
import hashlib
import importlib.util
import json
from pathlib import Path
import shutil
from unittest.mock import patch

import physical_workload_pair as P


def run(plan_path, output):
    plan = json.loads(plan_path.read_text())
    validated = P.load(plan)
    count = len(validated[1])
    next_role = plan['order'][count]
    next_name = f'{count:02}-{next_role}'
    output.mkdir(parents=True, exist_ok=False)
    scratch = output/'damaged-copy'
    shutil.copytree(plan['retained_pair'], scratch)
    candidate = copy.deepcopy(plan)
    candidate['retained_pair'] = str(scratch.resolve())
    original = {str(p.relative_to(scratch)): p.read_bytes() for p in scratch.rglob('*') if p.is_file()}
    dirty, refused = set(), []

    def write(name, data):
        dirty.add(name)
        (scratch/name).write_bytes(data)

    def change(name, edit):
        value = json.loads((scratch/name).read_text())
        edit(value)
        write(name, (json.dumps(value, indent=2)+'\n').encode())

    def restore():
        for name in dirty:
            (scratch/name).write_bytes(original[name])
        dirty.clear()

    def rehash():
        change('retention.json', lambda m: m.update(files={name:P.sha(scratch/name) for name in m['files']}))

    def reject(name, reason, alternative=None):
        try:
            P.load(candidate if alternative is None else alternative)
        except (AssertionError, ValueError, KeyError) as error:
            assert reason in str(error), (name, reason, repr(error))
            refused.append(dict(name=name, reason=str(error)))
        else:
            raise AssertionError('accepted '+name)

    for name, file, key, value, reason in [
        ('failed-current', '01-current/result.json', 'status', 'FAIL', 'role identity/status'),
        ('wrong-position', '01-current/result.json', 'index', 3, 'role identity/status'),
        ('wrong-current-source', '01-current/result.json', 'source_id', '0000000000000000', 'role source'),
        ('virtual-current', '01-current/replay.json', 'environment', 'qemu', 'physical environment'),
        ('incomplete-current', '01-current/capture/control.json', 'stage', 'WORKLOAD', 'closed controllers'),
        ('lost-capture', '00-c3/capture/exit.json', 'failure', 'truncated', 'closed captures'),
        ('changed-measurement', '01-current/replay.json', 'measurement_profile', 'legacy', 'role profiles'),
        ('changed-deadline', '01-current/capture/control.json', 'transport_seconds', [720,600,3600], 'role profiles'),
        ('ack-only-reset', '01-current-reset/capture/control.json', 'profile', 'R1_TERMINAL_RESET_ACK_OPERATOR_MENU', 'terminal reset binding'),
        ('unfinished-reset', '01-current-reset/capture/control.json', 'stage', 'GRUB', 'closed controllers'),
        ('premature-keyboard', '01-current/human-mem-request.json', 'after_bytes', 0, 'keyboard boundary'),
        ('false-keyboard-receipt', '01-current/owner-keyboard-confirmation.json', 'observed_mem', 'invented', 'keyboard confirmation'),
        ('unconfirmed-recovery', 'operator-grub-recovery.json', 'operator_confirmed_grub', False, 'operator recovery confirmation'),
    ]:
        restore(); change(file, lambda d: d.update({key:value})); rehash(); reject(name, reason)
    restore()
    change('00-c3/capture/control.json', lambda d:d['grub']['thermal_samples'][-1].update(millidegrees_c=49000))
    rehash(); reject('cold-retained-round', 'three conditioned samples')
    restore()
    change('interruption/owner-pause-result.json', lambda d:d['partial'].update(credit=True))
    rehash(); reject('partial-credit', 'preserved owner pause')
    restore(); write('interruption/02-c3/capture/boot.log', original['interruption/02-c3/capture/boot.log'][:-1])
    rehash(); reject('partial-evidence-lost', 'partial capture identity')
    restore(); write('01-current/capture/boot.log', original['01-current/capture/boot.log'][:-1])
    rehash(); reject('current-truncated', 'raw identity')
    restore()
    change('01-current/replay.json', lambda d:d['workloads'][0]['window']['classes'][0].update(hold_ns=0))
    change('01-current-reset/capture/control.json', lambda d:d.update(previous_replay_sha256=P.sha(scratch/'01-current/replay.json')))
    rehash(); reject('changed-numeric-replay', 'fresh identical semantic replay current')
    restore()
    raw = original['01-current-reset/capture/boot.log']
    raw = raw[:raw.index(b'HOBBYOS_GRUB_READY_')]
    write('01-current-reset/capture/boot.log', raw)
    change('01-current-reset/capture/exit.json', lambda d:d.update(bytes=len(raw)))
    rehash(); reject('reset-without-observed-menu', 'reset replay')
    restore()
    token = json.loads(original['01-current/capture/control.json'])['requests'][-1]['nonce']
    change('01-current-reset/capture/control.json', lambda d:d.update(nonce=token))
    rehash(); reject('reused-terminal-token', 'reset nonce')
    restore(); change('retention.json', lambda d:d['files'].pop('01-current/capture/boot.log'))
    reject('unbound-original', 'complete manifest')
    restore()
    for name, key, value, reason in [
        ('changed-conditioning', 'thermal_range_millidegrees_c', [36000,46000], 'changed condition'),
        ('manual-menu', 'menu_control', 'operator', 'exclusive automatic resume'),
        ('two-prefix-modes', 'retained_c3', 'unused', 'exclusive automatic resume'),
        ('not-a-resume', 'resume_existing_grub', False, 'exclusive automatic resume'),
    ]:
        other=copy.deepcopy(candidate);other[key]=value;reject(name,reason,other)
    if count >= 3:
        for name, file, key, value, reason in [
            ('modified-third-raw', 'reader-correction.json', 'raw_modified', True, 'corrected reader'),
            ('different-third-reader', 'reader-correction.json', 'reader_sha256', '0'*64, 'corrected reader'),
            ('third-wrong-index', '02-c3/result.json', 'index', 3, 'role identity/status'),
            ('third-unfinished-reset', '02-c3-reset/capture/control.json', 'stage', 'GRUB', 'closed controllers'),
            ('third-reset-wrong-raw', '02-c3-reset/capture/control.json', 'previous_serial_sha256', '0'*64, 'terminal reset binding'),
        ]:
            restore(); change(file, lambda d:d.update({key:value})); rehash(); reject(name, reason)
        restore(); write('correction/original-replay.err', b'not the original refusal')
        rehash(); reject('third-refusal-removed', 'original reader refusal')
        restore()
        other=copy.deepcopy(candidate);other['replayed_completed_c3']=False
        reject('third-without-explicit-correction', 'manifest profile', other)
        restore()
    if count >= 5:
        other=copy.deepcopy(candidate);other['power_recovery']=False
        reject('five-without-power-recovery', 'manifest profile', other)
        change('power-loss/power-loss-result.json', lambda d:d['partial'].update(credit=True))
        rehash(); reject('power-partial-credit', 'preserved power interruption')
        restore(); write('power-loss/05-current/capture/boot.log', original['power-loss/05-current/capture/boot.log'][:-1])
        rehash(); reject('power-partial-truncated', 'power partial capture identity')
        restore(); change('power-loss/operator-grub-recovery.json', lambda d:d.update(operator_confirmed_five_hobbyos_entries=False))
        rehash(); reject('wrong-recovery-menu', 'power recovery confirmation')
        restore(); change('power-loss/power-loss-result.json', lambda d:d.update(completed_roles=d['completed_roles'][:4]))
        rehash(); reject('power-wrong-completed-roles', 'power pause retains these exact roles')
        restore(); change('04-c3/result.json', lambda d:d.update(index=3))
        rehash(); reject('fifth-wrong-position', 'role identity/status')
        restore(); change('04-c3-reset/capture/control.json', lambda d:d.update(previous_serial_sha256='0'*64))
        rehash(); reject('fifth-reset-wrong-raw', 'terminal reset binding')
        restore()
    if count == 6:
        other=copy.deepcopy(candidate);other['replayed_completed_current']=False
        reject('six-without-explicit-correction', 'manifest profile', other)
        for name, file, key, value, reason in [
            ('modified-sixth-raw','pending-reader-correction.json','raw_modified',True,'source-bound corrected reader'),
            ('sixth-wrong-position','05-current/result.json','index',4,'role identity/status'),
            ('sixth-incomplete-reset','05-current-reset/capture/control.json','stage','GRUB','closed controllers'),
            ('sixth-reset-wrong-raw','05-current-reset/capture/control.json','previous_serial_sha256','0'*64,'terminal reset binding'),
        ]:
            restore();change(file,lambda d:d.update({key:value}));rehash();reject(name,reason)
        restore();write('pending-correction/original-replay.err',b'removed original refusal')
        rehash();reject('sixth-refusal-removed','original task-state reader refusal')
        restore();change('pending-reader-correction.json',lambda d:d['reader_sources'].update({'workload_pending_policy.py':'0'*64}))
        rehash();reject('sixth-unbound-reader','source-bound corrected reader')
        restore();change('05-current/replay.json',lambda d:d['pending_wait_policy'].update(task_state_entries=769))
        change('pending-reader-correction.json',lambda d:d.update(replay_sha256=P.sha(scratch/'05-current/replay.json')))
        rehash();reject('sixth-arbitrary-source-bound','task-state source qualification')
        restore()
    P.load(candidate)

    spec=importlib.util.spec_from_file_location('physical_runner',Path(__file__).with_name('run-grub-workloads-physical.py'))
    runner=importlib.util.module_from_spec(spec);spec.loader.exec_module(runner)
    launches=[]
    class CaptureBoundary:
        returncode = 0
        def __init__(self, argv, **kwargs):
            launches.append(argv)
            out=Path(argv[argv.index('--output')+1]);out.mkdir()
            (out/'ready.json').write_text('{}\n')
            (out/'boot.log').write_bytes(b'')
        def poll(self):
            return 0
    integration=output/'no-device-boundary'
    args=argparse.Namespace(plan=plan_path,output=integration)
    with patch.object(runner.physical_workload_pair,'load',return_value=validated), \
         patch.object(runner.subprocess,'Popen',CaptureBoundary):
        try:
            runner.run(args)
        except AssertionError as error:
            assert 'Capture stopped' in str(error) and next_name in str(error),repr(error)
        else:
            raise AssertionError('unexpected completion of no-device boundary')
    assert len(launches)==1
    argv=launches[0]
    assert argv[argv.index('--grub-role')+1]==next_role and '--grub-resume' in argv
    assert argv[argv.index('--source-id')+1]==plan['source_ids'][next_role]
    assert argv[argv.index('--workload-transport-profile')+1]=='uart-115200-v2'
    assert argv[argv.index('--grub-thermal-window')+1]=='grub-50-56'
    assert (integration/'retained-prefix.json').is_file()
    assert json.loads((integration/'retained-prefix.json').read_text())['roles']==count
    for kept in validated[1]:
        name = f'{kept["index"]:02}-{kept["role"]}'
        assert P.sha(integration/name/'capture/boot.log')==P.sha(Path(plan['retained_pair'])/name/'capture/boot.log')
    result=dict(status='PASS_RETAINED_PHYSICAL_PAIR_AND_REFUSALS',positive_original=True,
                positive_copy=True,refused=refused,
                boundary=dict(first_new_role=next_name,launches=1,serial_opened=False,
                              expected_stop='Capture stopped at a synthetic empty process boundary'),
                authority='Original physical bytes freshly replayed; changed copies are explicit negative controls; no new guest or physical execution')
    (output/'receipt.json').write_text(json.dumps(result,indent=2)+'\n')
    print(json.dumps(dict(status=result['status'],refusals=len(refused),first_new_role=next_name)))


if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--plan',type=Path,required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();run(args.plan.resolve(),args.output.resolve())
