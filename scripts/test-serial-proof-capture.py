#!/usr/bin/env python3
"""Private PTY, actual picocom, reserved logs and synthetic H2 peer."""
import argparse
import copy
import errno
import importlib.util
import json
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import time
import threading

from serial_proof_control import envelope
from serial_session import crc

ROOT = Path(__file__).resolve().parents[1]
SOURCE, PROOF, SID = '1111222233334444', '5555666677778888', 'aaaabbbbccccdddd'
FEATURES = f'{SOURCE} 03f8 1 255 128 query,stats,crc32'


def record(body):
    raw = body.encode()
    return raw+b' '+crc(raw).encode()+b'\r\n'


def wait(check, process, timeout=10):
    deadline = time.monotonic()+timeout
    while not check() and process.poll() is None and time.monotonic() < deadline:
        time.sleep(.01)
    assert check(), ('condition missing', process.poll())


def exchange(output, damage=False):
    master, slave = pty.openpty()
    tty = os.ttyname(slave)
    dest = output/('damaged' if damage else 'complete')
    argv = [sys.executable, '-B', str(ROOT/'scripts/capture-serial-proof.py'), '--tty', tty,
            '--by-path', tty, '--rdev', str(os.stat(tty).st_rdev), '--output', str(dest),
            '--source-id', SOURCE, '--proof-id', PROOF]
    with (output/(dest.name+'.process.log')).open('xb') as log:
        child = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        try:
            wait(lambda:(dest/'ready.json').exists(), child)
            assert not select.select([master], [], [], .05)[0]
            pid = json.loads((dest/'pid.json').read_text())
            assert all((dest/name).stat().st_blocks*512 >= size
                       for name,size in pid['reservations'].items())
            boot = (b'[BOOT][RUNTIME_READY] PASS\r\n[BOOT][TEST_READY] PASS autorun=0 selftests=0\r\n'
                    b'[SERIAL] ready io=03f8 115200 8N1\r\n'+
                    record(f'@H2 B {SID} {FEATURES}')+b'hobby> ')
            os.write(master, boot)
            tx = bytearray()
            total = 0
            for index in range(1 if damage else 3):
                deadline = time.monotonic()+10
                request = bytearray()
                while not request.endswith(b'\r'):
                    assert time.monotonic() < deadline
                    if select.select([master], [], [], .05)[0]:
                        request.extend(os.read(master, 1024))
                tx.extend(request)
                total += len(request)
                fields = request[:-1].decode().split(' ')
                assert len(fields) == 7 and crc(request[:-1].rsplit(b' ',1)[0]) == fields[-1]
                _, nonce, session, seq, length, payload, checksum = fields
                command = bytes.fromhex(payload).decode()
                assert int(length) == len(command)
                reply = f'{SID} {nonce} {checksum} {seq}'
                if index == 0:
                    assert session == '0'*16 and command == '?'
                    if damage:
                        reply = reply.replace(nonce, '0'*32)
                    os.write(master, b'\r\n'+record(f'@H2 H {reply} {FEATURES}'))
                elif index == 1:
                    assert session == SID and command == 'irqlatency reference' and seq == '1'
                    proof = (record(f'@H2 A {reply}')+
                             record(f'@H2 Q {reply} H2_PROOF_CONTROL_V1 {PROOF} 42 7 9')+
                             b'[PHYSICAL_LATENCY][BEGIN] version=6 synthetic=1\n'+
                             b'[PHYSICAL_LATENCY][END] version=6 synthetic=1\n'+
                             record(f'@H2 E {reply} 1 0 0 00000000 0 1'))
                    os.write(master, b'\r\n'+proof)
                else:
                    assert session == SID and command == '#' and seq == '0'
                    os.write(master, b'\r\n'+record(f'@H2 S {reply} {total} 0 0 0 1 0'))
            assert child.wait(timeout=10) == int(damage)
            assert (dest/'tx.bin').read_bytes() == tx
            exit_row = json.loads((dest/'exit.json').read_text())
            if damage:
                assert 'PROOF_LIVE_CORRELATION' in exit_row['failure']
                assert json.loads((dest/'control.json').read_text())['stage'] == 'HELLO'
            else:
                assert exit_row['failure'] is None
                result = json.loads((dest/'control.json').read_text())
                assert result['result']['handler'] == 1 and result['stage'] == 'DONE'
                assert envelope((dest/'boot.log').read_bytes(), PROOF, result['requests']) == result['result']
                assert all(r['tx_end_ns']-r['tx_start_ns'] >=
                           (len(bytes.fromhex(r['tx_hex']))-1)*2000000 for r in result['requests'])
                events = [json.loads(l) for l in (dest/'events.jsonl').read_text().splitlines()]
                assert sum(r.get('length',0) for r in events if r.get('direction')=='TX') == len(tx)
            for name in ('boot.log','terminal.bin','events.jsonl','tx.bin'):
                assert (dest/name).stat().st_blocks*512 < 2*1024*1024
        finally:
            if child.poll() is None:
                child.terminate()
                child.wait(timeout=10)
            os.close(master)
            os.close(slave)
    print(dest.name, 'PASS', flush=True)
    return dest


