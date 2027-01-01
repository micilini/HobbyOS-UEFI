#!/usr/bin/env python3
"""Operate the HobbyOS lab UART or replay one recorded run."""
import argparse
import os
from pathlib import Path
import pty
import select
import sys
import termios
import time
import tty

from serial_session import (boot_hello, check_pause, LIMIT, PACE, VERSION, endpoint, operation, raw_tty,
                            read, remaining, replay, require, save)

BRIDGE_RX_OBSERVATION = .02


def initial(fd, folder, timeout):
    deadline = time.monotonic() + timeout
    raw = bytearray()
    prompt = ready = False
    try:
        while not (prompt and ready):
            if not select.select([fd], [], [], remaining(deadline))[0]:
                raise TimeoutError('NO_BOOT')
            chunk = os.read(fd,4096)
            require(chunk, 'BOOT_EOF')
            start = max(0, len(raw)-32)
            raw.extend(chunk)
            prompt = prompt or raw.find(b'hobby> ', start) >= 0
            ready = ready or raw.find(b'[BOOT][RUNTIME_READY] PASS', start) >= 0
            require(len(raw) <= LIMIT, 'BOOT_LIMIT')
        return boot_hello(raw)
    finally:
        (folder/'boot.bin').write_bytes(raw)


def wait_step(fd, root, index, timeout):
    # Firmware, kernel and keyboard logs continue on this same socket.
    # Never stop reading the UART while the harness observes another port.
    deadline = time.monotonic() + timeout
    print('WAIT',index,flush=True)
    capture = root/f'wait-{index:03}'
    data, events = bytearray(), []
    try:
        while True:
            ready = select.select([fd,0],[],[],remaining(deadline))[0]
            require(ready, 'STEP_TIMEOUT')
            if fd in ready:
                buf = os.read(fd, 8192)
                require(buf, 'STEP_DISCONNECTED')
                require(len(data)+len(buf)<=LIMIT and len(events)<131072,'STEP_LIMIT')
                events.append([time.monotonic_ns(),len(data),len(buf)])
                data.extend(buf)
            if 0 in ready:
                require(os.read(0,1)==b'\n', 'STEP_INPUT')
                check_pause(data)
                return
    finally:
        capture.with_suffix('.bin').write_bytes(data)
        save(capture.with_suffix('.json'),events)


def batch(args):
    cases = []
    if args.action=='command':
        require(args.value, 'MISSING_COMMAND')
        cases = [dict(command=args.value)]
    if args.action=='plan':
        require(args.value and Path(args.value).stat().st_size <= LIMIT, 'PLAN_LIMIT')
        cases = read(Path(args.value))
        require(isinstance(cases,list) and 0<len(cases)<128,'PLAN')
    if args.action=='stats':
        cases = [dict(command='@2#')]
    plan = [dict(command='@2?'), *cases]
    root = args.output
    root.mkdir(parents=True)
    save(root/'plan.json',plan)
    results = []
    failure = None
    try:
        with endpoint(args) as fd:
            banner = initial(fd, root, args.boot_timeout) if args.listen else None
            hello = None
            completed = 0 if banner else None
            for index,case in enumerate(plan):
                if index and args.step:
                    wait_step(fd,root,index,args.timeout or 60)
                folder = root/f'{index:03}'
                duration = args.timeout or (900 if case['command'].split()==['cpu','topology'] else 60)
                r = operation(fd,folder,case,hello,duration,completed)
                results.append(r)
                print('CASE',index,case['command'],r['status'],r['reason'],flush=True)
                require(r['status']=='PASS',r['reason'])
                if index==0:
                    hello = r['response']
                    if banner:
                        require(banner==hello,'SESSION_CHANGED')
                    print('HELLO',hello['session'],hello['build'],hello['port'],hello['next'],flush=True)
                elif r['reason']=='END':
                    completed = r['response']['completed']
                    hello = dict(hello,next=hello['next']+1)
                    if args.action=='command':
                        print((folder/'output.bin').read_bytes().decode('utf-8','replace'))
                elif r['reason']=='STATS':
                    print('STATS',r['response'],flush=True)
    except Exception as e:
        failure = str(e) or type(e).__name__
    status = 'FAIL' if failure or len(results)!=len(plan) else 'PASS'
    summary = dict(status=status,reason=failure,version=VERSION,results=results,boot=bool(args.listen),
                   stepped=args.step,
                   transport='tty' if args.tty else 'unix',port=args.tty or args.listen or args.socket)
    save(root/'summary.json',summary)
    require(status=='PASS',failure)
    replay(root)
    print('PASS',len(results),'verified transactions',flush=True)


