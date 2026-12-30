#!/usr/bin/env python3
"""Run the frozen physical pairs through one identified serial endpoint.

Each capture closes and replays before a separate terminal reset. Local input
is requested after the first current workload set and in final production.
The program never writes media, changes firmware or powers on the machine.
"""
import argparse
import hashlib
import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import time
from serial_grub_control import THERMAL_WINDOWS
from serial_workload_control import PHYSICAL_UART_TRANSPORT, TRANSPORT_SECONDS, envelope
import physical_workload_pair
from physical_production_input import wait_cpu_query

TOOLS = Path(__file__).resolve().parent
REFS = {'c3': '0797bbbf', 'prebalance': 'c9ad7dbb', 'postbalance': '3e7f87cf'}
ORDER = ['c3', 'current'] * 3 + ['prebalance', 'postbalance'] * 3 + ['production']


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def save(path, value):
    with path.open('x') as stream:
        json.dump(value, stream, indent=2)
        stream.write('\n')
        stream.flush()
        os.fsync(stream.fileno())


def retained_c3(plan, source_id, menu_identity):
    """Reuse only a closed, replayed first C3 and its observed R1 return.

    A later failed role and the operator's recovery boot remain separate.
    No prefix is inferred from the existence of files or a printed PASS.
    """
    directory = Path(plan['retained_c3']).resolve()
    manifest = json.loads((directory / 'retention.json').read_text())
    assert manifest['status'] == 'PASS_RETAINED_C3_FRESH_IDENTICAL_REPLAY'
    assert manifest['operator_grub_recovery'] is True and manifest['intervening_failure_preserved'] is True
    assert manifest['menu_identity'] == menu_identity
    assert set(manifest['files']) == {str(p.relative_to(directory)) for p in directory.rglob('*')
                                      if p.is_file() and p != directory / 'retention.json'}
    for name, digest in manifest['files'].items():
        path = directory / name
        assert not Path(name).is_absolute() and '..' not in Path(name).parts
        assert sha(path) == digest
    load = lambda name: json.loads((directory / name).read_text())
    result = load('00-c3/result.json')
    replay = load('00-c3/replay.json')
    control = load('00-c3/capture/control.json')
    end = load('00-c3/capture/exit.json')
    reset = load('00-c3-reset/capture/control.json')
    reset_end = load('00-c3-reset/capture/exit.json')
    assert result['status'] == 'PASS_PHYSICAL_ROLE_AND_REPLAY' and result['index'] == 0 and result['role'] == 'c3'
    assert result['source_id'] == replay['source_id'] == control['source_id'] == source_id
    assert replay['status'] == 'PASS_ADAPTED_REFERENCE_THREE_WORKLOADS_AND_REPLAY'
    assert replay['environment'] == control['environment'] == 'physical' and control['cpus'] == 24
    assert result['serial_sha256'] == replay['serial_sha256'] == sha(directory / '00-c3/capture/boot.log')
    assert replay['serial_bytes'] == end['bytes'] == (directory / '00-c3/capture/boot.log').stat().st_size
    assert len(replay['workloads']) == 3 and all(w['functional_status'] == w['coverage_status'] == 'PASS' for w in replay['workloads'])
    assert control['stage'] == reset['stage'] == 'DONE'
    assert envelope((directory / '00-c3/capture/boot.log').read_bytes(), source_id, 24,
                    control['requests']) == control['result'] == replay['transport']
    for row in (end, reset_end):
        assert row['rc'] == 0 and row['failure'] is None and not row['cleanup_failures']
    grub = control['grub']
    assert grub['confirmed'] and grub['role'] == 'c3' and grub['identity'] == menu_identity[:16]
    assert grub['thermal_range_millidegrees_c'] == plan['thermal_range_millidegrees_c']
    assert grub.get('thermal_window', 'baseline-36-46') == plan.get('grub_thermal_window', 'baseline-36-46')
    low, high = plan['thermal_range_millidegrees_c']
    assert len(grub['thermal_samples']) >= 3 and all(low <= s['millidegrees_c'] <= high for s in grub['thermal_samples'][-3:])
    assert reset['profile'] == 'R1_TERMINAL_RESET_TO_GRUB' and reset['menu_id'] == menu_identity[:16]
    assert reset['source_id'] == source_id
    assert reset['previous_serial_sha256'] == replay['serial_sha256']
    assert reset['previous_replay_sha256'] == sha(directory / '00-c3/replay.json')
    assert manifest['fresh_replay_sha256'] == sha(directory / 'fresh-replay.json') == sha(directory / '00-c3/replay.json')
    return directory, result, reset