def negative_envelopes(dest):
    data = (dest/'boot.log').read_bytes()
    requests = json.loads((dest/'control.json').read_text())['requests']
    tests = {}
    def reject(name, raw=data, tx=requests, ident=PROOF):
        try:
            envelope(raw, ident, tx)
        except (ValueError, KeyError, IndexError):
            tests[name] = 'REJECTED'
            return
        raise AssertionError(name)
    reject('missing-tx', tx=[])
    reject('wrong-proof', ident='0123456789abcdef')
    for kind in ('B','H','A','Q','E','S'):
        line = next(l for l in data.splitlines(keepends=True) if l.startswith(('@H2 '+kind+' ').encode()))
        reject('missing-'+kind, data.replace(line,b''))
        reject('duplicate-'+kind, data.replace(line,line+line))
        reject('crc-'+kind, data.replace(line,line[:-3]+(b'1' if line[-3:-2]==b'0' else b'0')+b'\r\n'))
    for index in range(3):
        bad = copy.deepcopy(requests)
        bad[index]['rx_offset'] = len(data)
        reject('stale-offset-'+str(index), tx=bad)
        bad = copy.deepcopy(requests)
        bad[index]['nonce'] = '0'*32
        reject('nonce-'+str(index), tx=bad)
        bad = copy.deepcopy(requests)
        bad[index]['tx_hex'] = '00'
        reject('tx-'+str(index), tx=bad)
    reject('truncated', data[:-5])
    reject('control-in-proof', data.replace(b'[PHYSICAL_LATENCY][END]',
           next(l for l in data.splitlines(keepends=True) if l.startswith(b'@H2 H '))+b'[PHYSICAL_LATENCY][END]'))
    reject('panic', data+b'[PANIC]\n')
    (dest.parent/'envelope-negatives.json').write_text(json.dumps(tests,indent=2)+'\n')
    print('envelope negatives',len(tests),'PASS',flush=True)