def bridge(args):
    folder=args.output
    folder.mkdir(parents=True)
    master=slave=None
    if args.action=='bridge':
        master,slave=pty.openpty()
        raw_tty(slave)
        os.set_blocking(master, False)
        rx_in=tx_out=master
        print('PTY',os.ttyname(slave),flush=True)
    else:
        rx_in,tx_out=0,1
    old=None
    status='STOPPED'
    start=time.monotonic_ns()
    try:
        with endpoint(args) as fd, (folder/'rx.bin').open('xb') as rx, \
                (folder/'tx.bin').open('xb') as tx, (folder/'events.tsv').open('x') as events:
            if master is None and os.isatty(0):
                old=termios.tcgetattr(0)
                tty.setraw(0)
            pending,display=bytearray(),bytearray()
            disconnected=False
            deadline=time.monotonic()+args.duration
            tick=0
            rx_bytes=rx_observed=tx_bytes=0
            last_observation=time.monotonic()

            def observe_rx(force=False):
                nonlocal rx_observed,last_observation
                now=time.monotonic()
                if rx_bytes>rx_observed and (force or now-last_observation>=BRIDGE_RX_OBSERVATION):
                    # Socket fragmentation must not create one file event and
                    # flush per UART byte. The original stream is unchanged;
                    # these offsets describe grouped receive observations.
                    events.write(f'{time.monotonic_ns()} rx {rx_observed} {rx_bytes-rx_observed}\n')
                    rx.flush()
                    rx_observed=rx_bytes
                    last_observation=now

            try:
                while time.monotonic()<deadline:
                    observe_rx()
                    if disconnected and not display:
                        break
                    readable=[] if disconnected else [fd,rx_in]
                    writable=[tx_out] if display else []
                    left=min(.2,max(0,deadline-time.monotonic()))
                    if rx_bytes>rx_observed:
                        left=min(left,max(0,last_observation+BRIDGE_RX_OBSERVATION-time.monotonic()))
                    if pending:
                        if tick<=time.monotonic():
                            writable.append(fd)
                        else:
                            left=min(left,max(0,tick-time.monotonic()))
                    ins,outs,_=select.select(readable,writable,[],left)
                    if fd in ins:
                        # Drain a bounded batch before another select/PTY write.
                        # UART socket fragmentation must not impose a complete
                        # event-loop round trip on every received byte.
                        budget=65536
                        while budget:
                            try:
                                buf=os.read(fd,min(budget,65536))
                            except BlockingIOError:
                                break
                            if not buf:
                                status='DISCONNECTED'
                                disconnected=True
                                break
                            rx.write(buf)
                            rx_bytes+=len(buf)
                            display.extend(buf)
                            budget-=len(buf)
                    if rx_in in ins:
                        buf=os.read(rx_in,1024)
                        if not buf or (master is None and b'\x1d' in buf):
                            break
                        pending.extend(buf)
                    if fd in outs:
                        observe_rx(force=True)
                        sent=os.write(fd,pending[:1])
                        require(sent==1,'BRIDGE_TX')
                        events.write(f'{time.monotonic_ns()} tx {tx_bytes} 1\n')
                        tx.write(pending[:1])
                        tx.flush()
                        tx_bytes+=1
                        del pending[:1]
                        tick=time.monotonic()+PACE
                    if tx_out in outs:
                        try:
                            n=os.write(tx_out,display[:65536])
                        except BlockingIOError:
                            n=0
                        del display[:n]
                    require(len(pending)<=4096 and len(display)<=LIMIT and
                            rx_bytes+tx_bytes<=64*LIMIT,'BRIDGE_OVERFLOW')
                else:
                    raise TimeoutError('BRIDGE_TIMEOUT')
            finally:
                observe_rx(force=True)
    except KeyboardInterrupt:
        pass
    except Exception as exc:
        status='FAIL '+str(exc)
        raise
    finally:
        if old:
            termios.tcsetattr(0,termios.TCSANOW,old)
        if master is not None:
            os.close(master)
            os.close(slave)
        save(folder/'bridge.json',dict(start_ns=start,end_ns=time.monotonic_ns(),status=status,
                                       version=VERSION,transport=args.action,
                                       rx_observation_interval_ns=int(BRIDGE_RX_OBSERVATION*1e9)))


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action',choices=['hello','stats','command','plan','replay','interactive','bridge'])
    parser.add_argument('value',nargs='?',help='quoted command, plan JSON or capture directory')
    modes=parser.add_mutually_exclusive_group()
    modes.add_argument('--listen',help='bind this local socket pathname before QEMU connects')
    modes.add_argument('--socket',help='connect to a listening local socket')
    modes.add_argument('--tty',help='explicit local TTY pathname, 115200 8N1')
    parser.add_argument('--output',type=Path,help='new capture directory')
    parser.add_argument('--timeout',type=float,help='seconds, default 60 or 900 for cpu topology')
    parser.add_argument('--boot-timeout',type=float,default=180)
    parser.add_argument('--duration',type=float,default=3600)
    parser.add_argument('--step',action='store_true',help='wait for one newline before each plan entry')
    args=parser.parse_args()
    if args.action=='replay':
        require(args.value and not any((args.tty,args.socket,args.listen)),'REPLAY_PATH_ONLY')
        value=replay(Path(args.value))
        print('PASS',value['cases'],'transactions, zero VM launches')
        return
    require((args.timeout is None or 0 < args.timeout <= 900) and 0 < args.boot_timeout <= 300 and
            0 < args.duration <= 86400 and args.output and
            (args.listen or args.socket or args.tty),'LIVE_OPTIONS')
    if args.action in ('bridge','interactive'):
        bridge(args)
    else:
        batch(args)


if __name__=='__main__':
    try:
        main()
    except (OSError,ValueError,TypeError,KeyError,IndexError) as error:
        print('FAIL',error,file=sys.stderr)
        sys.exit(1)
