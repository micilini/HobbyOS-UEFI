#!/usr/bin/env python3
"""Real socket/PTY fragmented traffic through the actual bridge implementation."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import select
import socket
import stat
import subprocess
import sys
import tempfile
import time


def child(script, directory, fragmented):
    sys.path.insert(0, str(script.parent))
    spec = importlib.util.spec_from_file_location('actual_serial_bridge', script)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    original_read = os.read
    if fragmented:
        def fragment(fd, size):
            if stat.S_ISSOCK(os.fstat(fd).st_mode):
                size = min(size, 1)
            return original_read(fd, size)
        os.read = fragment
    module.bridge(argparse.Namespace(action='bridge', output=directory/'bridge',
                  listen=str(directory/'serial.sock'), tty=None, socket=None,
                  boot_timeout=5, timeout=5, duration=8))


def run(script, directory, fragmented):
    directory.mkdir()
    log = (directory/'process.log').open('wb')
    process = subprocess.Popen([sys.executable, '-B', __file__, '--child',
                               str(script), str(directory), str(int(fragmented))],
                              stdout=log, stderr=subprocess.STDOUT)
    tty_fd = None
    start = time.monotonic()
    try:
        deadline = start+6
        while not (directory/'serial.sock').exists():
            assert process.poll() is None and time.monotonic() < deadline, 'bridge startup'
            time.sleep(.005)
        line = next(line for line in (directory/'process.log').read_text().splitlines()
                    if line.startswith('PTY '))
        tty_fd = os.open(line.split()[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        payload = bytes(range(256))*256 if fragmented else b'final-short-fragment'
        command = b'hello bridge\r' if fragmented else b''
        received, transmitted = bytearray(), bytearray()
        with socket.socket(socket.AF_UNIX) as channel:
            channel.connect(str(directory/'serial.sock'))
            channel.sendall(payload)
            channel.setblocking(False)
            # Let the PTY apply real backpressure before the consumer drains it.
            if fragmented:
                time.sleep(.04)
            assert os.write(tty_fd, command) == len(command)
            while len(received) < len(payload) or len(transmitted) < len(command):
                assert time.monotonic() < deadline, 'bridge progress deadline'
                ready = select.select([tty_fd, channel], [], [], .05)[0]
                if tty_fd in ready:
                    received.extend(os.read(tty_fd, 65536))
                if channel in ready:
                    chunk = channel.recv(4096)
                    assert chunk, 'early serial disconnect'
                    transmitted.extend(chunk)
            assert bytes(received) == payload and bytes(transmitted) == command, 'wire bytes'
        process.wait(timeout=2)
        assert process.returncode == 0, 'bridge process failed'
        base = directory/'bridge'
        assert (base/'rx.bin').read_bytes() == payload, 'raw RX differs'
        assert (base/'tx.bin').read_bytes() == command, 'raw TX differs'
        assert json.loads((base/'bridge.json').read_text())['status'] == 'DISCONNECTED'
        cursor = dict(rx=0, tx=0)
        previous = 0
        tx_times = []
        rows = (base/'events.tsv').read_text().splitlines()
        for row in rows:
            stamp, direction, offset, length = row.split()
            stamp, offset, length = int(stamp), int(offset), int(length)
            assert stamp >= previous and offset == cursor[direction] and length > 0, 'event continuity'
            cursor[direction] += length
            previous = stamp
            if direction == 'tx':
                assert length == 1, 'TX must retain byte pacing observations'
                tx_times.append(stamp)
        assert cursor == dict(rx=len(payload), tx=len(command)), 'final event coverage'
        assert all(b-a >= 2_000_000 for a, b in zip(tx_times, tx_times[1:])), 'TX pacing'
        # Fragmentation is legal for a byte stream. It must not generate one
        # metadata record per byte, even with concurrent input and PTY pressure.
        assert len(rows) < 2048, f'fragmentation inflated metadata: {len(rows)} events'
        return dict(fragmented=fragmented, bytes=len(payload), events=len(rows),
                    elapsed_seconds=time.monotonic()-start)
    finally:
        if process.poll() is None:
            process.terminate()
            process.wait(timeout=3)
        if tty_fd is not None:
            os.close(tty_fd)
        log.close()


def run_eof_backpressure(script, directory):
    """The peer can close while original bytes still await the PTY consumer."""
    directory.mkdir()
    log = (directory/'process.log').open('xb')
    process = subprocess.Popen([sys.executable, '-B', __file__, '--child',
                               str(script), str(directory), '0'],
                              stdout=log, stderr=subprocess.STDOUT)
    tty_fd = None
    payload = bytes(range(256)) * 2048
    try:
        deadline = time.monotonic() + 6
        while not (directory/'serial.sock').exists():
            assert process.poll() is None and time.monotonic() < deadline
            time.sleep(.005)
        line = next(line for line in (directory/'process.log').read_text().splitlines()
                    if line.startswith('PTY '))
        tty_fd = os.open(line.split()[1], os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
        with socket.socket(socket.AF_UNIX) as channel:
            channel.settimeout(2)
            channel.connect(str(directory/'serial.sock'))
            channel.sendall(payload)
        # The bridge sees socket EOF before this consumer releases PTY pressure.
        time.sleep(.1)
        received = bytearray()
        while len(received) < len(payload):
            assert time.monotonic() < deadline, 'EOF tail progress deadline'
            if select.select([tty_fd], [], [], .05)[0]:
                chunk = os.read(tty_fd, 65536)
                assert chunk, 'EOF discarded bytes pending for the PTY'
                received.extend(chunk)
        assert bytes(received) == payload
        process.wait(timeout=2)
        assert process.returncode == 0
        assert (directory/'bridge/rx.bin').read_bytes() == payload
        assert (directory/'bridge/tx.bin').read_bytes() == b''
        assert json.loads((directory/'bridge/bridge.json').read_text())['status'] == 'DISCONNECTED'
        return dict(case='socket-eof-with-pty-backpressure', bytes=len(payload), status='PASS')
    finally:
        if process.poll() is None:
            process.terminate()
            process.wait(timeout=3)
        if tty_fd is not None:
            os.close(tty_fd)
        log.close()


def main():
    if len(sys.argv) > 1 and sys.argv[1] == '--child':
        child(Path(sys.argv[2]), Path(sys.argv[3]), bool(int(sys.argv[4])))
        return
    parser = argparse.ArgumentParser()
    parser.add_argument('--script', type=Path, default=Path(__file__).with_name('hobbyos-serial.py'))
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    script = args.script.resolve()
    # local sockets require a short path even when evidence lives in backups/.
    with tempfile.TemporaryDirectory(prefix='hobbyos-bridge-') as short:
        link = Path(short)/'out'
        link.symlink_to(args.output.resolve(), target_is_directory=True)
        results = [run(script, link/name, fragmented)
                   for name, fragmented in [('fragmented', True), ('tail', False)]]
        results.append(run_eof_backpressure(script, link/'eof-backpressure'))
    receipt = dict(status='PASS', script=str(script),
                   script_sha256=hashlib.sha256(script.read_bytes()).hexdigest(), cases=results)
    (args.output/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(json.dumps(receipt))


if __name__ == '__main__':
    main()
