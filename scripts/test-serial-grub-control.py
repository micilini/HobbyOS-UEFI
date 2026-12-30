#!/usr/bin/env python3
"""GRUB correlation and physical-temperature boundaries, plus actual picocom."""
import argparse
import json
import os
from pathlib import Path
import pty
import select
import subprocess
import sys
import time
from unittest.mock import patch
from serial_grub_control import Live, package_temperature

ROOT = Path(__file__).resolve().parents[1]
SOURCE, MENU = '1111222233334444', '5555666677778888'


def logic():
    now = [100.0]
    def advance(seconds=.01): now[0] += seconds
    def drain(live):
        out = bytearray()
        def write(data): out.extend(data); return len(data)
        advance(.4)
        for _ in range(512):
            live.transmit(write); advance()
            if live.sent == len(live.tx): break
        return bytes(out)
    with patch('time.monotonic', side_effect=lambda: now[0]), patch('time.monotonic_ns', side_effect=lambda: int(now[0]*10**9)):
        for resume, thermal, window in [(False,False,'baseline-36-46'),(True,False,'baseline-36-46'),
                                        (False,True,'baseline-36-46'),(True,True,'grub-50-56')]:
            l = Live(SOURCE,24,'physical','production',MENU,resume,thermal,window)
            if not resume:
                advance(600); l.check()  # Human preparation is not a boot timeout.
                l.feed(b'firmware boot\r\n'); advance(90); l.check()  # Original 240-second boot bound.
                l.feed(('HOBBYOS_GRUB_READY_'+MENU+'\r\n').encode())
            assert drain(l)==b'c\x15\r'
            l.feed(b'\x1b[2J\r\ngrub> ')
            command=drain(l);assert b'$hobbyos_menu_id' in command
            l.feed(command)  # Echo of the unevaluated command cannot confirm identity.
            assert l.phase=='IDENTIFY'
            l.feed(('\r\nHOBBYOS_GRUB_SESSION '+l.nonce+' '+MENU+'\r\ngrub> ').encode())
            if thermal:
                for i in range(3):
                    advance(1);command=drain(l);assert command.startswith(b'hobbyos_temperature ')
                    status = '803c0000' if window == 'baseline-36-46' else '802f0000'
                    reply=(f'\r\nHOBBYOS_GRUB_TEMP {l.nonce[:16]}_{i} 640000 {status}\r\n').encode()
                    assert len(reply) < 80
                    for byte in reply[:-1]:
                        l.feed(bytes([byte]));assert len(l.samples)==i
                    l.feed(reply[-1:]);l.feed(b'grub> ')
                assert len(l.samples)==3 and l.in_range==3
            command=drain(l);assert command==('hobbyos_production '+l.nonce+'\r').encode()
            l.feed(('\r\nHOBBYOS_GRUB_BOOT '+l.nonce+' production '+SOURCE+'\r\n').encode())
            assert l.confirmed
            l.feed((f'[BOOT][IMAGE] schema=2 profile=production source={SOURCE} rx=0\r\n'
                    '[BOOT][RUNTIME_READY] PASS cpus=24/24\r\n[BOOT][TEST_READY] PASS autorun=0 selftests=0\r\n').encode())
            assert l.stage=='DONE';l.check()
            receipt = l.receipt()['grub']
            if window == 'baseline-36-46':
                assert 'thermal_window' not in receipt
                assert receipt['thermal_range_millidegrees_c'] == ([36000,46000] if thermal else None)
            else:
                assert receipt['thermal_window'] == window
                assert receipt['thermal_range_millidegrees_c'] == [50000,56000]
        # Inclusive endpoints, out-of-range resets and the unchanged total deadline.
        l = Live(SOURCE,24,'physical','production',MENU,True,True,'grub-50-56')
        l.phase = 'THERMAL_WAIT'; l.temperature_started = now[0]
        for i, (temp, consecutive) in enumerate([(50,1),(56,2),(49,0),(50,1),(56,2),
                                                (57,0),(50,1),(53,2),(56,3)]):
            advance(1); command=drain(l)
            assert command == f'hobbyos_temperature {l.nonce[:16]}_{i}\r'.encode()
            status = (1 << 31) | ((100-temp) << 16)
            l.feed(f'\r\nHOBBYOS_GRUB_TEMP {l.nonce[:16]}_{i} 640000 {status:x}\r\n'.encode())
            assert l.in_range == consecutive and (l.phase == 'SELECT') == (i == 8)
        l = Live(SOURCE,24,'physical','production',MENU,True,True,'grub-50-56')
        l.phase = 'THERMAL_WAIT'; l.temperature_started = now[0]
        advance(59.999); l.check(); advance(.001)
        # A recent phase transition cannot extend the whole thermal window.
        l.phase_started = now[0]
        try:l.check()
        except ValueError as error:assert str(error) == 'GRUB_THERMAL_TIMEOUT'
        else:raise AssertionError('extended thermal deadline')
        refused=0
        for body in [b'HOBBYOS_GRUB_READY_0000000000000000\r\n', b'@W1 B unconfirmed\r\n',
                     ('HOBBYOS_GRUB_READY_'+MENU+'\nHOBBYOS_GRUB_READY_'+MENU+'\n').encode()]:
            l=Live(SOURCE,24,'qemu','current',MENU)
            try:l.feed(body)
            except ValueError:refused+=1
            else:raise AssertionError('accepted bad menu')
        for target,status in [(0,0x803c0000),(100<<16,0x003c0000),(100<<16,0x803c0010),(100<<16,0x807f0000)]:
            try:package_temperature(target,status)
            except ValueError:refused+=1
            else:raise AssertionError('invalid package sensor accepted')
        l=Live(SOURCE,24,'physical','current',MENU)
        l.feed(b'boot\r\n');advance(241)
        try:l.check()
        except ValueError:refused+=1
        else:raise AssertionError('extended boot deadline')
        for environment, thermal, window in [('physical',False,'grub-50-56'),
                                              ('qemu',True,'grub-50-56'),('physical',True,'unknown')]:
            try:Live(SOURCE,24,environment,'production',MENU,False,thermal,window)
            except ValueError:refused+=1
            else:raise AssertionError('invalid thermal profile accepted')
    return dict(positive_scenarios=4,refusals=refused,thermal_boundary_samples=9,thermal_deadline_seconds=60)


