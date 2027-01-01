"""W1: three fixed shell-owned workloads, CRC-bound original byte streams."""
import re
import secrets
import time
import zlib

COMMANDS = ('concurrency wake-churn', 'concurrency cpu-batch', 'concurrency mixed-priority')
TRANSPORT_SECONDS = {'qemu': (180, 180, 180), 'physical': (720, 300, 450)}
PHYSICAL_UART_TRANSPORT = (720, 600, 1800)


def require(value, reason):
    if not value:
        raise ValueError(reason)


def crc(data):
    return f'{zlib.crc32(data):08x}'


def encode(session, sequence, nonce):
    require(re.fullmatch('[0-9a-f]{16}', session) and
            re.fullmatch('[0-9a-f]{32}', nonce) and int(nonce, 16) and
            sequence in (0, 1, 2, 3), 'WORKLOAD_REQUEST_FIELDS')
    body = f'@W1 {nonce} {session} {sequence}'.encode()
    return body + b' ' + crc(body).encode() + b'\r'


def checked_line(line):
    require(line.startswith(b'@W1 '), 'WORKLOAD_CONTROL_PREFIX')
    trailer = None
    if line.startswith(b'@W1 E '):
        match = re.fullmatch(rb'(.*) bytes=([0-9]+) crc=([0-9a-f]{8})', line)
        require(match is not None, 'WORKLOAD_END_FIELDS')
        line = match[1]
        trailer = dict(bytes=int(match[2]), crc=match[3].decode())
    body, separator, check = line.rpartition(b' ')
    require(separator and check.decode('ascii') == crc(body), 'WORKLOAD_CONTROL_CRC')
    fields = body.decode('ascii').split(' ')
    require(all(fields), 'WORKLOAD_CONTROL_SPACING')
    return fields, trailer


def records(data):
    rows = []
    offset = 0
    for raw in data.splitlines(keepends=True):
        line = raw.removesuffix(b'\n').removesuffix(b'\r')
        if b'@W' in line:
            require(raw.endswith(b'\n') and line.startswith(b'@W1 '), 'WORKLOAD_DAMAGED_CONTROL')
            fields, trailer = checked_line(line)
            rows.append(dict(start=offset, end=offset + len(raw), fields=fields, trailer=trailer))
        offset += len(raw)
    return rows


def streams(data, rows=None):
    rows = records(data) if rows is None else rows
    opened, result = None, []
    for row in rows:
        fields = row['fields']
        if fields[1] == 'A':
            require(opened is None and len(fields) == 8, 'WORKLOAD_ACK_SEQUENCE')
            seq = int(fields[5])
            require(1 <= seq <= 3 and ' '.join(fields[6:]) == COMMANDS[seq - 1], 'WORKLOAD_ACK_COMMAND')
            opened = row
        elif fields[1] == 'E':
            require(opened is not None and len(fields) == 8 and
                    fields[2:6] == opened['fields'][2:6], 'WORKLOAD_END_CORRELATION')
            require(data[row['start'] - 2:row['start']] == b'\r\n', 'WORKLOAD_END_BOUNDARY')
            raw = data[opened['end']:row['start'] - 2]
            require(len(raw) == row['trailer']['bytes'] and crc(raw) == row['trailer']['crc'],
                    'WORKLOAD_STREAM_CRC')
            result.append(dict(sequence=int(fields[5]), command=' '.join(opened['fields'][6:]),
                               status=int(fields[6]), same_owner=int(fields[7]),
                               start=opened['end'], end=row['start'] - 2, **row['trailer']))
            opened = None
        else:
            require(opened is None, 'WORKLOAD_CONTROL_INSIDE_HANDLER')
    require(opened is None, 'WORKLOAD_INCOMPLETE_STREAM')
    return result


def features(fields):
    require(len(fields) == 7 and re.fullmatch('[0-9a-f]{16}', fields[0]) and int(fields[0], 16) and
            re.fullmatch('[0-9a-f]{4}', fields[1]) and 0 < int(fields[1], 16) <= 0xfff8 and
            not int(fields[1], 16) % 8 and all(re.fullmatch('[0-9]+', n) for n in fields[2:]),
            'WORKLOAD_FEATURE_FIELDS')
    values = dict(source_id=fields[0], port=fields[1], owner=int(fields[2]), life=int(fields[3]),
                  cpus=int(fields[4]), next=int(fields[5]), completed=int(fields[6]))
    require(values['owner'] > 0 and values['life'] > 0 and values['cpus'] > 0,
            'WORKLOAD_FEATURE_IDENTITY')
    return values


