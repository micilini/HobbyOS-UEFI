"""Validate a closed first physical pair before continuing after an owner pause.

This module performs file-only replays. It never opens a serial device, sends a
request or credits the interrupted third capture. Legacy one-role reuse keeps
its separate implementation and receipt shape.
"""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
from unittest.mock import patch

from serial_restart_control import Live as Restart
from serial_workload_control import envelope, PHYSICAL_UART_TRANSPORT

TOOLS = Path(__file__).resolve().parent


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def read(path):
    return json.loads(path.read_text())


def require(condition, reason):
    if not condition:
        raise ValueError('RETAINED_PAIR: ' + reason)


def replay_reset(folder, reset, source_id, menu):
    expected = read(reset/'control.json')
    previous = read(folder/'capture/control.json')
    nonce = expected['nonce']
    require(re.fullmatch('[0-9a-f]{32}', nonce) is not None and
            nonce != previous['requests'][-1]['nonce'], 'reset nonce')
    with patch('serial_restart_control.secrets.token_hex', return_value=nonce):
        live = Restart(folder/'capture', folder/'replay.json', source_id, menu[:16])
    request = (reset/'tx.bin').read_bytes()
    require(request == live.tx == bytes.fromhex(expected['tx_hex']), 'reset request')
    live.sent = len(request)
    live.start_ns, live.end_ns = expected['tx_start_ns'], expected['tx_end_ns']
    live.feed((reset/'boot.log').read_bytes())
    live.check()
    require(live.receipt() == {k: v for k, v in expected.items() if k != 'mono_ns'}, 'reset replay')
    require(expected['mono_ns'] >= live.end_ns >= live.start_ns > 0, 'reset host timestamps')


