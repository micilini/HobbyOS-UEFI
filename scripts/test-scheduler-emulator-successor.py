#!/usr/bin/env python3
"""Actual rejected-input oracle controls; no fresh VM or scheduler PASS."""
import argparse
import copy
import json
from pathlib import Path
import shutil
import tempfile
import memory_evidence as E
import scheduler_emulator_rejection as R


def controls(evidence, scenario='smp2-tcg'):
    declarations = json.loads((evidence/'scheduler-boot-successors.json').read_text())
    seed = next(r for r in declarations['runs'] if r['scenario'] == scenario)
    original = evidence/'scheduler-runs'/scenario
    companion = evidence/seed['companion']
    quantum = scenario == 'quantum1'
    up = scenario == 'up-tcg'
    suppressed = quantum and seed.get('apport_report') == 'REPEAT_SUPPRESSED'
    raw = R.UP_RAW if up or suppressed else R.QUANTUM_RAW if quantum else R.RAW
    positive = R.rejection(original, companion, seed)
    rejected = []
    with tempfile.TemporaryDirectory(prefix='scheduler-emulator-controls-') as temporary:
        root = Path(temporary)
        source = root/'original'
        extra = root/'companion'
        source.mkdir();extra.mkdir()

        def reset():
            for name in raw:
                target = source/name;target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(original/name, target)
            shutil.copyfile(companion/'apport-selected.log', extra/'apport-selected.log')
            if suppressed:
                shutil.copyfile(companion/'emulator.json', extra/'emulator.json')
            elif quantum or up:
                shutil.copyfile(companion/'apport-fields.json', extra/'apport-fields.json')
            return copy.deepcopy(seed)

        def modify(name, operation):
            path = source/name
            value = json.loads(path.read_text());operation(value)
            path.write_text(json.dumps(value))

        cases = [
            ('completed-result', 'SCHEDULER_EMULATOR_FAILURE_CLASS',
             lambda: modify('result.json', lambda v: v.update(status='COLLECTED'))),
            ('missing-cleanup', 'SCHEDULER_EMULATOR_FAILURE_CLASS',
             lambda: modify('result.json', lambda v: v.update(cleanup=False))),
            ('wrong-driver', 'SCHEDULER_EMULATOR_DRIVER',
             lambda: modify('scheduler/driver.json', lambda v: v.update(scenario='smp4-tcg'))),
            ('wrong-boot', 'SCHEDULER_EMULATOR_IDENTITY',
             lambda: modify('boot-receipt.json', lambda v: v.update(boot_id='other'))),
            ('wrong-candidate', 'SCHEDULER_EMULATOR_CANDIDATE_LIFETIME',
             lambda: modify('launch.json', lambda v: v['elf'].update(sha256='other'))),
            ('wrong-process-stat', 'SCHEDULER_EMULATOR_PID',
             lambda: modify('boot-receipt.json', lambda v: v.update(process_stat='0 (other)'))),
            ('wrong-signal', 'SCHEDULER_EMULATOR_NATIVE_TERMINAL',
             lambda: (extra/'apport-selected.log').write_text(
                 (extra/'apport-selected.log').read_text().replace('signal 6,', 'signal 11,'))),
            ('wrong-native-vm', 'SCHEDULER_EMULATOR_NATIVE_TERMINAL',
             lambda: (extra/'apport-selected.log').write_text(
                 (extra/'apport-selected.log').read_text().replace('-uuid ', '-other '))),
            ('missing-stack-guard', 'SCHEDULER_EMULATOR_STACK_GUARD',
             lambda: (source/'qemu-trace.log').write_text('ordinary exit\n')),
            ('guest-panic', 'SCHEDULER_EMULATOR_GUEST_TERMINAL',
             lambda: (source/'qemu-serial.log').write_text(
                 (source/'qemu-serial.log').read_text()+'\n[PANIC] failure\n')),
            ('false-command-completion', 'SCHEDULER_EMULATOR_NO_COMPLETION',
             lambda: (source/'qemu-serial.log').write_text(
                 (source/'qemu-serial.log').read_text()+
                 f'\n[HARNESS][END] seq={37 if up else 6 if quantum else 4} status=0\n')),
            ('missing-debugger-boundary', 'SCHEDULER_EMULATOR_NO_LIVE_DEBUGGER',
             lambda: (source/'failure-gdb.stderr.log').write_text('')),
        ]
        def mutate_frames(index, update):
            path = source/'scheduler/frames.jsonl'
            rows = [json.loads(line) for line in path.read_text().splitlines()]
            rows[index].update(update)
            path.write_text(''.join(json.dumps(row)+'\n' for row in rows))

        if up:
            if seed.get('serial_boundary') == 'BEFORE_FRAME_ACCEPT':
                cases.extend([
                    ('forged-accept', 'SCHEDULER_EMULATOR_NO_COMPLETION',
                     lambda: (source/'qemu-serial.log').write_text(
                         (source/'qemu-serial.log').read_text()+'[HARNESS][BEGIN] seq=37\n')),
                    ('changed-serial-cut', 'SCHEDULER_EMULATOR_NO_COMPLETION',
                     lambda: mutate_frames(-2, {'value':0})),
                ])
            cases.extend([
                ('wrong-smp', 'SCHEDULER_EMULATOR_FAILURE_CLASS',
                 lambda: modify('result.json', lambda v: v.update(profile='q35-tcg-smp2'))),
                ('changed-profile', 'SCHEDULER_EMULATOR_UP_INPUT',
                 lambda: modify('candidate.json', lambda v: v['profile'].pop())),
                ('changed-firmware', 'SCHEDULER_EMULATOR_UP_INPUT',
                 lambda: modify('launch.json', lambda v: v['firmware'][0].update(sha256='0'*64))),
                ('changed-native-command', 'SCHEDULER_EMULATOR_UP_INPUT',
                 lambda: modify('launch.json', lambda v: v['argv'].append('other'))),
                ('shorter-command-budget', 'SCHEDULER_EMULATOR_UNFINISHED_COMMAND',
                 lambda: mutate_frames(-2, {'args':['accounttest lapic-liveness 500',
                    '[ACCOUNT][LAPIC_LIVENESS] PASS','120','stress','0','1','0']})),
                ('invented-handler-status', 'SCHEDULER_EMULATOR_UNFINISHED_COMMAND',
                 lambda: mutate_frames(-1, {'args':['0', '']})),
                ('unfinished-prior-frame', 'SCHEDULER_EMULATOR_NO_COMPLETION',
                 lambda: (source/'qemu-serial.log').write_text((source/'qemu-serial.log').read_text().replace(
                    '[HARNESS][END] seq=36 status=0','[HARNESS][END] seq=36 status=1'))),
                ('changed-command-crc', 'SCHEDULER_EMULATOR_NO_COMPLETION',
                 lambda: mutate_frames(-4, {'args':['accounttest clock']})),
            ])
        if quantum:
            def alter_quantum(candidate):
                candidate['profile'][-1] = 'KERNEL_EXTRA_CFLAGS=-DHOBBYOS_SCHED_TEST_QUANTUM=7'

            cases.extend([
                ('altered-quantum', 'SCHEDULER_EMULATOR_QUANTUM_INPUT',
                 lambda: modify('candidate.json', alter_quantum)),
                ('changed-firmware', 'SCHEDULER_EMULATOR_QUANTUM_INPUT',
                 lambda: modify('launch.json',lambda v:v['firmware'][0].update(sha256='0'*64))),
                ('shorter-command-budget', 'SCHEDULER_EMULATOR_UNFINISHED_COMMAND',
                 lambda: mutate_frames(-2, {'args':['schedtest async-wait 1 1200000',
                    '[SCHED][ASYNC_WAIT] PASS run=1 kind=YIELD','800','stress','0','0','1']})),
                ('guest-status-instead-of-transport', 'SCHEDULER_EMULATOR_UNFINISHED_COMMAND',
                 lambda: mutate_frames(-1, {'args':['1','GUEST_COMMAND_CONTRACT_FAILURE']})),
                ('unfinished-prior-frame', 'SCHEDULER_EMULATOR_NO_COMPLETION',
                 lambda: (source/'qemu-serial.log').write_text((source/'qemu-serial.log').read_text().replace(
                    '[HARNESS][END] seq=5 status=0','[HARNESS][END] seq=5 status=1'))),
            ])
        if suppressed:
            def change_report(before, after):
                log = extra/'apport-selected.log'
                log.write_text(log.read_text().replace(before, after, 1))

            cases.extend([
                ('inconsistent-reporter', 'SCHEDULER_EMULATOR_SUPPRESSED_REPORT',
                 lambda: change_report('(pid ', '(pid 9')),
                ('different-machine', 'SCHEDULER_EMULATOR_SUPPRESSED_REPORT',
                 lambda: change_report('-machine q35', '-machine pc')),
                ('missing-suppression', 'SCHEDULER_EMULATOR_NATIVE_TERMINAL',
                 lambda: change_report('already crashed', 'did not crash')),
                ('altered-binary', 'SCHEDULER_EMULATOR_NATIVE_INPUT',
                 lambda: (extra/'emulator.json').write_text('{}')),
                ('unrelated-version', 'SCHEDULER_EMULATOR_SUPPRESSED_REPORT',
                 lambda: modify('launch.json', lambda v: v.update(qemu_version='unrelated'))),
                ('reset-instead-of-refusal', 'SCHEDULER_EMULATOR_NO_LIVE_DEBUGGER',
                 lambda: (source/'failure-gdb.stderr.log').write_text(
                     'Target disconnected: error while reading: Connection reset by peer.')),
            ])
        for name, expected, operation in cases:
            row = reset();operation()
            # Rebind deliberately altered bytes: semantic rejection, not merely a hash mismatch.
            row['raw_sha256'] = {n:E.sha(source/n) for n in raw}
            row['apport_sha256'] = E.sha(extra/'apport-selected.log')
            try:R.rejection(source,extra,row)
            except ValueError as error:E.require(str(error)==expected,'EMULATOR_CONTROL_CAUSE: '+name)
            else:raise ValueError('EMULATOR_CONTROL_ACCEPTED: '+name)
            rejected.append(dict(name=name,reason=expected))
        for name, change, expected in (
            ('unbounded-successors', lambda r:r.update(maximum_successors=2),'SCHEDULER_EMULATOR_DECLARATION'),
            ('changed-raw-hash', lambda r:r['raw_sha256'].update({'result.json':'0'*64}),
             'SCHEDULER_EMULATOR_RAW_CHANGED: result.json')):
            row=reset();change(row)
            try:R.rejection(source,extra,row)
            except ValueError as error:E.require(str(error)==expected,'EMULATOR_CONTROL_CAUSE: '+name)
            else:raise ValueError('EMULATOR_CONTROL_ACCEPTED: '+name)
            rejected.append(dict(name=name,reason=expected))
        current=root/'successor';current.mkdir()
        old=json.loads((original/'result.json').read_text())
        next_result=dict(old,status='COLLECTED',vm_id='new-vm',boot_id='new-boot',launch_id='new-launch',
                         started_ns=old['finished_ns']+1)
        (current/'result.json').write_text(json.dumps(next_result))
        if quantum or up:
            launch = json.loads((original/'launch.json').read_text())
            launch['argv'] = [arg.replace(old['vm_id'], next_result['vm_id']) for arg in launch['argv']]
            (current/'launch.json').write_text(json.dumps(launch))
        R.successor(original,current)
        for field,value in [('status','FAIL'),('cleanup',False),('candidate_id','other'),
                            ('candidate_elf','other'),('candidate_image','other'),
                            ('vm_id',old['vm_id']),('boot_id',old['boot_id']),
                            ('launch_id',old['launch_id']),('started_ns',old['started_ns'])]:
            changed=dict(next_result);changed[field]=value
            (current/'result.json').write_text(json.dumps(changed))
            try:R.successor(original,current)
            except ValueError as error:E.require(str(error)=='SCHEDULER_EMULATOR_SUCCESSOR_BINDING',
                                                 'EMULATOR_SUCCESSOR_CONTROL_CAUSE')
            else:raise ValueError('EMULATOR_SUCCESSOR_CONTROL_ACCEPTED: '+field)
            rejected.append(dict(name='successor-'+field,reason='SCHEDULER_EMULATOR_SUCCESSOR_BINDING'))
        if quantum or up:
            (current/'result.json').write_text(json.dumps(next_result))
            launch['argv'][launch['argv'].index('-m')+1]='4G'
            (current/'launch.json').write_text(json.dumps(launch))
            try:R.successor(original,current)
            except ValueError as error:E.require(str(error)=='SCHEDULER_EMULATOR_SUCCESSOR_LAUNCH',
                                                 'EMULATOR_SUCCESSOR_CONTROL_CAUSE')
            else:raise ValueError('EMULATOR_CONTROL_ACCEPTED: changed-command-line')
            rejected.append(dict(name='changed-command-line',reason='SCHEDULER_EMULATOR_SUCCESSOR_LAUNCH'))
    return dict(status='PASS',positive_rejection=positive,positive_binding_controls=1,
                negative_controls=rejected,new_guest_boots=0,valid_scheduler_boot_credit=0,
                sources={p:E.sha(E.ROOT/p) for p in ('scripts/scheduler_emulator_rejection.py',
                         'scripts/test-scheduler-emulator-successor.py','scripts/per-cpu-scheduler.py')})


if __name__ == '__main__':
    parser=argparse.ArgumentParser();parser.add_argument('--evidence',type=Path,required=True)
    parser.add_argument('--scenario',choices=('smp2-tcg','quantum1','up-tcg'),default='smp2-tcg')
    args=parser.parse_args();print(json.dumps(controls(args.evidence,args.scenario),sort_keys=True))