def run(args):
    plan = json.loads(args.plan.read_text())
    bundle, out = Path(plan['bundle']).resolve(), args.output.resolve()
    tty, by_path = plan['tty'], plan['by_path']
    manual = plan.get('menu_control') == 'operator'
    thermal_window = plan.get('grub_thermal_window', 'baseline-36-46')
    resume_existing = plan.get('resume_existing_grub', False)
    transport_profile = plan.get('workload_transport_profile', 'legacy')
    measurement_profile = plan.get('measurement_profile', 'legacy')
    pending_policy = plan.get('pending_wait_policy')
    assert pending_policy in (None, 'task-state-pending-v1')
    assert pending_policy is None or measurement_profile == 'lock-window-v1'
    assert not (plan.get('retained_c3') and plan.get('retained_pair'))
    assert measurement_profile in ('legacy', 'lock-window-v1')
    assert transport_profile in ('legacy', 'uart-115200-v2')
    assert type(resume_existing) is bool
    assert thermal_window in THERMAL_WINDOWS
    thermal_low, thermal_high = THERMAL_WINDOWS[thermal_window]
    assert plan['order'] == ORDER and plan['cpus'] == 24
    assert plan['firmware'] == '2204' and plan['cpu_model'] == 'Intel Core i9-12900K'
    if manual:
        assert not resume_existing and thermal_window == 'baseline-36-46' and not plan.get('retained_c3') and not plan.get('retained_pair')
        assert plan['thermal_range_millidegrees_c'] is None
        assert plan['timing_comparison_authority'] == 'UNQUALIFIED_NO_PREBOOT_THERMAL_OBSERVATIONS'
    else:
        assert plan['thermal_range_millidegrees_c'] == [thermal_low, thermal_high]
    assert plan['keyboard_role_index'] == 1 and plan['progress'] == '12/13'
    assert os.path.samefile(tty, by_path) and os.stat(tty).st_rdev == plan['rdev']
    menu = json.loads((bundle / 'menu/receipt.json').read_text())
    assert menu['identity'] == plan['menu_identity']
    media = json.loads(Path(plan['media_readback']).read_text())
    assert media['status'] == 'PASS_GRUB_FIVE_ROLE_MEDIA' and media['unmounted']
    assert media['menu_identity'] == menu['identity']
    for name, row in menu['files'].items():
        assert media['files'][name] == row
    roles = {}
    for name in set(ORDER):
        folder = bundle / 'references' / REFS[name] if name in REFS else bundle / name
        receipt = json.loads((folder / 'receipt.json').read_text())
        if name != 'production':
            assert ('SERIAL_WORKLOAD_MEASURE=1' in receipt['flags']) == (measurement_profile == 'lock-window-v1')
        assert receipt['source_id'] == menu['roles'][name]['source_id']
        for artifact in ('kernel.elf', 'BOOTX64.EFI', 'hobbyos.img'):
            assert sha(folder / 'source' / artifact) == receipt['artifacts'][artifact]['sha256']
        roles[name] = (folder / 'source', receipt)
    out.mkdir(parents=True, exist_ok=False)
    save(out / 'plan.json', plan)
    child, handle = None, None
    results, resets, cleanup = [], [], []
    first_index = 0
    if plan.get('retained_c3'):
        assert resume_existing and not manual
        prefix, result, reset = retained_c3(plan, roles['c3'][1]['source_id'], menu['identity'])
        for name in ('00-c3', '00-c3-reset'):
            shutil.copytree(prefix / name, out / name)
        save(out / 'retained-prefix.json', dict(directory=str(prefix), roles=1,
             retention_sha256=sha(prefix / 'retention.json'), operator_recovery_boot=True,
             intervening_failed_current_preserved=True))
        results.append(result)
        resets.append(reset)
        first_index = 1
    elif plan.get('retained_pair'):
        prefix, kept_results, kept_resets, proofs = physical_workload_pair.load(plan)
        shutil.copytree(prefix, out / 'retained-pair')
        for kept in kept_results:
            name = f'{kept["index"]:02}-{kept["role"]}'
            for part in (name, name + '-reset'):
                shutil.copytree(prefix / part, out / part)
        save(out / 'retained-prefix.json', dict(directory=str(prefix), snapshot='retained-pair', roles=len(kept_results),
             retention_sha256=sha(prefix / 'retention.json'), operator_recovery_boot=True,
             intervening_owner_pause_preserved=True, fresh_replays=proofs,
             **({'reader_refusal_preserved': True} if len(kept_results) >= 3 else {}),
             **({'power_loss_preserved': True, 'power_recovery_boots': 1} if len(kept_results) >= 5 else {}),
             **({'task_state_reader_correction_preserved': True} if len(kept_results) == 6 else {})))
        results.extend(kept_results)
        resets.extend(kept_resets)
        first_index = len(kept_results)
    failure = None

    def capture(folder, name, extra):
        nonlocal child, handle
        assert child is None
        assert os.path.samefile(tty, by_path) and os.stat(tty).st_rdev == plan['rdev']
        argv = [sys.executable, '-B', str(TOOLS / 'capture-serial-proof.py'),
                '--tty', tty, '--by-path', by_path, '--rdev', str(plan['rdev']),
                '--output', str(folder / 'capture'), '--unit', plan['unit'],
                '--workload-environment', 'physical']
        if not (manual and name == 'production'):
            argv += ['--source-id', roles[name][1]['source_id']]
        if not manual or '--restart-from' in extra:
            argv += ['--grub-menu-id', menu['identity'][:16]]
        argv += extra
        save(folder / 'collector-invocation.json', dict(argv=argv))
        handle = (folder / 'collector.log').open('xb')
        child = subprocess.Popen(argv, stdout=handle, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 20
        while not (folder / 'capture/ready.json').exists():
            assert child.poll() is None and time.monotonic() < deadline, 'Capture readiness'
            time.sleep(.05)
        print('PHYSICAL_CAPTURE_READY', folder.name, name, flush=True)

    def wait_for(folder, marker, timeout=None, offset=0, boot_timeout=None):
        started = time.monotonic()
        notice = time.monotonic()
        first_boot_bytes = None
        path = folder / 'capture/boot.log'
        while True:
            data = path.read_bytes()
            if boot_timeout is not None and data.strip(b'\0'):
                if first_boot_bytes is None:
                    first_boot_bytes = time.monotonic()
                assert time.monotonic() - first_boot_bytes < boot_timeout, ('Boot deadline', folder.name)
            if marker in data[offset:]:
                return data
            assert child.poll() is None, ('Capture stopped', folder.name, child.returncode)
            assert timeout is None or time.monotonic() - started < timeout, ('Deadline', folder.name)
            if time.monotonic() - notice >= 30:
                print('PHYSICAL_WAIT', folder.name, marker.decode('ascii'), len(data), flush=True)
                notice = time.monotonic()
            time.sleep(.2)

    def close_capture(folder, automatic=False):
        nonlocal child, handle
        if not automatic:
            ready = json.loads((folder / 'capture/ready.json').read_text())
            (folder / 'capture/request-stop').write_text(str(ready['picocom']) + '\n')
        assert child.wait(timeout=260 if automatic else 20) == 0, 'Capture exit'
        end = json.loads((folder / 'capture/exit.json').read_text())
        assert end['failure'] is None and not end['cleanup_failures']
        child = None
        handle.close()
        handle = None

    try:
        for index, name in enumerate(ORDER[first_index:], first_index):
            folder = out / f'{index:02}-{name}'
            folder.mkdir()
            source, receipt = roles[name]
            extra = [] if manual else ['--grub-role', name, '--grub-thermal-i9']
            if not manual and thermal_window != 'baseline-36-46':
                extra += ['--grub-thermal-window', thermal_window]
            if (index or resume_existing) and not manual:
                extra.append('--grub-resume')
            if name == 'production':
                if not manual:
                    extra += ['--hold-after-grub']
            else:
                extra += ['--workload-cpus', '24', '--hold-after-workloads']
                if transport_profile != 'legacy':
                    extra += ['--workload-transport-profile', transport_profile]
            capture(folder, name, extra)
            if manual:
                save(folder / 'human-menu-request.json', dict(index=index, role=name,
                    source_id=receipt['source_id'], menu_identity=menu['identity'],
                    monotonic_ns=time.monotonic_ns(), capture_ready=True,
                    thermal_observations='UNAVAILABLE'))
                print('HUMAN_MENU_SELECTION_REQUIRED', folder.name, name, flush=True)
            ready = b'[BOOT][TEST_READY] PASS autorun=0 selftests=0' if name == 'production' else b'[WORKLOAD_RX] LOCAL_READY'
            # The collector owns the original physical boot and per-stream
            # deadlines (720/300/450 s). Do not apply the shorter virtual
            # campaign's outer timeout to a real 115200-baud capture.
            data = wait_for(folder, ready, boot_timeout=240 if manual and name == 'production' else None)
            if manual and name == 'production':
                assert (f'[BOOT][IMAGE] schema=2 profile=production source={receipt["source_id"]} rx=0').encode() in data
                assert b'[BOOT][RUNTIME_READY] PASS cpus=24/24' in data
            if name != 'production':
                data = wait_for(folder, b'@R1 B ', 15)
            commands = [('mem', b'[MEM][SUMMARY] PASS')] if index == 1 else []
            if name == 'production':
                commands = [('mem', b'[MEM][SUMMARY] PASS'), ('cpu', b'[CPU_TOPOLOGY][SUMMARY]')]
            for command, marker in commands:
                offset = len(data)
                save(folder / ('human-' + command + '-request.json'), dict(command=command, after_bytes=offset, monotonic_ns=time.monotonic_ns()))
                print('HUMAN_INPUT_REQUIRED', folder.name, command, flush=True)
                data = wait_for(folder, marker, offset=offset)
                if name == 'production' and command == 'cpu':
                    data = wait_cpu_query((folder/'capture/boot.log').read_bytes,
                                          lambda: child.poll() is None, offset)
            time.sleep(.5)
            close_capture(folder)
            if not (manual and name == 'production'):
                control = json.loads((folder / 'capture/control.json').read_text())
                assert control['stage'] == 'DONE'
                if name != 'production':
                    assert control.get('transport_profile', 'legacy') == transport_profile
                    expected = PHYSICAL_UART_TRANSPORT if transport_profile == 'uart-115200-v2' else TRANSPORT_SECONDS['physical']
                    assert control['transport_seconds'] == list(expected)
                if not manual:
                    assert control['grub']['confirmed']
                    assert control['grub']['thermal_range_millidegrees_c'] == [thermal_low, thermal_high]
                    assert control['grub'].get('thermal_window', 'baseline-36-46') == thermal_window
                    assert len(control['grub']['thermal_samples']) >= 3
                    assert all(thermal_low <= r['millidegrees_c'] <= thermal_high for r in control['grub']['thermal_samples'][-3:])
            if name == 'production':
                argv = [sys.executable, '-B', str(source / 'scripts/verify-bare-metal.py'), 'log', 'production',
                        str(folder / 'capture/boot.log'), '--cpus', '24', '--iterations', '2000',
                        '--environment', 'physical', '--schema-version', '2', '--source-id', receipt['source_id']]
            else:
                reader = 'verify-serial-workload-reference.py' if name in REFS else 'verify-serial-workloads.py'
                pending = pending_policy is not None and name in ('current', 'prebalance', 'postbalance')
                if pending:
                    reader = 'verify-workload-pending.py'
                argv = [sys.executable, '-B', str(TOOLS / reader), str(folder / 'capture/boot.log'),
                        '--control-receipt', str(folder / 'capture/control.json'), '--source-id', receipt['source_id'], '--cpus', '24', '--physical']
                if name in REFS:
                    argv += ['--source', str(source), '--reference', receipt['reference'],
                             '--reference-source', str(bundle / 'originals' / REFS[name] / 'source')]
                else:
                    argv += ['--event-capacity', '65536']
                    if pending:
                        argv += ['--source', str(source)]
                if pending:
                    argv += ['--pending-wait-policy', pending_policy,
                             '--reader', 'reference' if name in REFS else 'current']
                if measurement_profile != 'legacy':
                    argv += ['--measurement-profile', measurement_profile]
            with (folder / 'replay.json').open('xb') as stdout, (folder / 'replay.err').open('xb') as stderr:
                process = subprocess.run(argv, cwd=source if name == 'production' else TOOLS.parent, stdout=stdout, stderr=stderr, timeout=90)
            save(folder / 'replay-invocation.json', dict(argv=argv, exit=process.returncode))
            assert process.returncode == 0, ('Physical replay', folder.name)
            replay = json.loads((folder / 'replay.json').read_text())
            assert replay['serial_sha256'] == sha(folder / 'capture/boot.log') and replay['environment'] == 'physical'
            if name != 'production':
                assert len(replay['workloads']) == 3 and all(r['functional_status'] == r['coverage_status'] == 'PASS' for r in replay['workloads'])
                if measurement_profile != 'legacy':
                    assert replay['measurement_profile'] == measurement_profile
                    assert all('window' in r and 'wire_decoding' in r for r in replay['workloads'])
            result = dict(status='PASS_PHYSICAL_ROLE_AND_REPLAY', index=index, role=name, source_id=receipt['source_id'],
                          serial_sha256=replay['serial_sha256'], local_keyboard_commands=[c for c, _ in commands])
            if manual:
                result.update(menu_control='operator', thermal_observations='UNAVAILABLE',
                              timing_comparison_authority=plan['timing_comparison_authority'])
            save(folder / 'result.json', result)
            results.append(result)
            print('PHYSICAL_ROLE_PASS', index, name, flush=True)
            if name != 'production':
                reset = out / f'{index:02}-{name}-reset'
                reset.mkdir()
                extra = ['--restart-from', str(folder / 'capture'), '--restart-replay', str(folder / 'replay.json')]
                if manual:
                    extra.append('--restart-manual-menu')
                capture(reset, name, extra)
                close_capture(reset, automatic=True)
                control = json.loads((reset / 'capture/control.json').read_text())
                assert control['stage'] == 'DONE' and control['previous_serial_sha256'] == result['serial_sha256']
                resets.append(control)
                if manual:
                    assert control['profile'] == 'R1_TERMINAL_RESET_ACK_OPERATOR_MENU'
                    assert not control['menu_return_observed'] and control['next_boot_requires_operator']
                print('PHYSICAL_RESET_ACK_OPERATOR_MENU_PENDING' if manual else 'PHYSICAL_RESET_RETURNED_TO_GRUB', index, name, flush=True)
        assert len(results) == 13 and len(resets) == 12
    except BaseException as error:
        failure = repr(error)
    finally:
        if child and child.poll() is None:
            child.terminate()
            try:
                child.wait(timeout=20)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
                cleanup.append('Capture SIGKILL')
        if handle:
            handle.close()
        save(out / 'execution-exit.json', dict(failure=failure, cleanup=cleanup, monotonic_ns=time.monotonic_ns()))
    assert not failure and not cleanup, (failure, cleanup)
    result = dict(status='PASS_PHYSICAL_PAIRED_CAPTURES_AND_PRODUCTION_REPLAY', roles=results,
         resets=len(resets), numerical_comparison_pending=True, maintainer_acceptance_pending=True, progress='12/13')
    if first_index == 1:
        result.update(retained_roles=first_index, operator_recovery_boots=1, intervening_failure_preserved=True)
    elif first_index in (2, 3, 5, 6):
        result.update(retained_roles=first_index, operator_recovery_boots=2 if first_index >= 5 else 1,
                      intervening_owner_pause_preserved=True)
        if first_index >= 3:
            result.update(reader_refusal_preserved=True, corrected_original_capture_retained=True)
        if first_index >= 5:
            result.update(power_loss_preserved=True, power_recovery_boots=1)
        if first_index == 6:
            result.update(task_state_reader_correction_preserved=True)
    if manual:
        result.update(status='PASS_PHYSICAL_FUNCTIONAL_CAPTURES_AND_PRODUCTION_REPLAY_OPERATOR_MENU',
                      timing_comparison_authority=plan['timing_comparison_authority'],
                      thermal_observations='UNAVAILABLE', reset_menu_serial_observations=0)
    save(out / 'result.json', result)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--plan', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args())
