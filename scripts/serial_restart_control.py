"""One terminal reset, bound to retained W1 bytes and a successful replay."""
import hashlib
import json
from pathlib import Path
import re
import secrets
import time
import zlib
from serial_workload_control import envelope, require


def checked(line):
    head, crc = line.rstrip(b'\r').rsplit(b' ', 1)
    require(re.fullmatch(rb'[0-9a-f]{8}', crc) and int(crc, 16) == zlib.crc32(head), 'RESTART_CRC')
    return head.decode('ascii').split()


class Live:
    def __init__(self, previous, replay_path, source_id, menu_id, manual_menu=False):
        require(re.fullmatch('[0-9a-f]{16}', menu_id), 'RESTART_MENU_ID')
        previous, replay_path = Path(previous), Path(replay_path)
        raw = (previous/'boot.log').read_bytes()
        control = json.loads((previous/'control.json').read_text())
        replay = json.loads(replay_path.read_text())
        exit_record = json.loads((previous/'exit.json').read_text())
        require(exit_record['rc'] == 0 and exit_record['failure'] is None and
                not exit_record['cleanup_failures'] and exit_record['bytes'] == len(raw) and
                control['stage'] == 'DONE', 'RESTART_CAPTURE_NOT_CLOSED')
        transport = envelope(raw, source_id, control['cpus'], control['requests'])
        require(transport == control['result'], 'RESTART_TRANSPORT_DIFFERS')
        require(replay['source_id'] == source_id and replay['serial_sha256'] == hashlib.sha256(raw).hexdigest() and
                replay['serial_bytes'] == len(raw) and replay['status'] in
                ('PASS_ADAPTED_REFERENCE_THREE_WORKLOADS_AND_REPLAY', 'PASS_CURRENT_THREE_WORKLOADS_AND_REPLAY') and
                len(replay['workloads']) == 3 and all(w['functional_status'] == w['coverage_status'] == 'PASS' for w in replay['workloads']),
                'RESTART_REPLAY_NOT_PASS')
        records = re.findall(rb'^@R1 B [^\n]+', raw, re.M)
        require(len(records) == 1, 'RESTART_TERMINAL_ANNOUNCEMENT')
        fields = checked(records[0])
        token = control['requests'][-1]['nonce']
        require(fields == ['@R1','B',transport['session'],token,source_id], 'RESTART_TERMINAL_BINDING')
        self.nonce = secrets.token_hex(16)
        while self.nonce == token:
            self.nonce = secrets.token_hex(16)
        head = ('@R1 ' + self.nonce + ' ' + transport['session'] + ' ' + token).encode()
        self.tx = head + (' %08x\r' % zlib.crc32(head)).encode()
        self.session, self.menu_id = transport['session'], menu_id
        self.source_id, self.previous_sha = source_id, hashlib.sha256(raw).hexdigest()
        self.replay_sha = hashlib.sha256(replay_path.read_bytes()).hexdigest()
        self.sent, self.next_byte_ns = 0, 0
        self.stage, self.deadline = 'ACK', None
        self.raw, self.partial = bytearray(), b''
        self.start_ns = self.end_ns = 0
        self.ack_offset = None
        self.parsed_offset = 0
        self.manual_menu = manual_menu
        self.manual_ack_time = None

    def transmit(self, write):
        tick = time.monotonic_ns()
        if self.sent == len(self.tx) or tick < self.next_byte_ns:
            return
        if not self.sent:
            self.start_ns, self.deadline = tick, time.monotonic() + 15
        require(write(self.tx[self.sent:self.sent+1]) == 1, 'RESTART_SHORT_TX')
        self.sent += 1
        self.next_byte_ns = time.monotonic_ns() + 2000000
        if self.sent == len(self.tx):
            self.end_ns = time.monotonic_ns()

    def feed(self, data):
        self.raw.extend(data)
        require(len(self.raw) <= 1024 * 1024, 'RESTART_RAW_CAP')
        buf = self.partial + data
        require(not re.search(rb'\[R1\] (?:FAIL|REFUSED)|\[PANIC|KERNEL PANIC', buf), 'RESTART_FAILURE')
        *lines, self.partial = buf.split(b'\n')
        require(len(self.partial) <= 16384, 'RESTART_LINE_CAP')
        for line in lines:
            self.parsed_offset += len(line) + 1
            if line.startswith(b'@R1 '):
                require(self.stage == 'ACK' and self.sent == len(self.tx), 'RESTART_UNSOLICITED_ACK')
                require(checked(line) == ['@R1','A',self.session,self.nonce,self.tx[-9:-1].decode()], 'RESTART_ACK_BINDING')
                self.ack_offset = self.parsed_offset
                self.stage, self.deadline = 'GRUB', time.monotonic() + 240
                if self.manual_menu:
                    # An ACK proves acceptance, not arrival at the menu. Keep
                    # observing beyond the kernel's bounded UART-drain period
                    # so a terminal failure cannot be mistaken for completion.
                    self.manual_ack_time = time.monotonic()
                    self.stage = 'MANUAL_MENU_WAIT'
        ready = list(re.finditer(rb'HOBBYOS_GRUB_READY_([0-9a-f]{16})', self.raw))
        if ready:
            require(self.stage in ('GRUB', 'DONE', 'MANUAL_MENU_WAIT') and len(ready) == 1 and
                    ready[0][1].decode() == self.menu_id and self.ack_offset is not None and
                    ready[0].start() >= self.ack_offset,
                    'RESTART_WRONG_OR_UNACKNOWLEDGED_BOOT')
            if not self.manual_menu:
                self.stage = 'DONE'

    def check(self):
        if self.stage == 'MANUAL_MENU_WAIT' and time.monotonic() - self.manual_ack_time >= 2:
            self.stage = 'DONE'
        require(self.stage == 'DONE' or self.deadline is None or time.monotonic() < self.deadline,
                'RESTART_TIMEOUT_' + self.stage)

    def receipt(self):
        result = dict(schema=1, profile='R1_TERMINAL_RESET_TO_GRUB', stage=self.stage,
            source_id=self.source_id, session=self.session, nonce=self.nonce,
            previous_serial_sha256=self.previous_sha, previous_replay_sha256=self.replay_sha,
            menu_id=self.menu_id, tx_hex=self.tx.hex(), tx_start_ns=self.start_ns,
            tx_end_ns=self.end_ns, ack_offset=self.ack_offset)
        if self.manual_menu:
            result.update(profile='R1_TERMINAL_RESET_ACK_OPERATOR_MENU',
                          menu_return_observed=False, next_boot_requires_operator=True,
                          post_ack_observation_seconds=2)
        return result
