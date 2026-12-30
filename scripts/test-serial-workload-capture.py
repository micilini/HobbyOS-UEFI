#!/usr/bin/env python3
"""W1 finite controller on private PTYs with actual picocom; no guest credit."""
import argparse
import copy
import json
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import time
from unittest.mock import patch
from serial_workload_control import COMMANDS, Live, crc, envelope

ROOT = Path(__file__).resolve().parents[1]
SOURCE, SID = '1111222233334444', 'aaaabbbbccccdddd'
FEATURES = f'{SOURCE} 03f8 41 7 24'


def record(body):
    raw = body.encode()
    return b'\r\n' + raw + b' ' + crc(raw).encode() + b'\r\n'


def footer(body, payload):
    raw = body.encode()
    return (b'\r\n' + raw + b' ' + crc(raw).encode() +
            f' bytes={len(payload)} crc={crc(payload)}\r\n'.encode())


def wait_ready(out, child):
    deadline = time.monotonic() + 15
    while not (out / 'ready.json').exists() and child.poll() is None and time.monotonic() < deadline:
        time.sleep(.02)
    assert (out / 'ready.json').exists(), child.poll()


def read_request(master):
    deadline, request = time.monotonic() + 10, bytearray()
    while not request.endswith(b'\r'):
        assert time.monotonic() < deadline, 'missing request'
        if select.select([master], [], [], .02)[0]:
            request.extend(os.read(master, 1024))
    assert len(request) == 65
    fields = request[:-1].decode().split(' ')
    assert len(fields) == 5 and fields[0] == '@W1'
    assert crc(request[:-1].rsplit(b' ', 1)[0]) == fields[4]
    return bytes(request), fields


def exchange(output, damage=False, physical_prefix=False, hold=False, transport_profile='legacy', grub=False):
    master, slave = pty.openpty()
    tty = os.ttyname(slave)
    name = 'physical-prefix' if physical_prefix else 'damaged' if damage else 'complete'
    if transport_profile != 'legacy':
        name += '-' + transport_profile + ('-grub' if grub else '') + ('-damaged' if damage else '')
    out = output / (('held-' if hold else '') + name)
    argv = [sys.executable, '-B', str(ROOT / 'scripts/capture-serial-proof.py'),
            '--tty', tty, '--by-path', tty, '--rdev', str(os.stat(tty).st_rdev),
            '--output', str(out), '--source-id', SOURCE, '--workload-cpus', '24',
            '--workload-environment', 'physical' if physical_prefix else 'qemu']
    if transport_profile != 'legacy':
        argv += ['--workload-transport-profile', transport_profile]
    if grub:
        argv += ['--grub-role','current','--grub-menu-id','5555666677778888','--grub-resume']
    if hold:
        argv.append('--hold-after-workloads')
    tx = bytearray()
    with (output / (out.name + '.process.log')).open('xb') as log:
        child = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        try:
            wait_ready(out, child)
            grub_tx = b''
            if grub:
                def command():
                    data=bytearray();deadline=time.monotonic()+10
                    while not data.endswith(b'\r'):
                        assert time.monotonic()<deadline and child.poll() is None
                        if select.select([master],[],[],.02)[0]:data.extend(os.read(master,1024))
                    return bytes(data)
                first=command();assert first==b'c\x15\r';os.write(master,b'grub> ')
                query=command();nonce=query.decode().split()[2]
                assert query==f'echo HOBBYOS_GRUB_SESSION {nonce} $hobbyos_menu_id\r'.encode()
                os.write(master,f'HOBBYOS_GRUB_SESSION {nonce} 5555666677778888\r\ngrub> '.encode())
                boot_command=command();assert boot_command==f'hobbyos_current {nonce}\r'.encode()
                os.write(master,f'HOBBYOS_GRUB_BOOT {nonce} current {SOURCE}\r\n'.encode())
                grub_tx=first+query+boot_command
            if physical_prefix:
                os.write(master, b'\0\0')
                time.sleep(.1)
            boot = (b'[BOOT][SHELL_READY] PASS\r\n[BOOT][RUNTIME_READY] PASS cpus=24/24\r\n'
                    b'[BOOT][TEST_READY] PASS autorun=0 selftests=0\r\n' +
                    record(f'@W1 B {SID} {FEATURES} 1 0'))
            os.write(master, boot)
            for index, sequence in enumerate((0, 1, 2, 3, 0)):
                request, fields = read_request(master)
                tx.extend(request)
                _, nonce, session, seq, checksum = fields
                assert int(seq) == sequence and session == ('0' * 16 if index == 0 else SID)
                correlation = f'{SID} {nonce} {checksum} {seq}'
                if index == 0:
                    response = record(f'@W1 H {correlation} {FEATURES} 1 0 {len(tx)} 0 0')
                elif index == 4:
                    response = record(f'@W1 S {correlation} {FEATURES} 4 3 {len(tx)} 0 0')
                else:
                    payload = (f'[SYNTHETIC_W1] sequence={seq}\r\n'.encode() * 2048)
                    body = b'X' + payload[1:] if damage else payload
                    response = (record(f'@W1 A {correlation} {COMMANDS[sequence - 1]}') + body +
                                footer(f'@W1 E {correlation} 0 1', payload))
                # Exercise fragmented records and arbitrary line boundaries.
                at = 0
                while at < len(response):
                    at += os.write(master, response[at:at + 137])
                if damage and index == 1:
                    break
            if hold and not damage:
                # Outlive the ordinary completion grace, then retain fresh tail
                # bytes and stop through the existing PID-correlated request.
                time.sleep(.7)
                assert child.poll() is None, 'held collection exited at W1 completion'
                tail = b'[SYNTHETIC_LOCAL_CONSOLE_TAIL]\r\n'
                os.write(master, tail)
                deadline = time.monotonic() + 5
                while tail not in (out / 'boot.log').read_bytes():
                    assert child.poll() is None and time.monotonic() < deadline
                    time.sleep(.02)
                ready = json.loads((out / 'ready.json').read_text())
                (out / 'request-stop').write_text(str(ready['picocom']) + '\n')
            assert child.wait(timeout=15) == int(damage)
            assert (out / 'tx.bin').read_bytes() == grub_tx+tx
            end = json.loads((out / 'exit.json').read_text())
            receipt = json.loads((out / 'control.json').read_text())
            if damage:
                assert 'WORKLOAD_LIVE_STREAM' in end['failure'], end
                assert receipt['stage'] == 'WORKLOAD' and len(receipt['requests']) == 2
            else:
                assert end['failure'] is None and receipt['stage'] == 'DONE'
                assert envelope((out / 'boot.log').read_bytes(), SOURCE, 24, receipt['requests']) == receipt['result']
                assert all(r['tx_end_ns'] - r['tx_start_ns'] >=
                           (len(bytes.fromhex(r['tx_hex'])) - 1) * 2000000 for r in receipt['requests'])
            expected = [720, 600, 1800] if transport_profile != 'legacy' else [720,300,450] if physical_prefix else [180,180,180]
            assert receipt['transport_seconds'] == expected
            if transport_profile == 'legacy':
                assert 'transport_profile' not in receipt
            else:
                assert receipt['transport_profile'] == transport_profile
            if physical_prefix and not grub:
                assert (out / 'boot.log').read_bytes().startswith(b'\0\0')
        finally:
            if child.poll() is None:
                child.terminate()
                child.wait(timeout=15)
            os.close(master)
            os.close(slave)
    print(out.name, 'PASS', flush=True)
    return out