def boot(data, source_id, cpus):
    rows = records(data)
    require(len(rows) >= 1 and rows[0]['fields'][1] == 'B' and len(rows[0]['fields']) == 10,
            'WORKLOAD_BOOT_ANNOUNCEMENT')
    row = rows[0]['fields']
    info = features(row[3:])
    require(re.fullmatch('[0-9a-f]{16}', row[2]) and int(row[2], 16) and
            info['source_id'] == source_id and info['cpus'] == cpus and
            (info['next'], info['completed']) == (1, 0), 'WORKLOAD_BOOT_IDENTITY')
    prefix = data[:rows[0]['start']]
    require(b'[BOOT][TEST_READY] PASS autorun=0 selftests=0' in prefix and
            b'[BOOT][SHELL_READY] PASS' in prefix and
            f'[BOOT][RUNTIME_READY] PASS cpus={cpus}/{cpus}'.encode() in prefix,
            'WORKLOAD_BOOT_READY')
    return dict(session=row[2], **info)


def envelope(data, source_id, cpus, requests):
    require(isinstance(requests, list) and len(requests) == 5, 'WORKLOAD_REQUEST_RECEIPTS')
    rows = records(data)
    require([r['fields'][1] for r in rows] == ['B', 'H', 'A', 'E', 'A', 'E', 'A', 'E', 'S'],
            'WORKLOAD_CONTROL_SEQUENCE')
    info = boot(data, source_id, cpus)
    result = streams(data, rows)
    require([r['sequence'] for r in result] == [1, 2, 3] and
            all(r['status'] == 0 and r['same_owner'] == 1 for r in result), 'WORKLOAD_HANDLER_RESULT')
    require(len({r['nonce'] for r in requests}) == 5, 'WORKLOAD_NONCE_REUSE')
    for index, (seq, prev, reply) in enumerate(zip((0, 1, 2, 3, 0), (0, 1, 3, 5, 7), (1, 2, 4, 6, 8))):
        request = requests[index]
        session = '0' * 16 if index == 0 else info['session']
        tx = encode(session, seq, request['nonce'])
        checksum = tx[-9:-1].decode()
        fields = rows[reply]['fields']
        require(fields[2:6] == [info['session'], request['nonce'], checksum, str(seq)],
                'WORKLOAD_REQUEST_CORRELATION')
        require(request['sequence'] == seq and request['session'] == session and
                request['tx_hex'] == tx.hex() and isinstance(request['rx_offset'], int) and
                rows[prev]['end'] <= request['rx_offset'] <= rows[reply]['start'] and
                0 < request['tx_start_ns'] <= request['tx_end_ns'] and
                (not index or requests[index - 1]['tx_end_ns'] < request['tx_start_ns']),
                'WORKLOAD_TX_RECEIPT_MISMATCH')
    for pos, done, amount in [(1, 0, len(bytes.fromhex(requests[0]['tx_hex']))),
                              (8, 3, sum(len(bytes.fromhex(r['tx_hex'])) for r in requests))]:
        fields = rows[pos]['fields']
        expected = {k: v for k, v in info.items() if k != 'session'}
        expected.update(next=done + 1, completed=done)
        require(len(fields) == 16 and features(fields[6:13]) == expected and
                fields[13:] == [str(amount), '0', '0'], 'WORKLOAD_STATS')
    require(not re.search(rb'\[PANIC|KERNEL PANIC|\[WORKLOAD_RX\] FAIL|@H2 ', data),
            'WORKLOAD_TERMINAL_FAILURE')
    return dict(info, profile='W1_THREE_WORKLOADS_V1', completed=3, next=4,
                streams=result, receiver='same synchronous shell task; no separate reader')


