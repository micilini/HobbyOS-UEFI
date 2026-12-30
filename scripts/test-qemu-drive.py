#!/usr/bin/env python3
"""Exercise the writable-image observer against a real child FD without a VM."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import memory_evidence as E
import qemu_process as processes
import per_cpu_evidence as V
import time
import threading


def refused(reason, operation):
    try:
        operation()
    except ValueError as error:
        E.require(str(error) == reason, 'UNEXPECTED_DRIVE_REJECTION')
        print('REJECTED', reason)
        return
    raise ValueError('MISSED_DRIVE_REJECTION ' + reason)


def exercise(root):
    image = root/'working.img'
    other = root/'other.img'
    binary = root/'payload'
    pidfile = root/'qemu.pid'
    launch = root/'launch.json'
    receipts = root/'receipts'
    receipts.mkdir()
    image.write_bytes(b'initial')
    other.write_bytes(b'changed')
    binary.write_bytes(b'fixture')
    proof = processes.before_launch(image)
    os.environ['TIMER_NATIVE_DISK'] = json.dumps(proof)
    os.environ['QEMU_LAUNCH_RECEIPT'] = str(launch)
    program = """
import os, sys
with open(sys.argv[1], 'r+b', buffering=0) as disk:
    disk.write(b'changed')
    print(disk.fileno(), flush=True)
    if sys.stdin.readline() == 'replace\\n':
        with open(sys.argv[2], 'rb') as other:
            os.dup2(other.fileno(), disk.fileno())
        print('replaced', flush=True)
        sys.stdin.readline()
"""
    argv = [sys.executable, '-c', program, str(image), str(other), '-bios', str(binary),
            '-drive', f'file={image},format=raw,cache=writeback', '-pidfile', str(pidfile)]
    record = dict(image=dict(path=str(image), size=7, sha256=E.sha(image)),
                  firmware=[dict(sha256=E.sha(binary))], elf=dict(sha256=E.sha(binary)), argv=argv)
    E.write(launch, record)
    with subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as child:
        try:
            fd = int(child.stdout.readline())
            pidfile.write_text(str(child.pid))
            proc = Path('/proc')/str(child.pid)
            E.require(image.read_bytes() == other.read_bytes(), 'WRITE_NOT_OBSERVED')
            def observe():
                processes.observe(receipts, str(pidfile), image, binary, argv)
            observe()
            path, = receipts.iterdir()
            receipt = json.loads(path.read_text())
            drive = receipt['drive']
            E.require(drive['fd'] == fd and drive['image'] == receipt['image'] == proof['image']
                      and drive['image']['sha256'] != E.sha(image) and
                      drive['bound_ns'] <= receipt['drive_rechecked_ns'], 'DRIVE_PREIMAGE_LOST')
            print('PASS live writable drive with changed bytes')
            record['image']['sha256'] = E.sha(image)
            launch.write_text(json.dumps(record))
            refused('QEMU_PRELAUNCH_IMAGE', observe)
            child.stdin.write('replace\n')
            child.stdin.flush()
            E.require(child.stdout.readline() == 'replaced\n', 'FD_REPLACEMENT_FAILED')
            refused('QEMU_OPEN_DRIVE_LIFETIME', lambda: processes.recheck_drive(drive, proc, image))
            refused('QEMU_NATIVE_OPEN_DRIVE', observe)
            image.unlink()
            other.rename(image)
            refused('QEMU_NATIVE_DISK_IDENTITY', observe)
            E.require(list(receipts.iterdir()) == [path], 'FAILED_OBSERVATION_RECORDED')
        finally:
            child.stdin.close()
            child.wait(timeout=5)
        E.require(child.returncode == 0, 'DRIVE_CHILD_FAILED')


def exit_boundary():
    collector = V.module('memory-qemu')
    with subprocess.Popen([sys.executable, '-B', '-c', 'import sys\nsys.stdin.readline()'],
                          stdin=subprocess.PIPE) as child:
        fd = os.pidfd_open(child.pid)
        try:
            refused('QEMU_STILL_RUNNING', lambda: collector.confirm_exit(fd, 0))
            refused('QEMU_EXIT_BUDGET', lambda: collector.confirm_exit(fd, 3001))
            E.require(child.poll() is None, 'LIVE_CHILD_WAS_SIGNALED')
            start = time.monotonic_ns()
            release = threading.Timer(0.08, child.stdin.close)
            release.start()
            try:
                end = collector.confirm_exit(fd)
                E.require(end >= start + 80000000 and child.wait(timeout=1) == 0,
                          'EXIT_NOT_WITNESSED')
                E.require(collector.confirm_exit(fd, 0) >= end, 'ALREADY_EXITED')
            finally:
                release.join()
        finally:
            os.close(fd)
            child.stdin.close()
    print('PASS live, draining and already exited child with original pidfd')


if __name__ == '__main__':
    exit_boundary()
    with tempfile.TemporaryDirectory(dir=E.ROOT/'backups', prefix='drive-observer-') as folder:
        exercise(Path(folder))
