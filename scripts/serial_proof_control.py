"""Strict H2 envelope for schema-6 raw proofs; no timing acceptance here."""
import re
import secrets
import time
from serial_session import boot_hello, checked_line, encode, number, parse_features, require

TAG = 'H2_PROOF_CONTROL_V1'
COMMANDS = ('@2?', 'irqlatency reference', '@2#')


def envelope(data, build_id, requests):
    require(isinstance(requests, list) and len(requests) == 3, 'PROOF_TX_RECEIPTS')
    rows = []
    offset = 0
    for raw in data.splitlines(keepends=True):
        line = raw.rstrip(b'\r\n')
        if b'@H' in line:
            require(line.startswith(b'@H2 '), 'PROOF_DAMAGED_CONTROL')
            rows.append((offset, offset+len(raw), checked_line(line)))
        offset += len(raw)
    require([r[2][1] for r in rows] == ['B', 'H', 'A', 'Q', 'E', 'S'], 'PROOF_CONTROL_SEQUENCE')
    b, h, a, q, e, s = (r[2] for r in rows)
    hello = parse_features(b[2], b[3:])
    require(hello['next'] == 1, 'PROOF_FIRST_COMMAND')
    require(h[2] == hello['session'] and parse_features(h[2], h[6:]) == hello,
            'PROOF_FRESH_HELLO')
    require(len({h[3], a[3], s[3]}) == 3, 'PROOF_NONCE_REUSE')
    require(q[2:6] == e[2:6] == a[2:6] and not a[6:], 'PROOF_REQUEST_CORRELATION')
    for index, (command, reply, row_index) in enumerate(zip(COMMANDS, (h, a, s), (1, 2, 5))):
        tx, seq, checksum = encode({'command': command}, hello, reply[3])
        require(reply[2] == hello['session'] and reply[4] == checksum and
                number(reply[5]) == seq, 'PROOF_REQUEST_CRC')
        receipt = requests[index]
        require(receipt['command'] == command and receipt['nonce'] == reply[3] and
                receipt['tx_hex'] == tx.hex() and isinstance(receipt['rx_offset'], int) and
                rows[(0, 1, 4)[index]][1] <= receipt['rx_offset'] <= rows[row_index][0] and
                0 < receipt['tx_start_ns'] <= receipt['tx_end_ns'] and
                (not index or requests[index-1]['tx_end_ns'] < receipt['tx_start_ns']),
                'PROOF_TX_RECEIPT_MISMATCH')
    require(len(q[6:]) == 5 and q[6:8] == [TAG, build_id] and
            all(number(v) > 0 for v in q[8:]), 'PROOF_QUIESCENCE_WITNESS')
    require(len(e[6:]) == 6 and e[6] in ('0', '1') and
            e[7:] == ['0', '0', '00000000', '0', '1'], 'PROOF_HANDLER_RESULT')
    require(len(s[6:]) == 6 and s[7:] == ['0', '0', '0', '1', '0'] and
            number(s[6]) == sum(len(bytes.fromhex(r['tx_hex'])) for r in requests),
            'PROOF_RECEIVER_RESUME')
    begin = [m.start() for m in re.finditer(rb'^\[PHYSICAL_LATENCY\]\[BEGIN\] ', data, re.M)]
    end = [m.start() for m in re.finditer(rb'^\[PHYSICAL_LATENCY\]\[END\] ', data, re.M)]
    require(len(begin) == len(end) == 1 and rows[3][1] <= begin[0] < end[0] < rows[4][0],
            'PROOF_CONTROL_BOUNDARIES')
    require(data.count(b'[SERIAL] ready io=') == 1 and
            b'[SERIAL] disabled' not in data and b'[PANIC' not in data and
            b'KERNEL PANIC' not in data, 'PROOF_CONTROL_BOOT')
    return dict(profile=TAG, session=hello['session'], source_id=hello['build'],
                port=hello['port'], request_id=a[3], request_crc=a[4], sequence=number(a[5]),
                reader_id=number(q[8]), reader_generation=number(q[9]), wait_generation=number(q[10]),
                handler=int(e[6]), completed=1, receiver_resumed=True)