def failed_reservation(output):
    spec = importlib.util.spec_from_file_location('capture', ROOT/'scripts/capture-serial-proof.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    master, slave = pty.openpty()
    tty = os.ttyname(slave)
    def refuse(*_args, **_kwargs):
        raise OSError(errno.ENOSPC, 'controlled reservation refusal')
    module.reserve = refuse
    args = argparse.Namespace(tty=tty, by_path=tty, rdev=os.stat(tty).st_rdev,
                              output=output/'reservation-refused')
    try:
        module.capture(args)
    except OSError as exc:
        assert exc.errno == errno.ENOSPC
    else:
        raise AssertionError('reservation failure accepted')
    assert not (args.output/'pid.json').exists() and not select.select([master],[],[],.05)[0]
    os.close(master);os.close(slave)
    print('reservation refusal PASS',flush=True)


def failed_cleanup(output):
    master, slave = pty.openpty()
    tty = os.ttyname(slave)
    dest = output/'write-failed'
    wrapper = output/'inject-storage-failure.py'
    wrapper.write_text('''import importlib.util,os,errno,sys
from pathlib import Path
sys.path.insert(0,sys.argv[1]+"/scripts")
spec=importlib.util.spec_from_file_location("capture",sys.argv[1]+"/scripts/capture-serial-proof.py")
m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
original_reserve=m.reserve;original_write=os.write;original_sync=os.fsync
target=None;failed=False
def reserve(path,size,keep_size=True):
 global target
 fd=original_reserve(path,size,keep_size)
 if path.name=="events.jsonl":target=fd
 return fd
def write(fd,raw):
 global failed
 if fd==target and b'"direction": "RX"' in raw:
  failed=True;raise OSError(errno.ENOSPC,"controlled event write failure")
 return original_write(fd,raw)
def sync(fd):
 if failed and fd==target:raise OSError(errno.ENOSPC,"controlled cleanup failure")
 return original_sync(fd)
m.reserve=reserve;os.write=write;os.fsync=sync
from argparse import Namespace
a=Namespace(tty=sys.argv[2],by_path=sys.argv[2],rdev=os.stat(sys.argv[2]).st_rdev,
 output=Path(sys.argv[3]),source_id=None,proof_id=None,unit="private-failure-test")
raise SystemExit(m.capture(a))
''')
    with (output/'write-failed.process.log').open('xb') as log:
        child = subprocess.Popen([sys.executable,'-B',str(wrapper),str(ROOT),tty,str(dest)],
                                 stdout=log,stderr=subprocess.STDOUT)
        try:
            wait(lambda:(dest/'ready.json').exists(),child)
            os.write(master,b'preserve original\x00\r\n')
            assert child.wait(timeout=10)==1
            row=json.loads((dest/'exit.json').read_text())
            assert 'controlled event write failure' in row['failure']
            assert any('controlled cleanup failure' in x for x in row['cleanup_failures'])
            assert (dest/'boot.log').read_bytes()==b'preserve original\x00\r\n'
            assert json.loads((dest/'failure.json').read_text())['cause']==row['failure']
        finally:
            if child.poll() is None:
                child.terminate();child.wait(timeout=10)
            os.close(master);os.close(slave)
    print('first failure preserved across cleanup failure PASS',flush=True)


def paced_rx(output):
    master, slave = pty.openpty()
    tty = os.ttyname(slave)
    dest = output/'small-rx-appends'
    argv = [sys.executable,'-B',str(ROOT/'scripts/capture-serial-proof.py'),'--tty',tty,
            '--by-path',tty,'--rdev',str(os.stat(tty).st_rdev),'--output',str(dest)]
    with (output/'small-rx-appends.process.log').open('xb') as log:
        child=subprocess.Popen(argv,stdout=log,stderr=subprocess.STDOUT)
        try:
            wait(lambda:(dest/'ready.json').exists(),child)
            payload=bytes(range(256))*16
            def writer():
                for byte in payload:
                    assert os.write(master,bytes([byte]))==1
                    time.sleep(.0001)
            thread=threading.Thread(target=writer);thread.start();thread.join(timeout=5)
            assert not thread.is_alive()
            wait(lambda:(dest/'boot.log').stat().st_size==len(payload),child)
            time.sleep(.05)
            pid=json.loads((dest/'pid.json').read_text())['picocom']
            (dest/'request-stop').write_text(str(pid))
            assert child.wait(timeout=10)==0
            assert (dest/'boot.log').read_bytes()==payload
            assert payload in (dest/'terminal.bin').read_bytes()
            assert not select.select([master],[],[],.05)[0]
            events=[json.loads(l) for l in (dest/'events.jsonl').read_text().splitlines()]
            rx=[r for r in events if r.get('direction')=='RX']
            assert len(rx)>2 and sum(r['length'] for r in rx)==len(payload)
            assert all(b['mono_ns']-a['mono_ns']>=18000000 for a,b in zip(rx,rx[1:]))
            assert len(rx)<len(payload)//16
        finally:
            if child.poll() is None:child.terminate();child.wait(timeout=10)
            os.close(master);os.close(slave)
    print('bounded observation rate with thousands of real RX writes PASS',flush=True)


def burst_rx(output):
    """Terminal drainage must progress independently of observation grouping."""
    master, slave = pty.openpty()
    os.set_blocking(master, False)
    tty = os.ttyname(slave)
    dest = output/'burst'
    payload = bytes(range(256))*4096
    argv = [sys.executable, '-B', str(ROOT/'scripts/capture-serial-proof.py'),
            '--tty', tty, '--by-path', tty, '--rdev', str(os.stat(tty).st_rdev),
            '--output', str(dest)]
    with (output/'burst.process.log').open('xb') as log:
        child = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        try:
            wait(lambda:(dest/'ready.json').exists(), child)
            start = time.monotonic()
            deadline = start+1.0
            sent = 0
            while sent < len(payload) and time.monotonic() < deadline:
                if not select.select([], [master], [], .01)[1]:
                    continue
                try:
                    sent += os.write(master, payload[sent:sent+32768])
                except BlockingIOError:
                    pass
            elapsed = time.monotonic()-start
            (output/'burst-result.json').write_text(json.dumps(dict(
                sent=sent, required=len(payload), elapsed_seconds=elapsed,
                limit_seconds=1.0))+'\n')
            assert sent == len(payload) and elapsed < 1.0, ('PTY backpressure', sent, elapsed)
            wait(lambda:(dest/'boot.log').stat().st_size==len(payload), child)
            pid=json.loads((dest/'pid.json').read_text())['picocom']
            (dest/'request-stop').write_text(str(pid))
            assert child.wait(timeout=10)==0
            assert (dest/'boot.log').read_bytes()==payload
            terminal=(dest/'terminal.bin').read_bytes()
            assert payload in terminal
            events=[json.loads(l) for l in (dest/'events.jsonl').read_text().splitlines()]
            rows=[r for r in events if r.get('direction')=='PTY']
            offset=0
            for row in rows:
                assert row['offset']==offset
                offset+=row['length']
            assert offset==len(terminal) and len(rows)<64
        finally:
            if child.poll() is None:
                child.terminate();child.wait(timeout=10)
            os.close(master);os.close(slave)
    print('burst RX exact bytes and grouped terminal observations PASS',flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    out = parser.parse_args().output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    negative_envelopes(exchange(out))
    exchange(out, damage=True)
    failed_reservation(out)
    failed_cleanup(out)
    paced_rx(out)
    burst_rx(out)
    (out/'receipt.json').write_text(json.dumps(dict(status='PASS', peer='synthetic; no measurement authority'))+'\n')
