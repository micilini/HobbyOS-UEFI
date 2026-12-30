"""HobbyOS laboratory UART client. The live path and replay share a strict decoder."""
import hashlib
import json
import os
from pathlib import Path
import re
import secrets
import select
import socket
import termios
import time
import tty
import zlib
from serial_topology import verify_topology
from contextlib import contextmanager

LIMIT = 8 << 20
MAX_OUTPUT = 1 << 20
MAX_EVENTS = 262144
MAX_TIMEOUT = 900
QUIET = 0.20
PACE = 0.002
VERSION = 'H2'


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def crc(raw):
    return f'{zlib.crc32(raw):08x}'


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def save(path, value):
    path.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n')


def read(path):
    return json.loads(path.read_bytes())


def remaining(deadline):
    left = deadline - time.monotonic()
    if left <= 0:
        raise TimeoutError('TIMEOUT')
    return left


@contextmanager
def listener(path, timeout):
    path = Path(path)
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(str(path))
        try:
            os.chmod(path, 0o600)
            server.listen(1)
            server.settimeout(timeout)
            print('LISTEN', path, flush=True)
            yield server
        finally:
            path.unlink(missing_ok=True)


def raw_tty(fd):
    before = termios.tcgetattr(fd)
    tty.setraw(fd, termios.TCSANOW)
    attr = termios.tcgetattr(fd)
    attr[2] &= ~(termios.CSIZE | termios.PARENB | termios.CSTOPB | termios.CRTSCTS)
    attr[2] |= termios.CS8 | termios.CREAD | termios.CLOCAL
    attr[4] = attr[5] = termios.B115200
    termios.tcsetattr(fd, termios.TCSANOW, attr)
    return before


