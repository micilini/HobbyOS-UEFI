"""Run the kernel serial path with a port seam in three hosted modes."""
import sys, json, subprocess, os, hashlib
from pathlib import Path

dest=Path(sys.argv[1]).resolve()
dest.mkdir(parents=True,exist_ok=False)
inputs={str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in
        [Path(__file__),Path('scripts/serial-console-host.c'),Path('scripts/serial_session.py'),
         Path('scripts/serial_topology.py'),Path('kernel/src/drivers/serial.c'),
         Path('kernel/src/shell/serial_console.c'),Path('kernel/src/shell/commands/cmd_tasktest.c'),
         *sorted(Path('kernel').rglob('*.h'))]}
(dest/'inputs.json').write_text(json.dumps(inputs,indent=2)+'\n')
src=Path('kernel/src/drivers/serial.c').read_text()
for old,new in [('__asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));','host_outb(port,val);'),
                ('__asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));','ret=host_inb(port);')]:
    assert src.count(old)==1
    src=src.replace(old,new)
source=dest/'serial.actual.c'
source.write_text(src)
for mode,options in [('normal',[]),('ubsan',['-fsanitize=undefined','-fno-sanitize-recover=all']),
                     ('asan',['-fsanitize=address','-fno-omit-frame-pointer'])]:
    binary=dest/mode
    argv=['gcc','-std=gnu11','-O2','-g','-Wall','-Wextra','-Werror','-no-pie','-pthread','-ffunction-sections',
        '-fdata-sections','-Wl,--gc-sections','-DHOBBYOS_SELFTEST=1','-DHOBBYOS_SERIAL_CONSOLE=1',
        '-DHOBBYOS_SERIAL_IO=0x2f8','-DHOBBYOS_SERIAL_BUILD=0x12345678','-DHOBBYOS_IRQ_LATENCY=0',
        '-Ikernel/src/drivers',f'-DSERIAL_ACTUAL_SOURCE="{source}"',*options,'scripts/serial-console-host.c',
        'kernel/src/shell/commands/cmd_tasktest.c','-o',str(binary)]
    for phase,cmd in [('compile',argv),('execute',[str(binary)])]:
        p=subprocess.run(cmd,capture_output=True,timeout=60,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1'))
        key=dest/(mode+'-'+phase)
        key.with_suffix('.json').write_text(json.dumps(dict(argv=cmd,exit=p.returncode)))
        key.with_suffix('.out').write_bytes(p.stdout)
        key.with_suffix('.err').write_bytes(p.stderr)
        print(mode,phase,p.returncode,p.stdout.decode(),p.stderr.decode(),flush=True)
        assert p.returncode==0 and not p.stderr
        if phase=='execute':assert b'PASS calls=' in p.stdout


from serial_session import Decoder, MAX_OUTPUT, boot_hello, crc, digest
from serial_topology import verify_topology

nonce='0123456789abcdef0123456789abcdef'
sid='0000000000001234'

def decode(cmd,seq,wire,loss=False):
    d=Decoder({'command':cmd},dict(session=sid,next=seq),nonce)
    try:
        for i in range(0,len(wire),4093):
            d.feed(wire[i:i+4093])
        result=d.result()
        assert not loss and result['handler']==0 and result['response']['completed']==seq
        assert result['response']['crc']==crc(d.data)
    except ValueError as error:
        assert loss and str(error)=='OUTPUT_LOSS' and d.rc==0, error
    assert d.blocks==(len(d.data)+127)//128
    return bytes(d.data)

receipts=[]
for mode in ('normal','ubsan','asan'):
    for scenario,label in enumerate(('waiter','permit','failed')):
        p=subprocess.run([str(dest/mode),'boot',str(scenario)],capture_output=True,
            timeout=10,env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:halt_on_error=1'))
        (dest/f'{mode}-boot-{label}.bin').write_bytes(p.stdout)
        (dest/f'{mode}-boot-{label}.err').write_bytes(p.stderr)
        (dest/f'{mode}-boot-{label}.json').write_text(json.dumps(dict(
            argv=[str(dest/mode),'boot',str(scenario)],exit=p.returncode,
            stdout=hashlib.sha256(p.stdout).hexdigest(),stderr=hashlib.sha256(p.stderr).hexdigest()))+'\n')
        assert p.returncode==0 and not p.stderr and p.stdout[:4101]==b'L'*4101, p.stderr
        if label=='failed':
            assert p.stdout[4101:]==b'\r\n[SERIAL] disabled reason=BOOT\r\n'
        else:
            h=boot_hello(p.stdout)
            assert h['port']=='02f8' and h['session']==sid and h['next']==1
            assert p.stdout[4101:].startswith(b'\r\n[SERIAL] ready io=02f8 ')
            assert p.stdout.count(b'hobby> ')==1 and p.stdout.endswith(b'hobby> ')
        print(mode,'boot',label,'PASS',flush=True)
    for shape,sizes in [('sparse',[4,24,32]),('dense',[4,24,32]),
                        ('limit',[MAX_OUTPUT-1,MAX_OUTPUT,MAX_OUTPUT+1])]:
        for size in sizes:
            cmd=[str(dest/mode),shape,str(size)]
            test=subprocess.run(cmd,capture_output=True,timeout=60,check=True,
                env=dict(os.environ,ASAN_OPTIONS='detect_leaks=1:halt_on_error=1'))
            wire,ref=test.stdout,test.stderr
            label=f'{mode}-{shape}-{size}'
            (dest/(label+'.wire')).write_bytes(wire)
            (dest/(label+'.reference')).write_bytes(ref)
            (dest/(label+'.json')).write_text(json.dumps(dict(argv=cmd,exit=test.returncode,
                stdout=digest(wire),stderr=digest(ref)))+'\n')
            row=dict(mode=mode,case=shape,size=size,wire_bytes=len(wire),sha256=digest(wire))
            if shape=='limit':
                data=decode('ps',1,wire,loss=size>MAX_OUTPUT)
                assert data==b'\n'+b'x'*(min(size,MAX_OUTPUT)-1)
                if size>MAX_OUTPUT:
                    assert b'one real handler' in decode('mem',2,ref)
                    row.update(recovery='PASS',refusal='OUTPUT_LOSS')
                else:
                    assert not ref
            else:
                data=decode('cpu topology',1,wire)
                assert data==ref
                counts=verify_topology(data,size,wire)
                assert counts.get('LEVEL',0)==size*(8 if shape=='dense' else 0)
                assert counts.get('CACHE',0)==size*(16 if shape=='dense' else 0)
                row.update(rows=counts)
                if mode=='normal' and size==24:
                    (dest/(shape+'24.rx.bin')).write_bytes(wire)
                    (dest/(shape+'24.reference.bin')).write_bytes(ref)
            row.update(data_bytes=len(data),crc=crc(data),output_sha256=digest(data))
            print('PASS',mode,shape,size,len(data),row['crc'],flush=True)
            receipts.append(row)
for i in range(9):
    assert len({r['sha256'] for r in receipts[i::9]})==1
(dest/'topology.json').write_text(json.dumps(receipts,indent=2)+'\n')
assert inputs=={p:hashlib.sha256(Path(p).read_bytes()).hexdigest() for p in inputs}