def exchange(out, thermal_resume=False):
    master,slave=pty.openpty();tty=os.ttyname(slave);capture=out/'capture'
    argv=[sys.executable,'-B',str(ROOT/'scripts/capture-serial-proof.py'),'--tty',tty,'--by-path',tty,
          '--rdev',str(os.stat(tty).st_rdev),'--output',str(capture),'--source-id',SOURCE,
          '--grub-role','production','--grub-menu-id',MENU,'--workload-environment',
          'physical' if thermal_resume else 'qemu','--hold-after-grub']
    if thermal_resume:
        argv += ['--grub-resume','--grub-thermal-i9','--grub-thermal-window','grub-50-56']
    def receive(expected_end):
        data=bytearray();deadline=time.monotonic()+15
        while not data.endswith(expected_end):
            assert child.poll() is None and time.monotonic()<deadline
            if select.select([master],[],[],.02)[0]:data.extend(os.read(master,1024))
        return bytes(data)
    with (out/'process.log').open('xb') as log:
        child=subprocess.Popen(argv,stdout=log,stderr=subprocess.STDOUT)
        try:
            deadline=time.monotonic()+15
            while not (capture/'ready.json').exists():
                assert child.poll() is None and time.monotonic()<deadline
                time.sleep(.02)
            if not thermal_resume:
                os.write(master,('HOBBYOS_GRUB_READY_'+MENU+'\r\n').encode())
            first=receive(b'\r');assert first==b'c\x15\r'
            os.write(master,b'\x1b[2Jgrub> ')
            query=receive(b'\r');nonce=query.decode().split()[2]
            assert query==f'echo HOBBYOS_GRUB_SESSION {nonce} $hobbyos_menu_id\r'.encode()
            os.write(master,f'\r\nHOBBYOS_GRUB_SESSION {nonce} {MENU}\r\ngrub> '.encode())
            thermal_tx = b''
            if thermal_resume:
                for i,temp in enumerate([50,56,49,50,56,57,50,53,56]):
                    command=receive(b'\r'); thermal_tx += command
                    assert command == f'hobbyos_temperature {nonce[:16]}_{i}\r'.encode()
                    status = (1 << 31) | ((100-temp) << 16)
                    reply=f'\r\nHOBBYOS_GRUB_TEMP {nonce[:16]}_{i} 640000 {status:x}\r\n'.encode()
                    for fragment in (reply[:23],reply[23:-1],reply[-1:]):
                        os.write(master,fragment); time.sleep(.02)
            boot=receive(b'\r');assert boot==f'hobbyos_production {nonce}\r'.encode()
            os.write(master,(f'\r\nHOBBYOS_GRUB_BOOT {nonce} production {SOURCE}\r\n'
                f'[BOOT][IMAGE] schema=2 profile=production source={SOURCE} rx=0\r\n'
                '[BOOT][RUNTIME_READY] PASS cpus=24/24\r\n[BOOT][TEST_READY] PASS autorun=0 selftests=0\r\n').encode())
            time.sleep(.7);assert child.poll() is None
            ready=json.loads((capture/'ready.json').read_text());(capture/'request-stop').write_text(str(ready['picocom'])+'\n')
            assert child.wait(timeout=15)==0
            assert (capture/'tx.bin').read_bytes()==first+query+thermal_tx+boot
            result=json.loads((capture/'control.json').read_text());assert result['stage']=='DONE' and result['grub']['confirmed']
            if thermal_resume:
                assert result['grub']['resume'] and result['grub']['thermal_window']=='grub-50-56'
                assert [r['millidegrees_c'] for r in result['grub']['thermal_samples']]==[50000,56000,49000,50000,56000,57000,50000,53000,56000]
        finally:
            if child.poll() is None:child.terminate();child.wait(timeout=15)
            os.close(master);os.close(slave)


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=Path,required=True);args=p.parse_args()
    args.output.mkdir(parents=True,exist_ok=False)
    checks=logic();exchange(args.output)
    (args.output/'thermal-resume').mkdir();exchange(args.output/'thermal-resume',True)
    (args.output/'receipt.json').write_text(json.dumps(dict(status='PASS',logic=checks,actual_picocom=True,
        actual_picocom_exchanges=2, authority='Synthetic GRUB/production peers; no guest or physical credit'),indent=2)+'\n')
    print('GRUB_CONTROL_HOST PASS',flush=True)
