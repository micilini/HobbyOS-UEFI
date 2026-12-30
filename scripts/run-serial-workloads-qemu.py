#!/usr/bin/env python3
"""One owned SMP24 QEMU with W1, picocom, original streams and complete replay."""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time
import uuid

TOOLS = Path(__file__).resolve().parents[1]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def execute(args):
    source, out = args.source.resolve(), args.output.resolve()
    picocom = args.picocom.resolve(strict=True)
    assert picocom.is_file() and os.access(picocom, os.X_OK), 'Executable picocom path required'
    assert os.access(TOOLS / 'scripts/qemu-agent.sh', os.X_OK), 'Preserve executable launcher permissions'
    expected = json.loads(args.build_receipt.read_text())
    assert bool(expected.get('reference')) == bool(args.reference_source), 'Reference requires its exact reader source'
    assert expected['status'] == 'PASS_CANONICAL_BUILD_AND_STACK'
    source_id = expected['source_id']
    assert re.fullmatch('[0-9a-f]{16}', source_id)
    for name in ('kernel.elf', 'BOOTX64.EFI', 'hobbyos.img'):
        assert sha(source / name) == expected['artifacts'][name]['sha256'], name
    assert subprocess.check_output([sys.executable, '-B', 'scripts/serial-build-id.py'],
                                    cwd=source, text=True).strip() == source_id
    assert len(os.sched_getaffinity(0)) >= 24, 'SMP24 requires at least 24 schedulable host CPUs'
    for proc in Path('/proc').iterdir():
        if not proc.name.isdigit():
            continue
        try:
            executable = (proc / 'cmdline').read_bytes().split(b'\0')[0]
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            continue
        assert not Path(os.fsdecode(executable)).name.startswith('qemu-system-'), 'Another guest active'
    out.mkdir(parents=True, exist_ok=False)
    runtime = out / 'runtime'
    runtime.mkdir()
    image = out / 'working.img'
    shutil.copy2(source / 'hobbyos.img', image)
    short = Path('/tmp') / ('hobbyos-w1-' + uuid.uuid4().hex[:12])
    short.symlink_to(runtime, target_is_directory=True)
    env = {k: v for k, v in os.environ.items() if not k.startswith(('QEMU_', 'HOBBYOS_'))}
    env.update(QEMU_RUNTIME=str(short), HOBBYOS_IMAGE=str(image), HOBBYOS_KERNEL=str(source / 'kernel.elf'),
               QEMU_SERIAL_SOCKET=str(short / 'com.sock'), QEMU_CAPACITY_RAM='demand',
               QEMU_CLOCK_PROFILE='capacity-native-tsc', SMP='24', ACCEL='kvm', MACHINE='q35', MEM='16384M',
               QEMU_VM_ID=str(uuid.uuid4()), HOBBYOS_PICOCOM=str(picocom), PYTHONDONTWRITEBYTECODE='1')
    if args.local_keyboard:
        env['QEMU_I8042'] = 'off'
    plan = dict(source_id=source_id, artifacts=expected['artifacts'], cpus=24, memory_mib=16384,
                clock_profile=env['QEMU_CLOCK_PROFILE'], whole_run_seconds=900,
                transport_seconds=[180, 180, 180], boot_seconds=240,
                host_schedulable_cpus=sorted(os.sched_getaffinity(0)),
                host_boot_id=Path('/proc/sys/kernel/random/boot_id').read_text().strip(),
                vm_id=env['QEMU_VM_ID'],
                local_keyboard=args.local_keyboard, ps2_enabled=not args.local_keyboard,
                picocom=dict(path=str(picocom), sha256=sha(picocom)),
                authority='Virtual functional control; no physical performance credit')
    (out / 'plan.json').write_text(json.dumps(plan, indent=2) + '\n')
    bridge = capture = None
    failure, cleanup = None, []
    logs = []

    def start(name, argv):
        log = (out / (name + '.log')).open('xb')
        logs.append(log)
        return subprocess.Popen(argv, cwd=TOOLS, env=env, stdout=log, stderr=subprocess.STDOUT)

    def command(name, argv, timeout=90):
        with (out / (name + '.log')).open('xb') as log:
            result = subprocess.run(argv, cwd=TOOLS, env=env, stdout=log, stderr=subprocess.STDOUT, timeout=timeout)
        assert result.returncode == 0, (name, result.returncode)

    def wait_until(predicate, process, seconds):
        deadline = time.monotonic() + seconds
        while not predicate() and process.poll() is None and time.monotonic() < deadline:
            time.sleep(.05)
        assert predicate(), ('readiness missing', process.poll())

    try:
        bridge = start('bridge', [sys.executable, '-B', str(TOOLS / 'scripts/hobbyos-serial.py'),
                       'bridge', '--listen', str(short / 'com.sock'), '--output', str(out / 'bridge'), '--duration', '1200'])
        wait_until(lambda: (short / 'com.sock').is_socket() and 'PTY ' in (out / 'bridge.log').read_text(), bridge, 15)
        tty = next(row.split()[1] for row in (out / 'bridge.log').read_text().splitlines() if row.startswith('PTY '))
        capture_argv = [sys.executable, '-B', str(TOOLS / 'scripts/capture-serial-proof.py'),
                        '--tty', tty, '--by-path', tty, '--rdev', str(os.stat(tty).st_rdev),
                        '--output', str(out / 'capture'), '--source-id', source_id,
                        '--workload-cpus', '24', '--workload-environment', 'qemu']
        if args.local_keyboard:
            capture_argv.append('--hold-after-workloads')
        capture = start('capture', capture_argv)
        wait_until(lambda: (out / 'capture/ready.json').is_file(), capture, 20)
        command('start', ['make', '-o', 'hobbyos.img', 'qemu-agent-start', 'SMP=24',
                         'ACCEL=kvm', 'MACHINE=q35', 'MEM=16384M'])
        pid = int((runtime / 'qemu.pid').read_text())
        process = dict(pid=pid, argv=[os.fsdecode(a) for a in (Path('/proc') / str(pid) / 'cmdline').read_bytes().split(b'\0') if a],
                       affinity=sorted(os.sched_getaffinity(pid)),
                       qemu_executable_sha256=sha(Path('/proc') / str(pid) / 'exe'))
        (out / 'process.json').write_text(json.dumps(process, indent=2) + '\n')
        if args.local_keyboard:
            actual = process['argv']
            assert actual[actual.index('-machine') + 1] == 'q35,memory-backend=capacity.ram,i8042=off'
            assert 'usb-kbd,bus=xhci.0' in actual
        print('QEMU_W1_STARTED', source_id, pid, flush=True)
        deadline, notice = time.monotonic() + 900, time.monotonic()
        local_sent = local_complete = None
        owner_stop = False
        while capture.poll() is None:
            assert time.monotonic() < deadline, 'Whole run deadline'
            available = next(int(row.split()[1]) * 1024 for row in Path('/proc/meminfo').read_text().splitlines()
                             if row.startswith('MemAvailable:'))
            assert available > 1024 ** 3, 'Host available memory bound'
            assert bridge.poll() is None, 'Bridge stopped early'
            if args.local_keyboard and not owner_stop:
                # Observe only the tail while workloads run. The unchanged
                # readers authenticate every complete stream after the guest.
                with (out / 'capture/boot.log').open('rb') as stream:
                    stream.seek(max(0, os.fstat(stream.fileno()).st_size - 8192))
                    tail = stream.read()
                if local_sent is None and b'[WORKLOAD_RX] LOCAL_READY\r\n' in tail:
                    local_sent = time.monotonic()
                    argv = [sys.executable, '-B', str(TOOLS / 'scripts/qemu_hmp.py'),
                            '--socket', str(short / 'hmp.sock'), 'text', 'mem', '--enter']
                    (out / 'local-keyboard-invocation.json').write_text(json.dumps(dict(
                        argv=argv, serial_bytes=(out / 'capture/boot.log').stat().st_size,
                        monotonic_ns=time.monotonic_ns()), indent=2) + '\n')
                    command('local-keyboard', argv, timeout=10)
                if local_sent is not None:
                    assert time.monotonic() - local_sent < 30, 'Local keyboard command deadline'
                    if b'[MEM][SUMMARY] PASS ' in tail and b'heap_integrity=1\r\n' in tail:
                        if local_complete is None:
                            local_complete = time.monotonic()
                        elif time.monotonic() - local_complete >= .5:
                            ready = json.loads((out / 'capture/ready.json').read_text())
                            (out / 'capture/request-stop').write_text(str(ready['picocom']) + '\n')
                            owner_stop = True
            if time.monotonic() - notice >= 20:
                print('SERIAL_BYTES', (out / 'capture/boot.log').stat().st_size, flush=True)
                notice = time.monotonic()
            time.sleep(.2)
        assert capture.returncode == 0, ('Capture failed', capture.returncode)
    except BaseException as error:
        failure = repr(error)
    finally:
        if capture and capture.poll() is None:
            capture.terminate()
            try:
                capture.wait(timeout=15)
            except subprocess.TimeoutExpired:
                capture.kill()
                capture.wait()
                cleanup.append('Capture required SIGKILL')
        try:
            if (runtime / 'qemu.pid').exists():
                command('stop', ['bash', 'scripts/qemu-agent.sh', 'stop'])
        except BaseException as error:
            cleanup.append('Guest cleanup: ' + repr(error))
        if bridge:
            try:
                bridge.wait(timeout=10)
            except subprocess.TimeoutExpired:
                bridge.terminate()
                bridge.wait(timeout=10)
                cleanup.append('Bridge required SIGTERM')
        if short.is_symlink():
            short.unlink()
        for log in logs:
            log.close()
        (out / 'execution-exit.json').write_text(json.dumps(dict(failure=failure, cleanup=cleanup,
            utc=datetime.datetime.now(datetime.timezone.utc).isoformat()), indent=2) + '\n')
    if failure or cleanup:
        raise RuntimeError((failure, cleanup))
    raw = (out / 'capture/boot.log').read_bytes()
    bridge_raw = (out / 'bridge/rx.bin').read_bytes()
    assert bridge_raw == raw, 'Picocom and original bridge streams differ'
    assert (out / 'bridge/tx.bin').read_bytes() == (out / 'capture/tx.bin').read_bytes(), 'TX streams differ'
    verifier = 'verify-serial-workload-reference.py' if expected.get('reference') else 'verify-serial-workloads.py'
    argv = [sys.executable, '-B', str(TOOLS / 'scripts' / verifier), str(out / 'capture/boot.log'),
            '--control-receipt', str(out / 'capture/control.json'), '--source-id', source_id, '--cpus', '24']
    if expected.get('reference'):
        argv.extend(['--source', str(source), '--reference', expected['reference'],
                     '--reference-source', str(args.reference_source.resolve())])
    elif 'recording_event_capacity' in expected:
        argv.extend(['--event-capacity', str(expected['recording_event_capacity'])])
    with (out / 'replay.json').open('xb') as stdout, (out / 'replay.stderr').open('xb') as stderr:
        result = subprocess.run(argv, cwd=TOOLS, env=env, stdout=stdout, stderr=stderr)
    (out / 'replay-exit.json').write_text(json.dumps(dict(argv=argv, exit=result.returncode), indent=2) + '\n')
    assert result.returncode == 0, 'Workload replay failed; originals preserved'
    replayed = json.loads((out / 'replay.json').read_text())
    local_result = None
    if args.local_keyboard:
        ready = list(re.finditer(rb'^\[WORKLOAD_RX\] LOCAL_READY\r?$', raw, re.M))
        stats = list(re.finditer(rb'^@W1 S .+\r?$', raw, re.M))
        memory = list(re.finditer(rb'^\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) pmm_free=(\d+) '
                                 rb'pmm_used=(\d+) .*pmm_integrity=1 heap_integrity=1\r?$', raw, re.M))
        assert len(ready) == len(stats) == len(memory) == 1, 'Unique local handoff and memory command'
        assert stats[0].end() < ready[0].start() < memory[0].start(), 'Local command follows completed W1'
        total, free, used = map(int, memory[0].groups())
        assert total == free + used and free > 0 and used > 0, 'Local memory integrity'
        local_result = dict(status='PASS_USB_KEYBOARD_AFTER_W1', command='mem', ps2_enabled=False,
                            ready_offset=ready[0].start(), command_result_offset=memory[0].start())
        (out / 'local-keyboard-result.json').write_text(json.dumps(local_result, indent=2) + '\n')
    outcome = dict(status='PASS_QEMU_W1_THREE_WORKLOADS', source_id=source_id,
                   reference=expected.get('reference'),
                   serial_sha256=sha(out / 'capture/boot.log'), serial_bytes=len(raw),
                   workloads=[dict(name=r['workload'], status=r['functional_status']) for r in replayed['workloads']],
                   local_keyboard=local_result, guest_stopped=True, physical_credit=False)
    (out / 'result.json').write_text(json.dumps(outcome, indent=2) + '\n')
    print(json.dumps(outcome), flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source', type=Path, required=True)
    parser.add_argument('--build-receipt', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--picocom', type=Path, default=Path('/usr/bin/picocom'))
    parser.add_argument('--reference-source', type=Path)
    parser.add_argument('--local-keyboard', action='store_true',
                        help='After W1, execute mem through USB keyboard with PS/2 disabled')
    execute(parser.parse_args())