def refusals(out):
    raw = (out / 'boot.log').read_bytes()
    requests = json.loads((out / 'control.json').read_text())['requests']
    rejected = []

    def reject(name, data=raw, receipts=requests, source=SOURCE, cpus=24):
        try:
            envelope(data, source, cpus, receipts)
        except (ValueError, UnicodeError, KeyError, TypeError, IndexError):
            rejected.append(name)
        else:
            raise AssertionError('accepted invalid evidence: ' + name)

    reject('source', source='1' * 16)
    reject('population', cpus=4)
    reject('missing-boot', data=raw[raw.index(b'@W1 H '):])
    reject('truncated-stream', data=raw[:raw.index(b'@W1 E ')])
    reject('missing-receipt', receipts=requests[:-1])
    for name, field, value in [('early-send', 'rx_offset', 0), ('wrong-wire', 'tx_hex', '00'),
                               ('missing-send', 'tx_start_ns', 0), ('wrong-seq', 'sequence', 3),
                               ('wrong-session', 'session', '0' * 16), ('nonce-reuse', 'nonce', requests[0]['nonce'])]:
        changed = copy.deepcopy(requests)
        changed[1][field] = value
        reject(name, receipts=changed)
    end_start = raw.rindex(b'@W1 S ')
    end = raw[end_start:].split(b'\r\n', 1)[0]
    fields = end.rsplit(b' ', 1)[0].decode().split(' ')
    for name, index, value in [('owner', 8, '42'), ('lifecycle', 9, '8'), ('dispatch-count', 12, '2'),
                               ('receive-count', 13, '1'), ('refusals', 14, '1'), ('stopped', 15, '1')]:
        changed = list(fields)
        changed[index] = value
        reject(name, data=raw[:end_start - 2] + record(' '.join(changed)))
    controller = Live(SOURCE, 24, 'qemu')
    controller.deadline = 0
    try:
        controller.check()
    except ValueError as error:
        assert str(error) == 'WORKLOAD_TIMEOUT_BOOT'
        rejected.append('finite-boot-timeout')
    else:
        raise AssertionError('timeout not enforced')
    return rejected