class Live:
    """Five requests, no resend; byte pacing and declared transport-only budgets."""
    def __init__(self, source_id, cpus, environment, transport_profile='legacy'):
        require(re.fullmatch('[0-9a-f]{16}', source_id) and int(source_id, 16) and
                cpus > 0 and environment in TRANSPORT_SECONDS, 'WORKLOAD_LIVE_ARGUMENTS')
        require(transport_profile in ('legacy', 'uart-115200-v2') and
                (transport_profile == 'legacy' or environment == 'physical'), 'WORKLOAD_TRANSPORT_PROFILE')
        self.transport_profile = transport_profile
        self.transport_seconds = (PHYSICAL_UART_TRANSPORT if transport_profile == 'uart-115200-v2'
                                  else TRANSPORT_SECONDS[environment])
        self.source_id, self.cpus, self.environment = source_id, cpus, environment
        self.raw, self.partial = bytearray(), b''
        self.offset = 0
        self.requests, self.info, self.result = [], None, None
        self.stage, self.sequence, self.ack_end = 'BOOT', 0, None
        self.tx, self.sent, self.next_byte_ns = b'', 0, 0
        self.deadline = None  # Physical preparation time is not a boot timeout.

    def begin(self, sequence, stage):
        require(self.sent == len(self.tx), 'WORKLOAD_TX_OVERLAP')
        nonce = secrets.token_hex(16)
        session = '0' * 16 if stage == 'HELLO' else self.info['session']
        self.tx = encode(session, sequence, nonce)
        self.sent = 0
        self.sequence, self.stage = sequence, stage
        self.requests.append(dict(sequence=sequence, session=session, nonce=nonce,
                                  tx_hex=self.tx.hex(), rx_offset=len(self.raw),
                                  tx_start_ns=0, tx_end_ns=0))
        self.deadline = time.monotonic() + 15

    def transmit(self, write):
        now = time.monotonic_ns()
        if self.sent == len(self.tx) or now < self.next_byte_ns:
            return
        if not self.sent:
            self.requests[-1]['tx_start_ns'] = now
        require(write(self.tx[self.sent:self.sent + 1]) == 1, 'WORKLOAD_SHORT_TX')
        self.sent += 1
        self.next_byte_ns = time.monotonic_ns() + 2000000
        if self.sent == len(self.tx):
            self.requests[-1]['tx_end_ns'] = time.monotonic_ns()

    def feed(self, data):
        # Opening the physical FTDI can supply an idle NUL prefix while the i9
        # is still running its host system. Retain those bytes, but they are not a boot witness.
        # Once any non-NUL arrives, the original 240-second budget is fixed.
        if data and self.deadline is None and (self.environment != 'physical' or data.strip(b'\0')):
            self.deadline = time.monotonic() + 240
        self.raw.extend(data)
        require(len(self.raw) <= 128 * 1024 * 1024, 'WORKLOAD_RAW_CAP')
        buf = self.partial + data
        require(not re.search(rb'\[PANIC|KERNEL PANIC|\[WORKLOAD_RX\] FAIL|@H2 ', buf),
                'WORKLOAD_RUNTIME_FAILURE')
        *lines, self.partial = buf.split(b'\n')
        require(len(self.partial) <= 16384, 'WORKLOAD_LINE_CAP')
        for raw in lines:
            start, self.offset = self.offset, self.offset + len(raw) + 1
            line = raw.removesuffix(b'\r')
            if b'@W' not in line:
                continue
            fields, trailer = checked_line(line)
            kind = fields[1]
            if self.stage == 'BOOT':
                require(kind == 'B', 'WORKLOAD_FIRST_CONTROL')
                self.info = boot(bytes(self.raw[:self.offset]), self.source_id, self.cpus)
                self.begin(0, 'HELLO')
                continue
            require(self.stage != 'DONE' and self.sent == len(self.tx), 'WORKLOAD_UNSOLICITED_CONTROL')
            request = self.requests[-1]
            require(fields[2:6] == [self.info['session'], request['nonce'],
                    self.tx[-9:-1].decode(), str(self.sequence)], 'WORKLOAD_LIVE_CORRELATION')
            if self.stage == 'HELLO':
                expected = {k: v for k, v in self.info.items() if k != 'session'}
                require(kind == 'H' and len(fields) == 16 and features(fields[6:13]) == expected and
                        fields[13:] == [str(len(self.tx)), '0', '0'], 'WORKLOAD_LIVE_HELLO')
                self.begin(1, 'ACK')
            elif self.stage == 'ACK':
                require(kind == 'A' and len(fields) == 8 and
                        ' '.join(fields[6:]) == COMMANDS[self.sequence - 1], 'WORKLOAD_LIVE_ACK')
                self.ack_end, self.stage = self.offset, 'WORKLOAD'
                self.deadline = time.monotonic() + self.transport_seconds[self.sequence - 1]
            elif self.stage == 'WORKLOAD':
                require(kind == 'E' and len(fields) == 8 and fields[6:] == ['0', '1'],
                        'WORKLOAD_LIVE_HANDLER')
                require(self.raw[start - 2:start] == b'\r\n', 'WORKLOAD_LIVE_BOUNDARY')
                payload = self.raw[self.ack_end:start - 2]
                require(len(payload) == trailer['bytes'] and crc(payload) == trailer['crc'],
                        'WORKLOAD_LIVE_STREAM')
                if self.sequence < 3:
                    self.begin(self.sequence + 1, 'ACK')
                else:
                    self.begin(0, 'STATS')
            elif self.stage == 'STATS':
                require(kind == 'S', 'WORKLOAD_LIVE_STATS')
                self.result = envelope(bytes(self.raw[:self.offset]), self.source_id, self.cpus, self.requests)
                self.stage = 'DONE'
            else:
                raise ValueError('WORKLOAD_UNEXPECTED_CONTROL')

    def check(self):
        require(self.stage == 'DONE' or self.deadline is None or time.monotonic() < self.deadline,
                'WORKLOAD_TIMEOUT_' + self.stage)

    def receipt(self):
        result = dict(schema=1, profile='W1_THREE_WORKLOADS_V1', stage=self.stage,
                    source_id=self.source_id, cpus=self.cpus, environment=self.environment,
                    transport_seconds=self.transport_seconds,
                    requests=self.requests, result=self.result)
        if self.transport_profile != 'legacy':
            result['transport_profile'] = self.transport_profile
        return result
