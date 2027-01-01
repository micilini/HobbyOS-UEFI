#!/usr/bin/env python3
"""Real H2 CLI and replay controls on host PTYs and the QEMU local socket transport."""
from pathlib import Path
import json
import os
import pty
import select
import socket
import subprocess as sp
import sys
import tempfile
import termios
import time
import tty
from serial_session import Decoder, crc, encode, read, require, replay, save

CLI=[sys.executable,'-B',str(Path(__file__).with_name('hobbyos-serial.py'))]
SID='0123456789abcdef'
ID='1234567890abcdef'*2
FEATURES='1111222233334444 02f8 1 255 128 query,stats,crc32'
HELLO=dict(session=SID,next=1)
QUERY=dict(command='@2?')
MEM=dict(command='mem')
TEXT=b'Memory Statistics\n'
PAYLOAD=TEXT+b'@H2 E forged\nPASS\n'
OLD='@1 0123456789abcdef 1 3 6d656d'


def line(body):
    raw=body.encode()
    return b'\r\n'+raw+b' '+crc(raw).encode()+b'\r\n'


def old(kind):
    return line('@H1 '+kind)


H1=old(f'H {SID} 1111222233334444 02f8 1 255 32 query,stats,crc32')
H1_MEM=(old(f'A {SID} 1 {crc(OLD.encode())}')+
        old(f'D {SID} 1 0 {len(TEXT)} {TEXT.hex()}')+old(f'E {SID} 1 0 1 {len(TEXT)} {crc(TEXT)} 0 1'))
BANNER=line(f'@H2 B {SID} {FEATURES}')
BOOT=(b'[SERIAL] ready io=02f8 115200 8N1\r\n'+BANNER+b'hobby> [BOOT][RUNTIME_READY] PASS\n')


def frame(parser,kind,fields='',nonce=None,sid=SID,seq=None,check=None):
    head=f'@H2 {kind} {sid} {nonce or parser.nonce} {check or parser.check} '
    return line(head+str(parser.seq if seq is None else seq)+(' '+fields if fields else ''))


def samples(p):
    a=frame(p,'A')
    b,c=[frame(p,'D',f'{i} {len(d)} {d.hex()}') for i,d in enumerate((TEXT,PAYLOAD[len(TEXT):]))]
    end=f'0 2 {len(PAYLOAD)} {crc(PAYLOAD)} 0 1'
    e=frame(p,'E',end)
    return a,b,c,e,end


def controls():
    d=Decoder(MEM,HELLO,ID)
    a,b,c,e,end=samples(d)
    noise=d.tx+b'\nbackground PASS\nhobby> \n[MEM] PASS\n'
    good=a+noise+b+c+e
    faults=dict(echo=noise,silence=b'',started=a+noise,missing=a+b+c,old=frame(d,'A',sid='0'*16)+b+c+e,
                early=e+good,duplicate=good+e,gap=a+c+e,swapped=a+c+b+e,repeat=a+b+b+c+e,
                sequence=a+b+c+frame(d,'E',end,seq=2),code=a+b+c+frame(d,'E','-7'+end[1:]),
                loss=a+b+c+frame(d,'E',end[:-3]+'1 1'),record_crc=a+b[:-10]+b'bad-crc!\r\n'+c+e,
                request=frame(d,'A',check='12345678')+b+c+e,
                output_crc=a+b+c+frame(d,'E',end.replace(crc(PAYLOAD),'ffffffff')),
                restart=a+BANNER+b+c+e,reset=good+b'[SHELL] Shell thread started\n',
                panic=a+b'\n[PANIC]\n'+b+c+e,trailing=good+b'@H2 E',double=a+good,
                nack=frame(d,'N','BUSY'),change=good+BANNER,legacy=H1_MEM,wrong_id=a+b+c+
                frame(d,'E',end,nonce='0'*32),unrelated_data=a+frame(d,'D','0 1 61',nonce='0'*32)+c+e)
    for size in (1,7,8192):
        for name,raw in [('valid',good),*faults.items()]:
            parser=Decoder(MEM,HELLO,ID)
            try:
                for at in range(0,len(raw),size):
                    parser.feed(raw[at:at+size])
                result=parser.result()
            except ValueError as error:
                assert name!='valid'
                if size==1: print('rejected',name,error)
            else:
                assert name=='valid' and result['handler']==0 and parser.data==PAYLOAD
    print('PASS decoder',len(faults),'faults at 3 fragment sizes')
    assert len(H1)==84 and len(H1_MEM)==182