@contextmanager
def endpoint(args):
    if args.tty:
        fd = os.open(args.tty, os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
        try:
            old = raw_tty(fd)
            try:
                yield fd
            finally:
                termios.tcsetattr(fd, termios.TCSANOW, old)
        finally:
            os.close(fd)
    elif args.listen:
        with listener(args.listen, args.boot_timeout) as server:
            channel, _ = server.accept()
            with channel:
                channel.setblocking(False)
                yield channel.fileno()
    else:
        with socket.socket(socket.AF_UNIX) as channel:
            channel.settimeout(args.timeout)
            channel.connect(args.socket)
            channel.setblocking(False)
            yield channel.fileno()


def send(fd, data, deadline, trace, pace=PACE, incoming=None):
    """Observe both directions through the CR write, including every pacing gap."""
    view = memoryview(data)
    tick = 0
    while view:
        delay = max(0, tick - time.monotonic())
        left = remaining(deadline)
        readable, writable, _ = select.select([fd] if incoming else [],
            [] if delay else [fd], [], min(delay,left) if delay else left)
        if readable:
            try:
                chunk = os.read(fd, 8192)
            except BlockingIOError:
                continue
            require(chunk, 'DISCONNECTED')
            incoming(chunk)
            continue
        if not writable:
            continue
        remaining(deadline)
        try:
            count = os.write(fd, view[:1] if pace else view)
        except BlockingIOError:
            continue
        require(count > 0, 'WRITE_EOF')
        trace(bytes(view[:count]))
        view = view[count:]
        tick = time.monotonic()+pace


def encode(case, hello, nonce):
    require(isinstance(nonce,str) and re.fullmatch('[0-9a-f]{32}',nonce), 'REQUEST_ID')
    require(isinstance(case, dict) and isinstance(case.get('command'), str)
            and set(case) <= {'command', 'fault', 'contains', 'reject'}
            and isinstance(case.get('contains', []), list)
            and all(isinstance(item, str) and item for item in case.get('contains', []))
            and ('reject' not in case or (isinstance(case['reject'], str)
                 and re.fullmatch('[A-Z_]+', case['reject']) and not case.get('contains'))),
            'BAD_PLAN')
    command = case['command']
    fault = case.get('fault')
    if command in ('@2?', '@2#'):
        require(len(case)==1, 'CONTROL_ARGUMENTS')
        seq = 0
        sid = '0'*16 if command=='@2?' else hello['session']
        payload = command[-1].encode()
    else:
        payload = command.encode('ascii')
        require(1<=len(payload)<=255 and all(32<=c<127 for c in payload), 'INVALID_COMMAND')
        require(fault in (None,'duplicate','crc','order','session'), 'BAD_PLAN')
        seq = hello['next'] + {'duplicate':-1,'order':1}.get(fault,0)
        require(0<seq<2**32,'INVALID_SEQUENCE')
        sid = hello['session']
        if fault=='session':
            sid = f'{int(sid,16)^1:016x}'
    prefix = f'@2 {nonce} {sid} {seq} {len(payload)} {payload.hex()}'.encode()
    require(len(prefix)+9<=640, 'ENVELOPE')
    check = crc(prefix)
    if fault == 'crc':
        check = f'{int(check,16)^1:08x}'
    return prefix + b' ' + check.encode() + b'\r', seq, check


def number(text, signed=False):
    require(re.fullmatch(r'0|-?[1-9][0-9]{0,9}' if signed else r'0|[1-9][0-9]{0,19}', text),
            'BAD_NUMBER')
    return int(text)


def parse_features(sid,fields):
    require(len(fields)==6 and re.fullmatch('[0-9a-f]{16}',sid) and int(sid,16)>0, 'HELLO_FIELDS')
    build,port,seq,size,block,caps=fields
    require(re.fullmatch('[0-9a-f]{16}', build) and re.fullmatch('[0-9a-f]{4}',port)
            and 0<int(port,16)<=0xfff8 and not int(port,16)%8 and 0<number(seq)<2**32
            and (size,block,caps)==('255','128','query,stats,crc32'), 'HELLO_FIELDS')
    return dict(version=VERSION,session=sid,build=build,port=port,next=number(seq),
                maximum=255,block=128,capabilities=caps)


def checked_line(line):
    require(0<len(line)<=380 and b' ' in line, 'RECORD_SIZE')
    body,check=line.rsplit(b' ',1)
    require(crc(body).encode()==check,'RECORD_CRC')
    return body.decode('ascii').split(' ')


def healthy(raw):
    require(not any(tag in raw for tag in (b'[PANIC',b'KERNEL PANIC',
            b'[SHELL] Shell thread started',b'[SERIAL] ready',b'[SERIAL] disabled')),
            'RESET_OR_PANIC')


class Decoder:
    def __init__(self, case, hello, nonce):
        self.case, self.hello = case, hello
        self.nonce = nonce
        self.tx, self.seq, self.check = encode(case, hello, nonce)
        self.partial = b''
        self.total = self.blocks = self.background = 0
        self.stage = 'WAIT'
        self.end = None
        self.data = bytearray()
        self.reply = None
        self.rc = None

    def feed(self, data):
        self.total += len(data)
        require(self.total <= LIMIT, 'RX_LIMIT')
        buf = self.partial + data
        healthy(buf)
        *lines, self.partial = buf.split(b'\n')
        require(len(self.partial) <= 8192, 'LINE_LIMIT')
        for line in lines:
            line = line.removesuffix(b'\r')
            if not line.startswith(b'@H2 '):
                require(b'@H' not in line, 'DAMAGED_MARKER')
                if self.stage == 'ACCEPTED' and line:
                    self.background += 1
                continue
            require(self.end is None,'AFTER_END')
            fields = checked_line(line)
            require(len(fields)>=6 and fields[0]=='@H2' and fields[1]!='B','UNSOLICITED')
            _,kind,sid,nonce,request_crc,seq,*fields=fields
            require(nonce==self.nonce, 'WRONG_REQUEST')
            require(request_crc==self.check, 'REQUEST_CRC')
            require(number(seq)==self.seq, 'SEQUENCE')
            if self.hello:
                require(sid==self.hello['session'],'STALE_BOOT')
            if self.case['command']=='@2?':
                require(kind=='H','NO_HELLO')
                self.reply=parse_features(sid,fields)
                if self.hello:
                    require(self.hello==self.reply,'CHANGED_HANDSHAKE')
                self.end='HELLO'
            elif self.case['command']=='@2#':
                require(kind=='S' and len(fields)==6,'NO_STATS')
                self.reply=dict(zip(('bytes','errors','discarded','refused','completed','lost'),
                                    map(number,fields)))
                self.end='STATS'
            else:
                self.command(kind,fields)

    def command(self, kind, fields):
        if kind == 'N':
            require(self.stage == 'WAIT' and len(fields) == 1 and re.fullmatch('[A-Z_]+',fields[0]), 'BAD_NAK')
            self.end = 'REFUSED'
            self.reply = fields[0]
        elif kind == 'A':
            require(self.stage == 'WAIT' and not fields and not self.case.get('reject'),
                    'UNEXPECTED_ACCEPT')
            self.stage = 'ACCEPTED'
        elif kind == 'D':
            require(self.stage == 'ACCEPTED' and len(fields) == 3, 'UNEXPECTED_DATA')
            index, count, data = fields
            require(number(index) == self.blocks and 1 <= number(count) <= 128 and
                    len(data) == 2*number(count) and re.fullmatch('[0-9a-f]+', data), 'DATA_GAP')
            self.data.extend(bytes.fromhex(data))
            require(len(self.data) <= MAX_OUTPUT and self.blocks < MAX_OUTPUT//128, 'OUTPUT_LIMIT')
            self.blocks += 1
        elif kind == 'E':
            require(self.stage == 'ACCEPTED' and len(fields)==6, 'UNEXPECTED_END')
            rc, blocks, length, check, lost, completed = fields
            self.rc = number(rc, signed=True)
            require(number(blocks) == self.blocks and number(length) == len(self.data) and
                    check == crc(self.data), 'OUTPUT_CRC')
            require(lost == '0', 'OUTPUT_LOSS')
            require(number(completed) > 0, 'NO_DISPATCH')
            self.reply = dict(completed=number(completed), crc=check)
            self.end = 'END'
        else:
            raise ValueError('RESTART_OR_UNKNOWN')

    def result(self):
        require(self.end and b'@H' not in self.partial, 'MISSING_END')
        if self.end == 'REFUSED':
            require(self.reply == self.case.get('reject'), 'REJECTED_' + self.reply)
        elif self.end == 'END':
            require(self.rc == 0, 'HANDLER_' + str(self.rc))
            require(self.blocks and self.data.strip(), 'NO_DATA')
            if self.case['command'].split()==['cpu','topology']:
                verify_topology(self.data)
            for word in self.case.get('contains', []):
                require(word.encode() in self.data, 'MISSING_CONTENT')
        return dict(status='PASS', request_id=self.nonce, request_crc=self.check, reason=self.end, response=self.reply, sequence=self.seq,
                    handler=self.rc, blocks=self.blocks, data_bytes=len(self.data),
                    background=self.background, output_sha256=digest(self.data))


def check_pause(raw):
    healthy(raw)
    require(len(raw)<=LIMIT and b'@H' not in raw and not raw.endswith(b'@'), 'UNEXPECTED_DURING_PAUSE')


def boot_hello(raw):
    require(len(raw)<=LIMIT and raw.count(b'[SERIAL] ready io=')==1
            and raw.count(b'@H')==1 and b'KERNEL PANIC' not in raw and b'[PANIC' not in raw
            and b'[SERIAL] disabled' not in raw, 'BOOT_IDENTITY')
    pos=raw.find(b'\n@H2 B ')
    require(pos>=0 and b'hobby> ' in raw[pos:], 'BOOT_BANNER')
    line,sep,rest=raw[pos+1:].partition(b'\r\n')
    require(sep and b'hobby> ' in rest, 'BOOT_PROMPT')
    _,_,sid,*fields=checked_line(line)
    hello=parse_features(sid,fields)
    require(b'[SERIAL] ready io='+hello['port'].encode()+b' 115200 8N1' in raw, 'BOOT_PORT')
    return hello


def before_terminator(parser,chunk):
    # No response, even one with the right ID and CRC, may start before CR.
    # Keep partial lines so resets and faults split across reads are detected.
    data=parser.partial+chunk
    healthy(data)
    require(b'@H' not in data and not data.endswith(b'@'), 'PREMATURE_REPLY')
    parser.feed(chunk)


def operation(fd, folder, case, hello, timeout, completed=None):
    folder.mkdir()
    parser = Decoder(case, hello, secrets.token_hex(16))
    start = time.monotonic_ns()
    deadline = start / 1e9 + timeout
    times = []
    tx, rx = bytearray(), bytearray()
    def add(kind, data):
        buf = tx if kind == 'tx' else rx
        require(len(times) < MAX_EVENTS and len(buf) + len(data) <= LIMIT, 'CAPTURE_LIMIT')
        times.append([time.monotonic_ns(), kind, len(buf), len(data)])
        buf.extend(data)
    # The emulated 16550 may cause a separate host read per byte. Record
    # contiguous RX ranges at a newline or 4 KiB, including any partial
    # final record. Avoid allocating a Python object graph per character.
    boundary = None
    def sent(chunk):
        nonlocal boundary
        add('tx',chunk)
        if chunk==b'\r':
            boundary=dict(ns=times[-1][0], tx=len(tx), rx=len(rx), event=len(times)-1)
    def incoming(chunk):
        add('rx',chunk)
        before_terminator(parser,chunk)
    pending = bytearray()
    def flush():
        if pending:
            add('rx',pending)
            pending.clear()
            at = times[-1][2]
            parser.feed(rx[at:])

    try:
        send(fd, parser.tx, deadline, sent, incoming=incoming)
        settle = None
        while True:
            left = remaining(deadline)
            if settle is not None:
                if time.monotonic() >= settle:
                    break
                left = min(left, settle - time.monotonic())
            if not select.select([fd], [], [], max(0, left))[0]:
                continue
            try:
                chunk = os.read(fd, 4096)
            except BlockingIOError:
                continue
            require(chunk, 'DISCONNECTED')
            pending.extend(chunk)
            if b'\n' not in chunk and len(pending)<4096:
                continue
            flush()
            if parser.end and settle is None:
                settle = time.monotonic() + QUIET
        flush()
        remaining(deadline)
        result = parser.result()
        if completed is not None and result['reason'] == 'END':
            require(result['response']['completed'] == completed + 1, 'DISPATCH_COUNT')
    except (OSError, ValueError, TimeoutError) as exc:
        if pending and len(rx)+len(pending)<=LIMIT and len(times)<MAX_EVENTS:
            add('rx',pending)
        result = dict(status='FAIL', reason=str(exc), sequence=parser.seq,
                      stage=parser.stage, terminal=parser.end, handler=parser.rc)
    result.update(case=case, hello=hello, request_id=parser.nonce, request_crc=parser.check,
                  boundary=boundary, start_ns=start, end_ns=time.monotonic_ns(),
                  timeout=timeout, tx_sha256=digest(tx), rx_sha256=digest(rx))
    for name, raw in [('tx.bin',tx),('rx.bin',rx),('output.bin',parser.data)]:
        (folder/name).write_bytes(raw)
    save(folder/'events.json',times)
    save(folder/'result.json',result)
    return result


def replay(root):
    summary = read(root/'summary.json')
    plan = read(root/'plan.json')
    hello = None
    completed = None
    results = []
    used = set()
    require(summary['version'] == VERSION and summary['transport'] in ('unix','tty'), 'TRANSPORT')
    require(summary['boot'] == (root/'boot.bin').is_file(), 'BOOT_CAPTURE')
    count=len(summary['results'])
    require(1<=count<=len(plan)<=128 and plan[0]==dict(command='@2?'), 'PLAN_COUNT')
    require({p.name for p in root.iterdir() if p.is_dir()} ==
            {f'{i:03}' for i in range(count)}, 'CAPTURE_COUNT')
    for index, case in enumerate(plan[:count]):
        d = root/f'{index:03}'
        record = read(d/'result.json')
        require(record == summary['results'][index] and record['case']==case and record['hello']==hello,
                'CASE_IDENTITY')
        nonce=record['request_id']
        require(nonce not in used,'REUSED_ID')
        used.add(nonce)
        parser = Decoder(case, hello, nonce)
        require(record['request_crc']==parser.check,'REQUEST_CHECK')
        buffers = {key:(d/(key+'.bin')).read_bytes() for key in ('tx','rx')}
        require(parser.tx.startswith(buffers['tx']) and len(buffers['rx'])<=LIMIT, 'TX')
        cursor = dict(tx=0, rx=0)
        previous = record['start_ns']
        if index:
            require(previous >= summary['results'][index-1]['end_ns'], 'TIME_ORDER')
            if summary['stepped']:
                gap=root/f'wait-{index:03}'
                raw=gap.with_suffix('.bin').read_bytes()
                check_pause(raw)
                offset=0
                last=summary['results'][index-1]['end_ns']
                for ns,at,n in read(gap.with_suffix('.json')):
                    require(last<=ns<=previous and at==offset and n>0, 'PAUSE_RANGE')
                    last=ns
                    offset+=n
                require(offset==len(raw), 'PAUSE_CAPTURE')
        settled = boundary = None
        events=read(d/'events.json')
        require(len(events)<=MAX_EVENTS,'EVENT_LIMIT')
        for event,(now,direction,at,length) in enumerate(events):
            require(previous<=now<=record['end_ns'] and direction in cursor and
                    at==cursor[direction] and length>0,'EVENT_RANGE')
            previous=now
            cursor[direction]+=length
            require(cursor[direction]<=len(buffers[direction]),'EVENT_BYTES')
            if direction=='tx':
                require(length==1 and boundary is None,'TX_RANGE')
                if cursor['tx']==len(parser.tx):
                    boundary=dict(ns=now,tx=cursor['tx'],rx=cursor['rx'],event=event)
            else:
                chunk=buffers['rx'][at:at+length]
                if boundary is None:
                    before_terminator(parser,chunk)
                else:
                    parser.feed(chunk)
                    if parser.end and settled is None:
                        settled=now
        for key,raw in buffers.items():
            require(cursor[key]==len(raw) and digest(raw)==record[key+'_sha256'], 'RAW_BYTES')
        require(boundary and boundary==record['boundary'] and buffers['tx']==parser.tx,'TX_BOUNDARY')
        require(0 < record['end_ns']-record['start_ns'] <= record['timeout']*1e9
                and 0 < record['timeout'] <= MAX_TIMEOUT, 'DEADLINE')
        require(settled and record['end_ns']-settled>=QUIET*1e9, 'NO_SETTLE')
        require((d/'output.bin').read_bytes()==parser.data,'OUTPUT_BYTES')
        actual = parser.result()
        require(all(record[k]==v for k,v in actual.items()), 'REPLAY_MISMATCH')
        if index==0:
            require(actual['reason']=='HELLO','FIRST_HELLO')
            hello=actual['response'].copy()
            if summary['boot']:
                require(boot_hello((root/'boot.bin').read_bytes()) == hello, 'BOOT_HANDSHAKE')
                completed = 0
        elif actual['reason']=='END':
            if completed is not None:
                require(actual['response']['completed'] == completed + 1, 'DISPATCH_COUNT')
            completed = actual['response']['completed']
            hello['next']+=1
        results.append(actual)
    require(count==len(plan) and summary['status']=='PASS' and summary['reason'] is None,'COLLECTOR_FAILURE')
    return dict(status='PASS', version=VERSION, cases=len(results), results=results, new_boots=0)