def boot_deadline(controller_type=Live):
    # Only the external clock is substituted. Exercise the actual controller's
    # retention, first meaningful input and unchanged expiry/no-reset boundary.
    now = [100.0]
    with patch('time.monotonic', side_effect=lambda: now[0]):
        controller = controller_type(SOURCE, 24, 'physical')
        controller.feed(b'\0')
        assert controller.deadline is None and controller.raw == b'\0'
        now[0] += 600
        controller.feed(b'\0')
        controller.check()
        assert controller.deadline is None and controller.raw == b'\0\0'
        controller.feed(b'[BOOT] starting\r\n')
        assert controller.deadline == 940.0
        now[0] = 939.0
        controller.feed(b'\0')
        controller.check()
        assert controller.deadline == 940.0
        now[0] = 940.0
        try:
            controller.check()
        except ValueError as error:
            assert str(error) == 'WORKLOAD_TIMEOUT_BOOT'
        else:
            raise AssertionError('meaningful boot deadline extended')
    return 'PASS_IDLE_NUL_RETAINED_AND_FIXED_MEANINGFUL_BOOT_DEADLINE'


def delivery_deadlines():
    cases=0
    now=[100.0]
    with patch('time.monotonic',side_effect=lambda:now[0]):
        for environment,profile,budgets in [('qemu','legacy',(180,180,180)),
                                            ('physical','legacy',(720,300,450)),
                                            ('physical','uart-115200-v2',(720,600,1800))]:
            for seq,budget in enumerate(budgets,1):
                now[0]=100.0
                live=Live(SOURCE,24,environment,profile)
                live.info=dict(session=SID);live.begin(seq,'ACK');live.sent=len(live.tx)
                nonce=live.requests[-1]['nonce'];checksum=live.tx[-9:-1].decode()
                live.feed(record(f'@W1 A {SID} {nonce} {checksum} {seq} {COMMANDS[seq-1]}'))
                assert live.deadline==100+budget
                now[0]=100+budget-1;live.feed(b'[SYNTHETIC_PROGRESS]\r\n');live.check()
                assert live.deadline==100+budget  # Progress cannot extend the fixed ceiling.
                now[0]=100+budget
                try:live.check()
                except ValueError as error:assert str(error)=='WORKLOAD_TIMEOUT_WORKLOAD'
                else:raise AssertionError('delivery deadline extended')
                cases+=1
        # A complete stream after the old ceiling may pass only the explicit
        # new profile; it still requires the original checksum and handler status.
        for seq,elapsed in [(2,350),(3,700)]:
            now[0]=100
            live=Live(SOURCE,24,'physical','uart-115200-v2')
            live.info=dict(session=SID);live.begin(seq,'ACK');live.sent=len(live.tx)
            nonce=live.requests[-1]['nonce'];checksum=live.tx[-9:-1].decode()
            correlation=f'{SID} {nonce} {checksum} {seq}'
            live.feed(record(f'@W1 A {correlation} {COMMANDS[seq-1]}'))
            now[0]+=elapsed;live.check()
            payload=b'[SYNTHETIC_LATE_DELIVERY]\r\n'
            live.feed(payload+footer(f'@W1 E {correlation} 0 1',payload))
            assert live.stage==('ACK' if seq==2 else 'STATS')
            cases+=1
    for environment,profile in [('qemu','uart-115200-v2'),('physical','unknown')]:
        try:Live(SOURCE,24,environment,profile)
        except ValueError:pass
        else:raise AssertionError('invalid delivery profile accepted')
    return dict(fixed_deadline_cases=9,late_complete_streams=2,invalid_profiles=2)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)
    complete = exchange(args.output)
    exchange(args.output, damage=True)
    exchange(args.output, physical_prefix=True)
    exchange(args.output, hold=True)
    exchange(args.output, damage=True, hold=True)
    exchange(args.output, physical_prefix=True, transport_profile='uart-115200-v2')
    exchange(args.output, physical_prefix=True, transport_profile='uart-115200-v2', grub=True)
    exchange(args.output, physical_prefix=True, transport_profile='uart-115200-v2', grub=True, damage=True)
    negatives = refusals(complete)
    result = dict(status='PASS_PRIVATE_PTY_AND_W1_REPLAY', rejected=negatives,
                  physical_boot_deadline=boot_deadline(), delivery_deadlines=delivery_deadlines(),
                  authority='Synthetic peer with real picocom; no workload, timing or physical credit')
    (args.output / 'receipt.json').write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result), flush=True)