class Live:
    """Three fixed requests, each sent once by the capture's picocom PTY."""
    def __init__(self, source_id, proof_id):
        require(all(re.fullmatch('[0-9a-f]{16}', x) and int(x, 16)
                    for x in (source_id, proof_id)), 'PROOF_IDENTITIES')
        self.source_id, self.proof_id = source_id, proof_id
        self.raw, self.partial = bytearray(), b''
        self.requests, self.hello, self.result = [], None, None
        self.stage, self.proof_stage = 'BOOT', 0
        self.tx, self.sent, self.next_byte_ns = b'', 0, 0
        self.deadline = time.monotonic() + 1800

    def begin(self, command, stage):
        require(self.sent == len(self.tx), 'PROOF_TX_OVERLAP')
        nonce = secrets.token_hex(16)
        self.tx, _, _ = encode({'command': command}, self.hello, nonce)
        self.sent = 0
        self.requests.append(dict(command=command, nonce=nonce, tx_hex=self.tx.hex(),
                                  rx_offset=len(self.raw), tx_start_ns=0, tx_end_ns=0))
        self.stage, self.deadline = stage, time.monotonic() + 15

    def transmit(self, write):
        now = time.monotonic_ns()
        if self.sent == len(self.tx) or now < self.next_byte_ns:
            return
        if not self.sent:
            self.requests[-1]['tx_start_ns'] = now
        require(write(self.tx[self.sent:self.sent+1]) == 1, 'PROOF_SHORT_TX')
        self.sent += 1
        self.next_byte_ns = time.monotonic_ns() + 2000000
        if self.sent == len(self.tx):
            self.requests[-1]['tx_end_ns'] = time.monotonic_ns()

    def feed(self, data):
        self.raw.extend(data)
        require(len(self.raw) <= 128*1024*1024, 'PROOF_RX_CAP')
        if self.stage == 'BOOT':
            require(len(self.raw) <= 2*1024*1024, 'PROOF_BOOT_CAP')
            if b'@H2 B ' in self.raw and b'hobby> ' in self.raw:
                self.hello = boot_hello(bytes(self.raw))
                require(self.hello['build'] == self.source_id and self.hello['next'] == 1 and
                        b'[BOOT][TEST_READY] PASS autorun=0 selftests=0' in self.raw,
                        'PROOF_CANDIDATE_BOOT')
                self.begin('@2?', 'HELLO')
            return
        require(self.stage != 'DONE' or b'@H' not in data, 'PROOF_AFTER_COMPLETION')
        buf = self.partial + data
        *lines, self.partial = buf.split(b'\n')
        require(len(self.partial) <= 8192 and b'[PANIC' not in buf and b'KERNEL PANIC' not in buf,
                'PROOF_STREAM_DAMAGED')
        for line in lines:
            line = line.removesuffix(b'\r')
            if b'@H' not in line:
                continue
            require(line.startswith(b'@H2 '), 'PROOF_CONTROL_DAMAGED')
            row = checked_line(line)
            request = self.requests[-1]
            _, seq, checksum = encode({'command': request['command']}, self.hello, request['nonce'])
            require(self.sent == len(self.tx) and row[2:6] ==
                    [self.hello['session'], request['nonce'], checksum, str(seq)],
                    'PROOF_LIVE_CORRELATION')
            kind = row[1]
            if self.stage == 'HELLO':
                require(kind == 'H' and parse_features(row[2], row[6:]) == self.hello,
                        'PROOF_LIVE_HELLO')
                self.begin('irqlatency reference', 'PROOF')
            elif self.stage == 'PROOF':
                if self.proof_stage == 0:
                    require(kind == 'A' and len(row) == 6, 'PROOF_LIVE_ACK')
                elif self.proof_stage == 1:
                    require(kind == 'Q' and len(row) == 11 and row[6:8] == [TAG, self.proof_id]
                            and all(number(x) > 0 for x in row[8:]), 'PROOF_LIVE_QUIESCENCE')
                    self.deadline = time.monotonic() + 7200
                else:
                    require(self.proof_stage == 2 and kind == 'E' and len(row) == 12 and
                            row[6] in ('0', '1') and row[7:] == ['0','0','00000000','0','1'] and
                            b'[PHYSICAL_LATENCY][END] version=6 ' in self.raw,
                            'PROOF_LIVE_END')
                    self.begin('@2#', 'STATS')
                self.proof_stage += 1
            elif self.stage == 'STATS':
                require(kind == 'S', 'PROOF_LIVE_STATS')
                self.result = envelope(bytes(self.raw), self.proof_id, self.requests)
                self.stage = 'DONE'
            else:
                raise ValueError('PROOF_UNEXPECTED_CONTROL')

    def check(self):
        require(self.stage == 'DONE' or time.monotonic() < self.deadline,
                'PROOF_TIMEOUT_' + self.stage)

    def receipt(self):
        return dict(schema=1, stage=self.stage, source_id=self.source_id, proof_id=self.proof_id,
                    requests=self.requests, result=self.result)