def exact(fd,count):
    buf=b''
    while len(buf)<count:
        assert select.select([fd],[],[],4)[0]
        data=os.read(fd,count-len(buf))
        assert data
        buf+=data
    return buf


def read_request(fd,case,early=False):
    # Read just through the ID for the early response. The simulator now
    # knows even the request CRC, while the client has yet to send its CR.
    head=exact(fd,36)
    assert head.startswith(b'@2 ') and head.endswith(b' ')
    parser=Decoder(case,None if case==QUERY else HELLO,head[3:-1].decode())
    assert head==parser.tx[:36]
    if not early:
        assert head+exact(fd,len(parser.tx)-36)==parser.tx
    return parser


def emit(fd,raw):
    while raw:
        n=os.write(fd,raw)
        assert n
        raw=raw[n:]


def simulation(root,mode,case,ids):
    folder=root/(mode+'-'+case)
    args=['command','mem']
    if case in ('queued','stale_hello','banner','early_hello'):
        args=['hello']
    if case in ('stats','wrong_stats'):
        args=['stats']
    if case=='old_nack':
        plan=root/'reject.json'
        save(plan,[dict(command='mem',reject='BUSY')])
        args=['plan',str(plan)]
    server=channel=None
    master=slave=None
    if mode=='tty':
        master,slave=pty.openpty()
        tty.setraw(slave)
        before=termios.tcgetattr(slave)
        if case=='queued':
            emit(master,H1)
        transport=['--tty',os.ttyname(slave)]
    else:
        transport=['--listen',str(root/'test.sock')]
    passed=case in ('valid','stats','stream')
    duration='4' if case=='stream' else '1.15'
    argv=CLI+args+transport+['--output',str(folder),'--timeout',duration,'--boot-timeout','4']
    if case=='stream':
        argv+=['--step']
    child=sp.Popen(argv,stdin=sp.PIPE,stdout=sp.PIPE,stderr=sp.STDOUT)
    observed=None
    try:
        if mode=='unix':
            assert child.stdout.readline().startswith(b'LISTEN ')
            channel=socket.socket(socket.AF_UNIX)
            channel.connect(transport[1])
            master=channel.fileno()
            emit(master,BOOT)
        if case=='queued':
            pass
        elif case in ('banner','stale_hello','early_hello'):
            h=read_request(master,QUERY,case=='early_hello')
            emit(master,BANNER if case=='banner' else frame(h,'H',FEATURES,
                  nonce=h.nonce if case=='early_hello' else ID))
        else:
            h=read_request(master,QUERY)
            emit(master,frame(h,'H',FEATURES))
            if case=='stream':
                for prefix in (b'CASE 0',b'HELLO ',b'WAIT 1'):
                    assert child.stdout.readline().startswith(prefix)
                for byte in b'[LOG] PASS\n'*300: emit(master,bytes([byte]))
                time.sleep(.08)
                child.stdin.write(b'\n')
                child.stdin.flush()
            if case=='early_h1':
                assert exact(master,1)==b'@'
                emit(master,H1_MEM)
                observed=time.monotonic_ns()
            else:
                p=read_request(master,dict(command='@2#') if args==['stats'] else MEM,case=='early_id')
                a,b,c,e,end=samples(p)
                good=a+b+c+e
                if case=='stream':
                    block=b'0123456789abcdef'*8
                    count=512
                    payload=block*count
                    wire=a+b''.join(frame(p,'D',f'{i} 128 {block.hex()}') for i in range(count))
                    wire+=frame(p,'E',f'0 {count} {len(payload)} {crc(payload)} 0 1')
                    for byte in wire: emit(master,bytes([byte]))
                elif case=='disconnect':
                    channel.shutdown(socket.SHUT_WR)
                elif case=='timeout':
                    emit(master,b'[LOG] PASS\n')
                elif case in ('stats','wrong_stats'):
                    emit(master,frame(p,'S','100 0 0 0 0 0',nonce=ID if case=='wrong_stats' else p.nonce))
                elif case=='old_nack':
                    emit(master,frame(p,'N','BUSY',nonce=h.nonce))
                elif case=='delayed':
                    emit(master,frame(h,'H',FEATURES)+good)
                elif case=='mismatch':
                    emit(master,a+b+c+frame(p,'E',end,nonce=ID))
                elif case=='duplicate':
                    emit(master,good+e)
                elif case=='failure':
                    emit(master,a+b+c+frame(p,'E','1'+end[1:]))
                elif case=='panic':
                    emit(master,b'[PANIC]\n'+good)
                elif case=='early_id':
                    emit(master,good)
                    observed=time.monotonic_ns()
                else:
                    assert case=='valid'
                    emit(master,good)
        out=child.communicate(timeout=7)[0]
        rp=sp.run(CLI+['replay',str(folder)],capture_output=True,timeout=5)
        assert (child.returncode==0)==passed and (rp.returncode==0)==passed,(case,out,rp.stderr)
        if mode=='tty':assert before==termios.tcgetattr(slave)
        summary=read(folder/'summary.json')
        item=summary['results'][-1]
        for row in summary['results']:
            assert row['request_id'] not in ids
            ids.add(row['request_id'])
        if case in ('queued','early_hello','early_id','early_h1'):
            assert not item['boundary'] and item['reason']=='PREMATURE_REPLY'
        if case=='valid':
            assert item['handler']==0 and item['response']['completed']==1
            assert (folder/'001/output.bin').read_bytes()==PAYLOAD
            for target in ('tx.bin','rx.bin','output.bin','events.json'):
                path=folder/'001'/target
                saved=path.read_bytes()
                if target=='events.json':
                    events=read(path)
                    j=item['boundary']['event']
                    events[j],events[j+1]=events[j+1],events[j]
                    events[j][0],events[j+1][0]=events[j+1][0],events[j][0]
                    save(path,events)
                else: path.write_bytes(saved[:-1]+b'!')
                try: replay(folder)
                except ValueError: pass
                else: raise AssertionError('tamper '+target)
                path.write_bytes(saved)
        if case=='stream':
            assert (folder/'wait-001.bin').read_bytes()==b'[LOG] PASS\n'*300
            assert (folder/'001/rx.bin').read_bytes()==wire and (folder/'001/output.bin').read_bytes()==payload
        if case=='timeout':
            assert item['reason']=='TIMEOUT' and (folder/'001/tx.bin').read_bytes()==p.tx
        if case=='queued':assert (folder/'000/rx.bin').read_bytes()==H1
        save(folder/'probe.json',dict(mode=mode,case=case,expected_success=passed,
            simulated_early_ns=observed,exit=child.returncode,replay_exit=rp.returncode,
            cli=out.decode(),replay=(rp.stdout+rp.stderr).decode()))
        print(mode,case,child.returncode,rp.returncode,item['reason'],flush=True)
    finally:
        if child.poll() is None:
            child.kill()
            child.wait()
        if channel:channel.close()
        if server:server.close()
        if slave is not None:
            os.close(master)
            os.close(slave)


def run(root):
    ids=set()
    for mode in ('tty','unix'):
        cases=['valid','early_hello','banner','stale_hello','early_h1','early_id','timeout',
               'stats','wrong_stats','mismatch','old_nack','delayed','duplicate','failure','panic']
        cases+=['queued'] if mode=='tty' else ['disconnect','stream']
        for case in cases:
            simulation(root,mode,case,ids)
    print('PASS 33 live/replay pairs, unique IDs',len(ids))


if __name__=='__main__':
    controls()
    if len(sys.argv)>1:
        root=Path(sys.argv[1]).resolve()
        root.mkdir()
        run(root)
    else:
        with tempfile.TemporaryDirectory() as temp:
            run(Path(temp))
