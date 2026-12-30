#!/usr/bin/env python3
"""One picocom reader, reserved original logs, and opt-in finite control."""
import argparse
import ctypes
import errno
import hashlib
import json
import os
from pathlib import Path
import pty
import resource
import select
import signal
import stat
import time

from serial_proof_control import Live

MIB = 1024**2
RAW_LIMIT = 128*MIB
OBSERVATION_INTERVAL = .02


def reserve(path, size, keep_size=True):
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600)
    try:
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.fallocate(fd, 1 if keep_size else 0, ctypes.c_longlong(0), ctypes.c_longlong(size)):
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code), str(path))
        os.fsync(fd)
        if os.fstat(fd).st_blocks*512 < size:
            raise RuntimeError('reservation not physically allocated')
    except BaseException:
        os.close(fd)
        raise
    return fd


def capture(args):
    os.umask(0o077)
    picocom = Path(os.environ.get('HOBBYOS_PICOCOM', '/usr/bin/picocom'))
    if not (picocom.is_absolute() and picocom.is_file() and os.access(picocom, os.X_OK)):
        raise RuntimeError('picocom requires an executable absolute path')
    picocom = picocom.resolve(strict=True)
    picocom_sha256 = hashlib.sha256(picocom.read_bytes()).hexdigest()
    device = os.stat(args.tty)
    if not (stat.S_ISCHR(device.st_mode) and device.st_rdev == args.rdev and
            os.path.samefile(args.tty, args.by_path) and os.access(args.tty, os.R_OK | os.W_OK)):
        raise RuntimeError('TTY identity or access changed')
    out = args.output.resolve()
    out.mkdir(mode=0o700, parents=False, exist_ok=False)
    capacities = {'boot.log': RAW_LIMIT, 'terminal.bin': 160*MIB, 'events.jsonl': 128*MIB,
                  'tx.bin': MIB, 'emergency.reserve': 16*MIB}
    descriptors = {}
    slots = ('pid', 'ready', 'failure', 'exit', 'control')
    try:
        for name, size in capacities.items():
            descriptors[name] = reserve(out/name, size)
        for name in slots:
            descriptors[name+'.reserve'] = reserve(out/(name+'.reserve'), 65536)
    except BaseException as exc:
        for fd in descriptors.values():
            os.close(fd)
        (out/'preflight-failure.json').write_text(json.dumps(dict(cause=repr(exc)))+'\n')
        raise
    directory = os.open(out, os.O_RDONLY | os.O_DIRECTORY)
    os.fsync(directory)

    def mark(name, **fields):
        fd = descriptors[name+'.reserve']
        raw = (json.dumps(dict(mono_ns=time.monotonic_ns(), **fields), indent=2)+'\n').encode()
        if len(raw) > 65536:
            raise RuntimeError('metadata reservation exceeded')
        if os.write(fd, raw) != len(raw):
            raise RuntimeError('short metadata write')
        os.ftruncate(fd, len(raw))
        os.fsync(fd)
        os.rename(out/(name+'.reserve'), out/(name+'.json'))
        os.fsync(directory)

    positions = dict.fromkeys(capacities, 0)

    def append(name, raw):
        if positions[name]+len(raw) > capacities[name]:
            raise RuntimeError(name+' reservation reached')
        at = 0
        while at < len(raw):
            n = os.write(descriptors[name], raw[at:])
            if not n:
                raise RuntimeError(name+' short write')
            at += n
        positions[name] += len(raw)

    def event(**fields):
        append('events.jsonl', (json.dumps(dict(mono_ns=time.monotonic_ns(), **fields))+'\n').encode())

    if getattr(args, 'restart_from', None):
        from serial_restart_control import Live as RestartLive
        controller = RestartLive(args.restart_from, args.restart_replay, args.source_id, args.grub_menu_id,
                                 getattr(args, 'restart_manual_menu', False))
    elif getattr(args, 'grub_role', None):
        from serial_grub_control import Live as GrubLive
        controller = GrubLive(args.source_id, args.workload_cpus or 24, args.workload_environment,
                              args.grub_role, args.grub_menu_id, args.grub_resume, args.grub_thermal_i9,
                              getattr(args, 'grub_thermal_window', 'baseline-36-46'),
                              getattr(args, 'workload_transport_profile', 'legacy'))
    elif getattr(args, 'workload_cpus', None):
        from serial_workload_control import Live as WorkloadLive
        controller = WorkloadLive(args.source_id, args.workload_cpus, args.workload_environment,
                                  getattr(args, 'workload_transport_profile', 'legacy'))
    else:
        controller = Live(args.source_id, args.proof_id) if args.source_id else None
    pending_signals = []
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP):
        signal.signal(sig, lambda n, _frame: pending_signals.append(n))
    argv = [str(picocom), '--baud', '115200', '--flow', 'n', '--parity', 'n',
            '--databits', '8', '--stopbits', '1', '--logfile', str(out/'boot.log'), args.tty]
    pid, master = pty.fork()
    if not pid:
        for fd in descriptors.values():
            os.close(fd)
        os.close(directory)
        resource.setrlimit(resource.RLIMIT_FSIZE, (RAW_LIMIT, RAW_LIMIT))
        os.execv(argv[0], argv)
    failure, cleanup = None, []
    ready = stopped = False
    banner = bytearray()
    origin = last_sync = last_pty = last_rx = time.monotonic()
    done_since = stopped_at = None
    status = None
    raw_seen = 0
    pty_reported = 0
    rawfd = descriptors['boot.log']

    def transmit(byte):
        n = os.write(master, byte)
        append('tx.bin', byte[:n])
        event(direction='TX', offset=positions['tx.bin']-n, length=n)
        return n

    def first(exc):
        nonlocal failure
        if failure is None:
            failure = str(exc)
        else:
            cleanup.append(str(exc))

    def observe_terminal(now, final=False):
        nonlocal last_pty, pty_reported
        used = positions['terminal.bin']
        if used > pty_reported and (final or now-last_pty >= OBSERVATION_INTERVAL):
            event(direction='PTY', offset=pty_reported, length=used-pty_reported)
            pty_reported = used
            last_pty = now

    try:
        mark('pid', schema=3, unit=args.unit, supervisor=os.getpid(), picocom=pid,
             hold_after_workloads=getattr(args, 'hold_after_workloads', False),
             boot_id=Path('/proc/sys/kernel/random/boot_id').read_text().strip(), argv=argv,
             picocom_sha256=picocom_sha256,
             tty=os.path.realpath(args.tty), rdev=args.rdev, by_path=args.by_path,
             proc_start_ticks=int(Path(f'/proc/{pid}/stat').read_text().split()[21]),
             reservations=capacities, log_inode=os.fstat(rawfd).st_ino)
        while True:
            now = time.monotonic()
            readable, _, _ = select.select([master], [], [], .002 if controller and
                                           controller.sent < len(controller.tx) else OBSERVATION_INTERVAL)
            now = time.monotonic()
            if readable:
                # Drain immediately so picocom's terminal output cannot block
                # its serial input. Group observations, not transport reads.
                try:
                    chunk = os.read(master, 65536)
                except OSError as exc:
                    if exc.errno != errno.EIO:
                        raise
                    break
                if not chunk:
                    break
                append('terminal.bin', chunk)
                if not ready:
                    banner.extend(chunk)
                    if b'Terminal ready' in banner:
                        ready = True
                        mark('ready', picocom=pid, terminal_offset=positions['terminal.bin'],
                             original_rx_bytes=os.fstat(rawfd).st_size, reservations_verified=True)
                    if len(banner) > 65536:
                        raise RuntimeError('picocom startup output cap')
            observe_terminal(now)
            used = os.fstat(rawfd).st_size
            if used > raw_seen and now-last_rx >= OBSERVATION_INTERVAL:
                last_rx = now
                if used >= RAW_LIMIT-65536:
                    raise RuntimeError('raw capture reservation reached')
                chunk = os.pread(rawfd, used-raw_seen, raw_seen)
                event(direction='RX', offset=raw_seen, length=len(chunk))
                raw_seen += len(chunk)
                if controller:
                    controller.feed(chunk)
            if controller and ready and not stopped:
                controller.check()
                controller.transmit(transmit)
                if controller.stage == 'DONE' and done_since is None:
                    done_since = now
            if pending_signals:
                first('supervisor signal '+str(pending_signals.pop(0)))
            if not ready and now-origin > 10:
                first('picocom startup timeout')
            if now-origin > 10800:
                first('capture duration bound')
            request = out/'request-stop'
            requested = request.is_file() and request.read_text().strip() == str(pid)
            complete = (done_since is not None and now-done_since >= .25 and
                        not getattr(args, 'hold_after_workloads', False) and
                        not getattr(args, 'hold_after_grub', False))
            if not stopped and (failure or requested or complete):
                if controller and requested and controller.stage != 'DONE':
                    first('owner stop before proof control completed')
                event(stop=True, requested=requested, complete=complete, cause=failure)
                if ready:
                    os.write(master, b'\x01\x18')
                else:
                    os.kill(pid, signal.SIGTERM)
                stopped, stopped_at = True, now
            if stopped and now-stopped_at > 5:
                raise RuntimeError('picocom stop timeout')
            if now-last_sync >= 10:
                for name in ('boot.log','terminal.bin','events.jsonl','tx.bin'):
                    os.fsync(descriptors[name])
                last_sync = now
    except BaseException as exc:
        first(repr(exc))
    finally:
        if failure:
            try:
                os.kill(pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
        deadline = time.monotonic()+5
        while status is None:
            found, value = os.waitpid(pid, os.WNOHANG)
            if found:
                status = value
                break
            if time.monotonic() >= deadline:
                os.kill(pid, signal.SIGKILL)
                _, status = os.waitpid(pid, 0)
                first('picocom forced termination')
                break
            time.sleep(.01)
        os.close(master)
        try:
            observe_terminal(time.monotonic(), final=True)
        except BaseException as exc:
            first('final PTY observation: '+repr(exc))
        # Free only this attempt's preallocated emergency blocks before receipts.
        os.unlink(out/'emergency.reserve')
        os.close(descriptors.pop('emergency.reserve'))
        for name in ('boot.log','terminal.bin','events.jsonl','tx.bin'):
            try:
                os.fsync(descriptors[name])
                # Truncate to the existing EOF to release KEEP_SIZE extents.
                # No visible byte is removed, even on an incomplete capture.
                length = os.fstat(descriptors[name]).st_size
                os.ftruncate(descriptors[name], length)
                os.fsync(descriptors[name])
            except OSError as exc:
                first(name+': '+repr(exc))
        rc = os.waitstatus_to_exitcode(status)
        if rc or not ready or not stopped:
            first(f'incomplete picocom exit rc={rc} ready={ready} stopped={stopped}')
        if controller and controller.stage != 'DONE':
            first('control incomplete: '+controller.stage)
        if controller:
            mark('control', **controller.receipt())
        if failure:
            mark('failure', cause=failure, cleanup_failures=cleanup)
        mark('exit', picocom=pid, rc=rc, ready=ready, stop_requested=stopped,
             failure=failure, cleanup_failures=cleanup, bytes=os.fstat(rawfd).st_size,
             terminal_bytes=positions['terminal.bin'], tx_bytes=positions['tx.bin'])
        for fd in descriptors.values():
            os.close(fd)
        os.close(directory)
    return int(failure is not None)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tty', required=True)
    parser.add_argument('--by-path', required=True)
    parser.add_argument('--rdev', type=int, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--unit', default='private-pty-test')
    parser.add_argument('--source-id')
    parser.add_argument('--proof-id')
    parser.add_argument('--workload-cpus', type=int)
    parser.add_argument('--workload-environment', choices=('qemu', 'physical'), default='physical')
    parser.add_argument('--workload-transport-profile', choices=('legacy', 'uart-115200-v2'), default='legacy',
                        help='Explicit physical UART delivery budget; kernel workload deadlines are unchanged')
    parser.add_argument('--hold-after-workloads', action='store_true',
                        help='Retain the local-console tail until the existing owner stop request')
    parser.add_argument('--grub-role', choices=('c3', 'current', 'prebalance', 'postbalance', 'production'))
    parser.add_argument('--grub-menu-id')
    parser.add_argument('--grub-resume', action='store_true', help='Confirm an already displayed GRUB menu with a fresh query')
    parser.add_argument('--restart-manual-menu', action='store_true',
                        help='Observe the terminal reset ACK; operator confirms and selects the next menu entry')
    parser.add_argument('--grub-thermal-i9', action='store_true', help='Qualified i9-only read-only package MSR preboot sampling')
    parser.add_argument('--grub-thermal-window', choices=('baseline-36-46', 'grub-50-56'),
                        default='baseline-36-46', help='Explicit maintainer-approved preboot window')
    parser.add_argument('--hold-after-grub', action='store_true', help='Keep a production/local-input tail after controlled boot')
    parser.add_argument('--restart-from', type=Path, help='Closed W1 capture with terminal reset capability')
    parser.add_argument('--restart-replay', type=Path, help='Successful verifier result for those exact retained bytes')
    args = parser.parse_args()
    if args.hold_after_workloads and not args.workload_cpus:
        parser.error('hold-after-workloads requires workload-cpus')
    if args.proof_id and args.workload_cpus:
        parser.error('proof and workload controls are exclusive')
    if args.workload_transport_profile != 'legacy' and (not args.workload_cpus or
            args.workload_environment != 'physical' or args.proof_id or args.restart_from or args.grub_role == 'production'):
        parser.error('UART transport profile requires a physical W1 workload role')
    if args.restart_manual_menu and not args.restart_from:
        parser.error('restart-manual-menu requires restart-from')
    if bool(args.grub_role or args.restart_from) != bool(args.grub_menu_id):
        parser.error('grub-role and grub-menu-id are required together')
    if (args.grub_resume or args.grub_thermal_i9 or args.hold_after_grub) and not args.grub_role:
        parser.error('GRUB options require grub-role')
    if args.grub_thermal_window != 'baseline-36-46' and not args.grub_thermal_i9:
        parser.error('grub-thermal-window requires grub-thermal-i9')
    if args.grub_role and (args.proof_id or (args.grub_role != 'production' and not args.workload_cpus)):
        parser.error('GRUB test roles require workload-cpus and exclude IRQ proof')
    if bool(args.restart_from) != bool(args.restart_replay) or (args.restart_from and (args.grub_role or args.proof_id or args.workload_cpus)):
        parser.error('restart requires its replay and excludes other control modes')
    if bool(args.source_id) != bool(args.proof_id or args.workload_cpus or args.grub_role or args.restart_from):
        parser.error('source-id requires either proof-id or workload-cpus')
    raise SystemExit(capture(args))
