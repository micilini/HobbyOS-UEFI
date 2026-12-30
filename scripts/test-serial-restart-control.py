#!/usr/bin/env python3
"""Synthetic retained W1 transport and terminal restart correlation controls."""
import argparse
import copy
import hashlib
import json
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import time
from unittest.mock import patch
from serial_restart_control import Live
from serial_workload_control import crc


def record(text):
    head=text.encode();return b'\r\n'+head+b' '+crc(head).encode()+b'\r\n'


def manual_capture(out, previous, proof_path, source, identity, session, token):
    master, slave = pty.openpty()
    tty = os.ttyname(slave)
    capture = out / 'manual-picocom'
    argv = [sys.executable, '-B', str(Path(__file__).with_name('capture-serial-proof.py')),
            '--tty', tty, '--by-path', tty, '--rdev', str(os.stat(tty).st_rdev),
            '--output', str(capture), '--source-id', source, '--grub-menu-id', identity,
            '--restart-from', str(previous), '--restart-replay', str(proof_path), '--restart-manual-menu']
    with (out / 'manual-picocom-process.log').open('xb') as log:
        child = subprocess.Popen(argv, stdout=log, stderr=subprocess.STDOUT)
        try:
            until = time.monotonic() + 15
            while not (capture / 'ready.json').exists():
                assert child.poll() is None and time.monotonic() < until
                time.sleep(.02)
            request = bytearray()
            while not request.endswith(b'\r'):
                assert child.poll() is None and time.monotonic() < until
                if select.select([master], [], [], .02)[0]:
                    request.extend(os.read(master, 1024))
            head, checksum = bytes(request).rstrip(b'\r').rsplit(b' ', 1)
            assert crc(head).encode() == checksum
            fields = head.decode().split()
            assert fields[0] == '@R1' and fields[2:] == [session, token]
            response = record(f'@R1 A {session} {fields[1]} {checksum.decode()}')
            sent_at = time.monotonic()
            os.write(master, response)
            assert child.wait(timeout=10) == 0
            assert time.monotonic() - sent_at >= 2
            end = json.loads((capture / 'exit.json').read_text())
            control = json.loads((capture / 'control.json').read_text())
            assert end['failure'] is None and not end['cleanup_failures']
            assert control['stage'] == 'DONE' and control['profile'] == 'R1_TERMINAL_RESET_ACK_OPERATOR_MENU'
            assert not control['menu_return_observed'] and control['next_boot_requires_operator']
            assert (capture / 'boot.log').read_bytes() == response
            assert (capture / 'tx.bin').read_bytes() == request
        finally:
            if child.poll() is None:
                child.terminate()
                child.wait(timeout=15)
            os.close(master)
            os.close(slave)


