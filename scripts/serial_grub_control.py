"""One-reader GRUB selection followed by the existing W1 controller.

GRUB requests never count as W1 input. The kernel's original five correlated
requests, raw streams and deadlines remain independently replayable.
"""
import re
import secrets
import time
from serial_workload_control import Live as WorkloadLive, require

ROLES = {'c3', 'current', 'prebalance', 'postbalance', 'production'}
THERMAL_WINDOWS = {'baseline-36-46': (36000, 46000), 'grub-50-56': (50000, 56000)}
ANSI = re.compile(rb'\x1b(?:\[[0-?]*[ -/]*[@-~]|\][^\x07]*\x07|[()][A-Z0-9]|[=>])')


def package_temperature(target, status):
    tj = (target >> 16) & 255
    delta = (status >> 16) & 127
    require(50 <= tj <= 125 and status & (1 << 31) and not status & 0x10 and delta <= tj,
            'GRUB_THERMAL_INVALID')
    return (tj - delta) * 1000


class Live:
    def __init__(self, source_id, cpus, environment, role, identity, resume=False, thermal=False,
                 thermal_window='baseline-36-46', transport_profile='legacy'):
        require(role in ROLES and re.fullmatch('[0-9a-f]{16}', identity) and
                re.fullmatch('[0-9a-f]{16}', source_id), 'GRUB_ARGUMENTS')
        require(not thermal or environment == 'physical', 'GRUB_PHYSICAL_THERMAL_ONLY')
        require(thermal_window in THERMAL_WINDOWS and
                (thermal or thermal_window == 'baseline-36-46'), 'GRUB_THERMAL_WINDOW')
        self.thermal_window = thermal_window
        self.thermal_range = THERMAL_WINDOWS[thermal_window]
        require(role != 'production' or transport_profile == 'legacy', 'GRUB_PRODUCTION_TRANSPORT')
        self.inner = None if role == 'production' else WorkloadLive(source_id, cpus, environment, transport_profile)
        self.role, self.identity, self.source_id = role, identity, source_id
        self.cpus, self.environment, self.thermal = cpus, environment, thermal
        self.resume = resume
        self.phase = 'RESUME' if resume else 'MENU'
        self.raw = bytearray()
        self.tx, self.sent, self.next_byte_ns = b'', 0, 0
        self.operations, self.samples = [], []
        self.nonce = secrets.token_hex(16)
        self.last_rx = self.phase_started = time.monotonic()
        self.deadline = None
        self.confirmed = False
        self.temperature_started = None
        self.in_range = 0
        self.production_done = False

    @property
    def stage(self):
        if not self.confirmed:
            return 'GRUB_' + self.phase
        return self.inner.stage if self.inner else 'DONE' if self.production_done else 'PRODUCTION_BOOT'

    def queue(self, command, phase):
        require(self.sent == len(self.tx), 'GRUB_TX_OVERLAP')
        self.tx, self.sent = command, 0
        self.phase, self.phase_started = phase, time.monotonic()
        self.operations.append(dict(phase=phase, tx_hex=command.hex(), rx_offset=len(self.raw),
                                    tx_start_ns=0, tx_end_ns=0))

    def transmit(self, write):
        now = time.monotonic()
        if self.confirmed:
            if self.inner:
                self.inner.transmit(write)
            return
        if self.phase in ('MENU_SEEN', 'RESUME') and now - self.last_rx >= .3:
            # Clear the line after entering the command editor. This also
            # safely handles a GRUB editor already open on an explicit resume.
            self.queue(b'c\x15\r', 'EDITOR')
        elif self.phase == 'THERMAL_WAIT' and now - self.phase_started >= 1:
            token = self.nonce[:16] + '_' + str(len(self.samples))
            self.queue(('hobbyos_temperature ' + token + '\r').encode(), 'THERMAL')
        tick = time.monotonic_ns()
        if self.sent == len(self.tx) or tick < self.next_byte_ns:
            return
        if not self.sent:
            self.operations[-1]['tx_start_ns'] = tick
        require(write(self.tx[self.sent:self.sent+1]) == 1, 'GRUB_SHORT_TX')
        self.sent += 1
        self.next_byte_ns = time.monotonic_ns() + 2000000
        if self.sent == len(self.tx):
            self.operations[-1]['tx_end_ns'] = time.monotonic_ns()

    def boot(self):
        self.queue(('hobbyos_' + self.role + ' ' + self.nonce + '\r').encode(), 'SELECT')

    def feed(self, data):
        now = time.monotonic()
        if data:
            self.last_rx = now
            if self.deadline is None and (self.environment != 'physical' or data.strip(b'\0')):
                self.deadline = now + 240
        self.raw.extend(data)
        require(len(self.raw) <= 128 * 1024 * 1024, 'GRUB_RAW_CAP')
        if not self.confirmed:
            require(len(self.raw) <= 1024 * 1024, 'GRUB_MENU_CAP')
            text = ANSI.sub(b'', bytes(self.raw)).replace(b'\r', b'')
            ready = re.findall(rb'HOBBYOS_GRUB_READY_([0-9a-f]{16})', text)
            require(all(v.decode() == self.identity for v in ready) and len(ready) <= 1,
                    'GRUB_WRONG_OR_REPEATED_MENU')
            if ready and self.phase == 'MENU':
                self.phase, self.phase_started = 'MENU_SEEN', now
            if self.sent == len(self.tx):
                # Restrict replies to bytes received after this request began.
                start = self.operations[-1]['rx_offset'] if self.operations else 0
                tail = ANSI.sub(b'', bytes(self.raw[start:])).replace(b'\r', b'')
                if self.phase == 'EDITOR' and b'grub> ' in tail:
                    self.queue(('echo HOBBYOS_GRUB_SESSION ' + self.nonce + ' $hobbyos_menu_id\r').encode(), 'IDENTIFY')
                elif self.phase == 'IDENTIFY':
                    expected = ('HOBBYOS_GRUB_SESSION ' + self.nonce + ' ' + self.identity).encode()
                    if expected in tail:
                        if self.thermal:
                            self.temperature_started = now
                            self.phase, self.phase_started = 'THERMAL_WAIT', now - 1
                        else:
                            self.boot()
                elif self.phase == 'THERMAL':
                    token = self.nonce[:16] + '_' + str(len(self.samples))
                    match = re.search(rb'HOBBYOS_GRUB_TEMP ' + token.encode() + rb' (?:0x)?([0-9a-fA-F]+) (?:0x)?([0-9a-fA-F]+)[ \t]*\n', tail)
                    if match:
                        target, status = (int(v, 16) for v in match.groups())
                        temp = package_temperature(target, status)
                        self.samples.append(dict(target=target, status=status, millidegrees_c=temp,
                                                 monotonic_ns=time.monotonic_ns(), rx_offset=len(self.raw)))
                        low, high = self.thermal_range
                        self.in_range = self.in_range + 1 if low <= temp <= high else 0
                        if self.in_range == 3:
                            self.boot()
                        else:
                            self.phase, self.phase_started = 'THERMAL_WAIT', now
                elif self.phase == 'SELECT':
                    expected = ('HOBBYOS_GRUB_BOOT ' + self.nonce + ' ' + self.role + ' ' + self.source_id).encode()
                    if expected in tail:
                        self.confirmed = True
                        self.phase = 'KERNEL'
            require(self.confirmed or b'@W1 B ' not in self.raw, 'GRUB_UNCONFIRMED_KERNEL')
        if self.inner:
            self.inner.feed(data)
        elif self.confirmed:
            expected = ('[BOOT][IMAGE] schema=2 profile=production source=' + self.source_id + ' rx=0').encode()
            if expected in self.raw and (f'[BOOT][RUNTIME_READY] PASS cpus={self.cpus}/{self.cpus}').encode() in self.raw and b'[BOOT][TEST_READY] PASS autorun=0 selftests=0' in self.raw:
                self.production_done = True

    def check(self):
        now = time.monotonic()
        require(self.stage == 'DONE' or self.deadline is None or now < self.deadline or
                (self.confirmed and self.inner is not None), 'GRUB_BOOT_TIMEOUT')
        if not self.confirmed and self.phase != 'MENU':
            require(now - self.phase_started < 60, 'GRUB_PHASE_TIMEOUT_' + self.phase)
            require(self.temperature_started is None or now - self.temperature_started < 60,
                    'GRUB_THERMAL_TIMEOUT')
        if self.inner:
            self.inner.check()

    def receipt(self):
        r = self.inner.receipt() if self.inner else dict(schema=1, profile='GRUB_PRODUCTION_BOOT',
            source_id=self.source_id, cpus=self.cpus, environment=self.environment)
        r.update(stage=self.stage, grub=dict(role=self.role, identity=self.identity, confirmed=self.confirmed,
            resume=self.resume, operations=self.operations, thermal_samples=self.samples,
            thermal_range_millidegrees_c=list(self.thermal_range) if self.thermal else None))
        if self.thermal_window != 'baseline-36-46':
            r['grub']['thermal_window'] = self.thermal_window
        return r