def load(plan):
    require(plan.get('resume_existing_grub') is True and not plan.get('retained_c3') and
            plan.get('menu_control') != 'operator', 'exclusive automatic resume')
    root = Path(plan['retained_pair']).resolve()
    manifest = read(root/'retention.json')
    count = manifest['roles']
    require((count == 2 and manifest['status'] == 'FROZEN_FIRST_PHYSICAL_PAIR_WITH_OWNER_PAUSE') or
            (count == 3 and manifest['status'] == 'FROZEN_PAIR_AND_REPLAY_CORRECTED_C3' and
             plan.get('replayed_completed_c3') is True) or
            (count == 5 and manifest['status'] == 'FROZEN_FIVE_ROLES_AFTER_REPORTED_POWER_LOSS' and
             plan.get('replayed_completed_c3') is True and plan.get('power_recovery') is True) or
            (count == 6 and manifest['status'] == 'FROZEN_SIX_ROLES_AFTER_SOURCE_BOUND_READER_CORRECTION' and
             plan.get('replayed_completed_c3') is True and plan.get('power_recovery') is True and
             plan.get('replayed_completed_current') is True and
             plan.get('pending_wait_policy') == 'task-state-pending-v1'),
            'manifest profile')
    require(manifest['menu_identity'] == plan['menu_identity'], 'menu identity')
    files = {str(p.relative_to(root)) for p in root.rglob('*') if p.is_file() and p != root/'retention.json'}
    require(set(manifest['files']) == files, 'complete manifest')
    for name, digest in manifest['files'].items():
        p = root/name
        require(not Path(name).is_absolute() and '..' not in Path(name).parts and
                not p.is_symlink() and p.resolve().is_relative_to(root) and sha(p) == digest,
                'input identity ' + name)
    original = read(root/'source-plan.json')
    for key in ('order', 'cpus', 'firmware', 'cpu_model', 'source_ids', 'menu_identity',
                'thermal_range_millidegrees_c', 'grub_thermal_window',
                'workload_transport_profile', 'measurement_profile', 'keyboard_role_index',
                'workloads', 'populations', 'wake_batches', 'event_capacity'):
        require(original[key] == plan[key], 'changed condition ' + key)
    require(plan['measurement_profile'] == 'lock-window-v1' and
            plan['workload_transport_profile'] == 'uart-115200-v2', 'measurement/transport profile')
    recovery = read(root/'operator-grub-recovery.json')
    require(recovery['operator_confirmed_grub'] is True and recovery['media_change_reported'] is False,
            'operator recovery confirmation')
    pause = read(root/'interruption/owner-pause-result.json')
    require(pause['status'] == 'PAUSED_BY_MAINTAINER_NOT_A_KERNEL_FAILURE' and
            pause['partial']['credit'] is False and pause['partial']['role'] == '02-c3' and
            pause['unit']['MainPID'] == '0' and pause['serial_released'] is True,
            'preserved owner pause')
    partial = root/'interruption/02-c3/capture'
    require(sha(partial/'boot.log') == pause['partial']['sha256'] and
            (partial/'boot.log').stat().st_size == pause['partial']['bytes'], 'partial capture identity')
    require(read(partial/'control.json')['stage'] != 'DONE' and
            read(partial/'exit.json') == pause['partial']['exit'], 'partial capture not credited')
    if count >= 3:
        correction = read(root/'reader-correction.json')
        original_exit = read(root/'correction/original-execution-exit.json')
        require(original_exit['failure'] == "AssertionError(('Physical replay', '02-c3'))" and
                original_exit['cleanup'] == [] and
                read(root/'correction/original-replay-invocation.json')['exit'] != 0 and
                (root/'correction/original-replay.json').read_bytes() == b'' and
                b'UnicodeDecodeError' in (root/'correction/original-replay.err').read_bytes(),
                'original reader refusal preserved')
        require(correction['status'] == 'PASS_ORIGINAL_RAW_WITH_BOUNDED_PRELUDE' and
                correction['raw_modified'] is False and correction['physical_runtime_repeated'] is False and
                correction['raw_sha256'] == sha(root/'02-c3/capture/boot.log') and
                correction['replay_sha256'] == sha(root/'02-c3/replay.json') and
                correction['reader_sha256'] == sha(TOOLS/'verify-serial-workload-reference.py'),
                'corrected reader and original capture binding')
    if count >= 5:
        power = read(root/'power-loss/power-loss-result.json')
        recovery = read(root/'power-loss/operator-grub-recovery.json')
        interrupted = root/'power-loss/05-current/capture'
        require(power['status'] == 'POWER_LOSS_REPORTED_INCOMPLETE_CAPTURE_PRESERVED' and
                power['reported_cause'] == 'power loss' and power['kernel_failure_proved'] is False and
                power['operator_confirmed_grub'] is True and power['operator_confirmed_five_hobbyos_entries'] is True and
                power['unit']['MainPID'] == '0' and power['serial_released'] is True and
                power['partial']['role'] == '05-current' and power['partial']['credit'] is False,
                'preserved power interruption')
        require(recovery['operator_confirmed_grub'] is True and
                recovery['operator_confirmed_five_hobbyos_entries'] is True and
                recovery['media_change_reported'] is False, 'power recovery confirmation')
        require(sha(interrupted/'boot.log') == power['partial']['sha256'] and
                (interrupted/'boot.log').stat().st_size == power['partial']['bytes'] and
                read(interrupted/'exit.json') == power['partial']['exit'] and
                read(interrupted/'control.json')['stage'] != 'DONE', 'power partial capture identity')
        before_power = read(root/'power-loss/source-plan.json')
        for key in ('source_ids', 'menu_identity', 'measurement_profile', 'workload_transport_profile',
                    'order', 'cpus', 'firmware', 'cpu_model', 'thermal_range_millidegrees_c'):
            require(before_power[key] == plan[key], 'power recovery changed condition ' + key)
    bundle = Path(plan['bundle']).resolve()
    if count == 6:
        from workload_pending_policy import qualify
        correction = read(root/'pending-reader-correction.json')
        original_exit = read(root/'pending-correction/original-execution-exit.json')
        require(original_exit['failure'] == "AssertionError(('Physical replay', '05-current'))" and
                not original_exit['cleanup'] and
                read(root/'pending-correction/original-replay-invocation.json')['exit'] != 0 and
                (root/'pending-correction/original-replay.json').read_bytes() == b'' and
                b'ValueError: pending acquisitions exceed available instances' in
                (root/'pending-correction/original-replay.err').read_bytes(),
                'original task-state reader refusal preserved')
        require(correction['status'] == 'PASS_ORIGINAL_RAW_SOURCE_BOUND_PENDING_WINDOW' and
                correction['raw_modified'] is False and correction['physical_runtime_repeated'] is False and
                correction['raw_sha256'] == sha(root/'05-current/capture/boot.log') and
                correction['replay_sha256'] == sha(root/'05-current/replay.json') and
                set(correction['reader_sources']) == {'verify-workload-pending.py', 'workload_pending_policy.py',
                    'workload_measurement.py', 'bare_metal_v2.py', 'verify-serial-workloads.py'} and
                all(sha(TOOLS/name) == digest for name,digest in correction['reader_sources'].items()),
                'source-bound corrected reader and capture binding')
        require(read(root/'05-current/replay.json')['pending_wait_policy'] ==
                qualify(bundle/'current/source', plan['source_ids']['current']),
                'task-state source qualification')
        require(read(root/'pending-correction/actual-c-receipt.json')['status'] ==
                'PASS_ACTUAL_C_TASK_STATE_PUBLICATION' and
                read(root/'pending-correction/policy-controls-receipt.json')['status'] ==
                'PASS_PENDING_POLICY_AND_REFUSALS', 'task-state causal qualification gates')
    results, resets = [], []
    kept_roles = ('c3', 'current', 'c3', 'current', 'c3', 'current')[:count]
    for index, role in enumerate(kept_roles):
        folder, source_id = root/f'{index:02}-{role}', plan['source_ids'][role]
        reset = root/f'{index:02}-{role}-reset/capture'
        result, replay = read(folder/'result.json'), read(folder/'replay.json')
        control, end = read(folder/'capture/control.json'), read(folder/'capture/exit.json')
        reset_control, reset_end = read(reset/'control.json'), read(reset/'exit.json')
        raw = (folder/'capture/boot.log').read_bytes()
        require(result['index'] == index and result['role'] == role and
                result['status'] == 'PASS_PHYSICAL_ROLE_AND_REPLAY', 'role identity/status')
        require(result['source_id'] == replay['source_id'] == control['source_id'] == source_id,
                'role source')
        require(replay['status'] == ('PASS_ADAPTED_REFERENCE_THREE_WORKLOADS_AND_REPLAY' if role == 'c3'
                                    else 'PASS_CURRENT_THREE_WORKLOADS_AND_REPLAY'), 'semantic status')
        require(replay['environment'] == control['environment'] == 'physical' and control['cpus'] == 24,
                'physical environment')
        require(replay['measurement_profile'] == 'lock-window-v1' and
                control['transport_profile'] == 'uart-115200-v2' and
                control['transport_seconds'] == list(PHYSICAL_UART_TRANSPORT), 'role profiles')
        require(result['serial_sha256'] == replay['serial_sha256'] == hashlib.sha256(raw).hexdigest() and
                replay['serial_bytes'] == end['bytes'] == len(raw), 'raw identity')
        require(control['stage'] == reset_control['stage'] == 'DONE', 'closed controllers')
        for closed, data in ((end, raw), (reset_end, (reset/'boot.log').read_bytes())):
            require(closed['rc'] == 0 and closed['failure'] is None and not closed['cleanup_failures'] and
                    closed['bytes'] == len(data), 'closed captures')
        require(envelope(raw, source_id, 24, control['requests']) == control['result'] == replay['transport'],
                'transport replay')
        require([w['workload'] for w in replay['workloads']] == plan['workloads'] and
                [w['workers'] for w in replay['workloads']] == plan['populations'] and
                all(w['functional_status'] == w['coverage_status'] == 'PASS' and
                    'window' in w and 'wire_decoding' in w for w in replay['workloads']), 'complete workloads')
        grub = control['grub']
        require(grub['confirmed'] and grub['role'] == role and grub['identity'] == plan['menu_identity'][:16]
                and grub['thermal_window'] == plan['grub_thermal_window'] and
                grub['thermal_range_millidegrees_c'] == plan['thermal_range_millidegrees_c'], 'GRUB conditions')
        samples = grub['thermal_samples'][-3:]
        low, high = plan['thermal_range_millidegrees_c']
        require(len(samples) == 3 and all(low <= s['millidegrees_c'] <= high for s in samples) and
                all(b['monotonic_ns'] - a['monotonic_ns'] >= 10**9 for a, b in zip(samples, samples[1:])),
                'three conditioned samples')
        require(reset_control['profile'] == 'R1_TERMINAL_RESET_TO_GRUB' and
                reset_control['source_id'] == source_id and
                reset_control['menu_id'] == plan['menu_identity'][:16] and
                reset_control['previous_serial_sha256'] == replay['serial_sha256'] and
                reset_control['previous_replay_sha256'] == sha(folder/'replay.json'), 'terminal reset binding')
        require(result['local_keyboard_commands'] == (['mem'] if index == 1 else []), 'keyboard coverage')
        if index == 2:
            require(replay['pre_command_serial']['profile'] == 'opaque-pre-editor-v1' and
                    replay['pre_command_serial']['raw_preserved'] is True,
                    'explicit pre-command interval')
        if index == 1:
            request = read(folder/'human-mem-request.json')
            confirmation = read(folder/'owner-keyboard-confirmation.json')
            require(request['command'] == 'mem' and 0 < request['after_bytes'] < len(raw) and
                    raw.index(b'[WORKLOAD_RX] LOCAL_READY') < request['after_bytes'], 'keyboard boundary')
            rows = re.findall(rb'\[MEM\]\[SUMMARY\] PASS [^\r\n]+', raw[request['after_bytes']:])
            require(len(rows) == 1 and confirmation['observed_mem'] == rows[0].decode('ascii') and
                    confirmation['request'] == request and confirmation['command'] == 'mem' and
                    confirmation['status'] == 'PASS_PHYSICAL_LOCAL_KEYBOARD_AFTER_W1', 'keyboard confirmation')
        results.append(result); resets.append(reset_control)
    require(pause['completed_roles'] == results[:2], 'pause retains this exact pair')
    if count >= 5:
        require(power['completed_roles'] == results[:5], 'power pause retains these exact roles')
    proofs = []
    # Deep replays run only after both input sets passed the structural checks.
    # They run as the supervisor's ordinary UID before opening the physical TTY.
    for index, role in enumerate(kept_roles):
        folder = root/f'{index:02}-{role}'
        source_id = plan['source_ids'][role]
        script = 'verify-serial-workload-reference.py' if role == 'c3' else 'verify-serial-workloads.py'
        if index == 5:
            script = 'verify-workload-pending.py'
        argv = [sys.executable, '-B', str(TOOLS/script), str(folder/'capture/boot.log'),
                '--control-receipt', str(folder/'capture/control.json'), '--source-id', source_id,
                '--cpus', '24', '--physical', '--measurement-profile', 'lock-window-v1']
        if role == 'c3':
            build = read(bundle/'references/0797bbbf/receipt.json')
            argv += ['--source', str(bundle/'references/0797bbbf/source'), '--reference', build['reference'],
                     '--reference-source', str(bundle/'originals/0797bbbf/source')]
        else:
            argv += ['--event-capacity', '65536']
            if index == 5:
                argv += ['--reader', 'current', '--source', str(bundle/'current/source'),
                         '--pending-wait-policy', plan['pending_wait_policy']]
        process = subprocess.run(argv, cwd=TOOLS.parent, capture_output=True, timeout=90)
        require(process.returncode == 0 and process.stdout == (folder/'replay.json').read_bytes(),
                'fresh identical semantic replay ' + role + ': ' + process.stderr.decode(errors='replace')[-1000:])
        replay_reset(folder, root/f'{index:02}-{role}-reset/capture', source_id, plan['menu_identity'])
        proofs.append(dict(role=role, source_id=source_id, reader_sha256=sha(TOOLS/script),
                           replay_sha256=sha(folder/'replay.json'), identical=True,
                           reset_replayed=True, original_reset_mono_ns=resets[index]['mono_ns']))
    require(all(sha(root/name) == digest for name, digest in manifest['files'].items()), 'inputs changed during replay')
    return root, results, resets, proofs