def run(args):
    out=args.output.resolve();out.mkdir(parents=True,exist_ok=False)
    previous=out/'synthetic-previous';previous.mkdir()
    control=json.loads((args.fixture/'control.json').read_text());end=json.loads((args.fixture/'exit.json').read_text())
    source=control['source_id'];session=control['result']['session'];token=control['requests'][-1]['nonce']
    raw=(args.fixture/'boot.log').read_bytes()+record(f'@R1 B {session} {token} {source}')
    end['bytes']=len(raw)
    (previous/'boot.log').write_bytes(raw)
    (previous/'exit.json').write_text(json.dumps(end))
    (previous/'control.json').write_text(json.dumps(control))
    proof=dict(status='PASS_CURRENT_THREE_WORKLOADS_AND_REPLAY',source_id=source,
        serial_sha256=hashlib.sha256(raw).hexdigest(),serial_bytes=len(raw),
        workloads=[dict(functional_status='PASS',coverage_status='PASS') for _ in range(3)],
        authority='Synthetic test receipt; never a workload acceptance result')
    proof_path=out/'synthetic-replay.json';proof_path.write_text(json.dumps(proof))
    identity='9999aaaabbbbcccc';now=[100.]
    def make(manual=False):return Live(previous,proof_path,source,identity,manual)
    def send(live):
        sent=bytearray()
        while live.sent<len(live.tx):
            live.transmit(lambda data:sent.extend(data) or len(data));now[0]+=.01
        assert bytes(sent)==live.tx and live.start_ns>0 and live.end_ns>live.start_ns
    def ack(live):return record(f'@R1 A {session} {live.nonce} {live.tx[-9:-1].decode()}')
    marker=('HOBBYOS_GRUB_READY_'+identity+'\r\n').encode()
    refused=[]
    with patch('time.monotonic',side_effect=lambda:now[0]),patch('time.monotonic_ns',side_effect=lambda:int(now[0]*10**9)):
        l=make();send(l)
        for byte in ack(l)+marker:l.feed(bytes([byte]))
        assert l.stage=='DONE';l.check()
        l=make(True);send(l)
        for byte in ack(l):l.feed(bytes([byte]))
        l.check();assert l.stage=='MANUAL_MENU_WAIT'
        now[0]+=1.9;l.check();assert l.stage=='MANUAL_MENU_WAIT'
        now[0]+=.2;l.check();assert l.stage=='DONE'
        manual_receipt=l.receipt()
        assert manual_receipt['profile']=='R1_TERMINAL_RESET_ACK_OPERATOR_MENU'
        assert manual_receipt['next_boot_requires_operator'] and not manual_receipt['menu_return_observed']
        for acknowledged in (False,True):
            l=make(True);send(l)
            if acknowledged:l.feed(ack(l))
            try:
                if acknowledged:l.feed(b'\r\n[R1] FAIL drain\r\n')
                else:now[0]+=16;l.check()
            except ValueError:refused.append('manual-terminal-failure' if acknowledged else 'manual-ack-timeout')
            else:raise AssertionError('manual failure accepted')
        for name,modify in [
            ('wrong-ack-session',lambda l:ack(l).replace(session.encode(),b'0'*16)),
            ('wrong-menu',lambda l:ack(l)+marker.replace(identity.encode(),b'0'*16)),
            ('missing-ack',lambda l:marker),
            ('menu-before-ack',lambda l:marker+ack(l)),
            ('repeated-ack',lambda l:ack(l)+ack(l)),
        ]:
            l=make();send(l)
            try:l.feed(modify(l))
            except ValueError:refused.append(name)
            else:raise AssertionError(name+' accepted')
        for acknowledged in [False,True]:
            l=make();send(l)
            if acknowledged:l.feed(ack(l))
            now[0]+=241
            try:l.check()
            except ValueError:refused.append('boot-timeout' if acknowledged else 'ack-timeout')
            else:raise AssertionError('extended reset deadline')
        for key,value in [('status','FAIL'),('serial_sha256','0'*64),('serial_bytes',len(raw)-1),('source_id','0'*16)]:
            changed=dict(proof);changed[key]=value;proof_path.write_text(json.dumps(changed))
            try:make()
            except ValueError:refused.append('prior-'+key)
            else:raise AssertionError(key+' accepted')
        changed=copy.deepcopy(proof);changed['workloads'][0]['coverage_status']='FAIL';proof_path.write_text(json.dumps(changed))
        try:make()
        except ValueError:refused.append('prior-coverage')
        else:raise AssertionError('failed coverage accepted')
        proof_path.write_text(json.dumps(proof))
    manual_capture(out,previous,proof_path,source,identity,session,token)
    (out/'receipt.json').write_text(json.dumps(dict(status='PASS',fragmented_ack_and_grub=True,
        manual_ack_without_menu_credit=True,
        actual_picocom_manual_ack=True,
        refused=refused,authority='Synthetic protocol controls; no guest or physical reset credit'),indent=2)+'\n')
    print('RESTART_CONTROL_HOST PASS',len(refused),'refusals',flush=True)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--fixture',type=Path,required=True);p.add_argument('--output',type=Path,required=True)
    run(p.parse_args())
