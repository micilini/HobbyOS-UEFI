"""Restricted H2 controller for an already authorized platform laboratory boot.

No endpoint or GRUB control. The owner verifies image hashes, selection and
the physical session, then feeds the entire transcript (including GRUB).
Call check() even when idle and transmit(write) frequently. The callback
receives at most a single byte. Time is supplied in monotonic nanoseconds.
An exception poisons this boot. There is no resend or free-form command API.

Use Candidate.selected(bindings, selection, build, port), then construct Live
with that candidate and the selection's nonce. On migration pass apics in slot
order and pair as two APIC IDs. The wire command uses the verified slot numbers.
VirtualPilot and replay_virtual default to four-CPU QEMU guests. Pass
apics=tuple(range(24)) explicitly for a separate SMP24 virtual receipt.

Physical actions are external. Confirm "unplugged" only after removal, or
"unplugged-left" after removal and one short left-arrow tap when keyboard=True.
Confirm "reconnected" after reconnection and settling. The counters attest
one USB event, while the operator identifies which key was pressed.

At DONE, save bytes(raw) and receipt() together. Use replay with the original
independent authorization inputs and command_windows for raw evidence readers.
This controller verifies the wire and operational prerequisites. Measurement
acceptance, media identity and a persistent list of spent selections belong to
the collector. Restart requires opt-in and a separate post-verification call.
"""
from dataclasses import asdict, dataclass
from hashlib import sha256
import json
import re
import struct
import time
import zlib

from serial_session import Decoder, checked_line, crc, number, parse_features, require

LAB = ("cpu", "pci", "diag", "usbdiag", "usbdiag", "usbdiag",
       "taskmantest live load", "mem", "taskmantest churn-start 512", "mem",
       "taskmantest churn-status wait", "taskmantest churn-stop", "taskdiag input")
LIVE = LAB[6]
NS = 1_000_000_000
PACE = 2_000_000
MAX_RX = 64 << 20
ANSI = re.compile(rb"\x1b(?:\[[0-?]*[ -/]*[@-~]|\][^\x07]*\x07|[()][A-Z0-9]|[=>])")
USED_BOOTS = set()


def digest(data):
    return sha256(data).hexdigest()


def identity(text, digits):
    return isinstance(text, str) and re.fullmatch("[0-9a-f]{%d}" % digits, text) and int(text, 16)


@dataclass(frozen=True)
class Candidate:
    role: str
    menu: str
    kernel: str
    build: str
    port: int
    nonce: str

    def __post_init__(self):
        require(self.role in ("laboratory", "migration"), "PROFILE")
        require(identity(self.menu, 64) and identity(self.kernel, 64) and
                identity(self.build, 16) and identity(self.nonce, 16), "CANDIDATE")
        require(type(self.port) is int and 0 < self.port <= 0xfff8 and not self.port % 8, "PORT")

    @classmethod
    def selected(cls, bindings, selection, build, port):
        """Bind the verified menu and kernel to the collector's confirmed selection."""
        role = selection["role"]
        candidate = cls(role, selection["menu"], selection["kernel"], build, port, selection["nonce"])
        require(bindings["id"] == candidate.menu and identity(selection["nonce"], 16), "SELECTION")
        images = {key: bindings["stage"]["HobbyOS/roles/" + key + "/kernel.elf"]
                  for key in ("laboratory", "migration", "production")}
        require(all(identity(h, 64) for h in images.values()) and
                len({h[:16] for h in images.values()}) == 3 and
                images[role] == candidate.kernel, "IMAGE")
        return candidate


def numeric(line, prefix):
    require(line.startswith(prefix + " "), "FIELD_PREFIX")
    result = {}
    for token in line[len(prefix)+1:].split(" "):
        k, sep, v = token.partition("=")
        require(sep and re.fullmatch("[a-z0-9_]+", k) and k not in result, "FIELD")
        result[k] = number(v, signed=k == "delta")
    return result


def topology(lines, apics):
    """Authorize the planned slots from the just-completed cpu command alone."""
    summary, rows, count = None, [], None
    for line in lines:
        if "[CPU][SUMMARY]" in line:
            m = re.fullmatch(r"\[CPU\]\[SUMMARY\] PASS .* logical_cpus=([1-9]\d*) long_mode=1 .*", line)
            require(m and count is None, "CPU_SUMMARY")
            count = int(m[1])
        elif "[CPU_TOPOLOGY][SUMMARY]" in line:
            require(count and summary is None, "TOPOLOGY_ORDER")
            summary = numeric(line, "[CPU_TOPOLOGY][SUMMARY]")
            require(summary.get("cpus") == count and summary.get("schema") == 1 and
                    summary.get("generation") == 1, "TOPOLOGY_SUMMARY")
        elif "[CPU_TOPOLOGY][CPU]" in line:
            row = numeric(line, "[CPU_TOPOLOGY][CPU]")
            require(summary and row.get("slot") == len(rows) and row.get("schema") == 1 and
                    row.get("generation") == 1 and row.get("bsp") == int(not rows)
                    and "apic" in row and row["apic"] not in rows, "CPU_SLOT")
            if apics:
                require(row.get("reason") == 0 and row.get("source") in (1, 2), "CPU_SOURCE")
            rows.append(row["apic"])
    require(count and count == len(rows) and (not apics or tuple(rows) == apics), "CPU_MAP")
    return rows


def migration_payload(lines, slots, pair, population):
    """Check the sealed migration wire ABI before the separate measurement review."""
    data = bytearray()
    records = [v for v in lines if "[MIGRATION]" in v]
    require(records and records[0] == "[MIGRATION] BEGIN", "MIGRATION_BEGIN")
    for line in records[1:-1]:
        m = re.fullmatch(r"\[MIGRATION\]\[RAW\] offset=(\d+) data=([a-f0-9]+)", line)
        require(m and m[1] == str(len(data)) and len(m[2]) == 2*min(64, 11056-len(data)), "MIGRATION_BLOCK")
        data.extend(bytes.fromhex(m[2]))
    require(len(data) == 11056 and records[-1] ==
            f"[MIGRATION] COMPLETE bytes=11056 crc={zlib.crc32(data):x}", "MIGRATION_CRC")
    words = struct.unpack("<1382Q", data)
    require(words[:3] == (1, 11056, population) and words[10] == 0 and
            words[12:18] == (16384, 524288, 4096, 10, 8, 1) and
            (words[18], words[31]) == slots and (words[19], words[32]) == pair, "MIGRATION_PAIR")
    roles = {44: "supervisor", 46: "migrant", 48: "occupant", 50: "occupant"}
    for group in range(4):
        offset = 52 + group*278
        roles[offset+2] = "runner"
        if group % 2:
            roles[offset+4] = "neighbor"
    workers = {words[p]: (words[p+1], "probe-"+role) for p, role in roles.items()}
    require(len(workers) == 10 and min(workers) and len({life for life, _ in workers.values()}) == 10
            and all(life for life, _ in workers.values()), "WORKER_IDS")
    return workers


def retired(lines, workers, cpus):
    born, freed, gone, requests = set(), set(), set(), set()
    for line in lines:
        birth = re.match(r"^\[TASK\]\[CREATE\] id=(\d+) name=(probe-\S+) ", line)
        release = re.match(r"^\[REAPER\] FREE id=(\d+) ", line)
        retire = re.match(r"^\[STACK_GUARD\]\[RETIRE\] .* task=(\d+) lifecycle=(\d+) ", line)
        if birth:
            tid = int(birth[1])
            require(tid in workers and workers[tid][1] == birth[2] and tid not in born, "WORKER_BIRTH")
            born.add(tid)
        if release and int(release[1]) in workers:
            tid = int(release[1])
            require(tid in born and tid not in freed and " reason=NORMAL " in line, "WORKER_FREE")
            freed.add(tid)
        if retire and int(retire[1]) in workers:
            tid = int(retire[1])
            body, _, check = line.rpartition(" crc=")
            ack = re.search(r" bytes=16384 request=([1-9]\d*) requested=([0-9a-f]+) "
                            r"acknowledged=([0-9a-f]+) status=COMPLETE$", body)
            require(tid in freed and tid not in gone and int(retire[2]) == workers[tid][0] and
                    ack and ack[1] not in requests and int(ack[2], 16) == int(ack[3], 16) == (1 << cpus)-1
                    and check == crc(body.encode()), "WORKER_RETIRE")
            requests.add(ack[1])
            gone.add(tid)
    return len(gone) == 10


def keyboard_progress(before, after, first, second):
    """One short physical press while the owner's other hub is unplugged."""
    require(len(first) == len(second) == 1 and first.keys() == second.keys(), "KEYBOARD_PATH")
    stable = ("usb_drops", "usb_invalid", "usb_stale", "usb_repeats",
              "usb_attach", "usb_detach", "ps2_events")
    require(all(key in before and key in after for key in (*stable, "usb_reports", "usb_events")),
            "KEYBOARD_COUNTERS")
    path, = first
    reports = second[path] - first[path]
    require(reports >= 2 and after["usb_reports"] - before["usb_reports"] == reports and
            after["usb_events"] == before["usb_events"]+1, "KEYBOARD_PROGRESS")
    for field in stable:
        require(after[field] == before[field], "KEYBOARD_"+field)
    return dict(events=1, reports=reports, before=before, after=after)


def usb_snapshot(lines, output):
    """A raw, single-write USB record can follow part of an unrelated log.

    Keep the raw bytes intact. Match each complete record against its ordered,
    shell-only console projection, whose blocks and CRC were checked at E.
    """
    expected, keyboards, slots, controllers = [], {}, set(), set()
    for line in lines:
        if "[USB_DEVICE]" in line:
            device = line[line.index("[USB_DEVICE]"):]
            m = re.fullmatch(r"\[USB_DEVICE\] hc=(\d+) root=(\d+) generation=(\d+) parent=(\d+) "
                             r"port=(\d+) slot=(\d+) life=(\d+) vid=([0-9a-f]{4}) pid=([0-9a-f]{4}) "
                             r"speed=([1-5]) tt_slot=\d+ tt_port=\d+ driver=(hub|keyboard|unsupported) "
                             r"reports=(\d+) protocol=([23]) device_class=(\d+) control_blocked=0", device)
            require(m and int(m[14]) < 256 and (int(m[10]) >= 4) == (m[13] == "3"), "USB_RECORD")
            slot = m[1], m[6]
            require(slot not in slots, "USB_DUPLICATE_SLOT")
            slots.add(slot)
            expected.append(f"  USB{m[1]} root {m[2]} parent {m[4]} port {m[5]} slot {m[6]}"
                            f"  {m[8]}:{m[9]}  {m[11]}")
            if m[11] == "keyboard":
                keyboards[m.groups()[:9]] = number(m[12])
        elif "[USB_DRIVER]" in line:
            driver = line[line.index("[USB_DRIVER]"):]
            m = re.fullmatch(r"\[USB_DRIVER\] owner=(\d+) reservation=\d+ generation=(\d+) "
                             r"state=ready failure=none step=none error=0 failed_generation=(\d+) "
                             r"irq=\d+ work=\d+ masked=\d+ drained=\d+ halted=\d+ master_off=\d+ "
                             r"released=\d+ quarantined=0 dma_known=1 buffers=(\d+) bytes=(\d+) "
                             r"persistent=\d+ inflight=\d+ uncertain=0 users=\d+", driver)
            require(m and m[1] not in controllers, "USB_STATE")
            controllers.add(m[1])
            expected.extend((f"USB owner {m[1]} generation {m[2]} ready, DMA {m[4]} buffers "
                             f"({m[5]} bytes), isolated 0", f"Last failure none at none, generation {m[3]}"))
    require(slots and controllers, "USB_INVENTORY")
    screen = output.decode("ascii").splitlines()
    projection = [s for s in screen if s.startswith(("  USB", "USB owner ", "Last failure "))]
    require(projection == expected, "USB_PROJECTION")
    return keyboards


def churn_stacks(data, marker, cpus):
    """Check the unmodified UART records, including each CRLF pair in the batch CRC."""
    end = re.fullmatch(r"\[TASKMANTEST\]\[CHURN_STACK_END\] alloc=512 retire=512 "
                       r"bytes=([1-9]\d*) crc=([0-9a-f]{8}) errors=0", marker)
    require(end and data.count(b"[STACK_GUARD]") == 1024, "CHURN_STACK_COUNT")
    wire = bytearray()
    allocated, retired, tasks, lives, requests = {}, set(), set(), set(), set()
    mask = (1 << cpus) - 1
    for record in re.finditer(rb"\r\n(\[STACK_GUARD\][^\r\n]+)\r\n", data):
        wire.extend(record[0])
        body, sep, check = record[1].rpartition(b" crc=")
        require(sep and check == crc(body).encode(), "CHURN_STACK_CRC")
        m = re.fullmatch(rb"\[STACK_GUARD\]\[(ALLOC|RETIRE)\] slot=([1-9]\d*) generation=([1-9]\d*) "
                         rb"(?:task=([1-9]\d*) lifecycle=([1-9]\d*) )?"
                         rb"base=([0-9a-f]{16}) physical=([0-9a-f]{16}) bytes=16384 "
                         rb"request=([1-9]\d*) requested=([a-f0-9]+) acknowledged=([a-f0-9]+) "
                         rb"status=COMPLETE", body)
        require(m and m[8] not in requests and int(m[9], 16) == int(m[10], 16) == mask,
                "CHURN_STACK_REQUEST")
        requests.add(m[8])
        key, pages = (m[2], m[3]), (m[6], m[7])
        if m[1] == b"ALLOC":
            require(not m[4] and key not in allocated and
                    all(int(v, 16) and not int(v, 16) % 4096 for v in pages), "CHURN_STACK_ALLOC")
            allocated[key] = pages
        else:
            require(allocated.get(key) == pages and key not in retired and m[4] and
                    m[4] not in tasks and m[5] not in lives, "CHURN_STACK_RETIRE")
            retired.add(key)
            tasks.add(m[4])
            lives.add(m[5])
    require(len(allocated) == len(retired) == 512 and len(wire) == int(end[1]) and
            crc(wire) == end[2], "CHURN_STACK_BATCH")
    return dict(alloc=len(allocated), retire=len(retired), bytes=len(wire), crc=end[2])


def guarded(method):
    def run(self, *args, **kwargs):
        require(self.stage != "FAILED", "FAILED_BOOT")
        try:
            return method(self, *args, **kwargs)
        except BaseException:
            self.stage = "FAILED"
            self.tx, self.sent = b"", 0
            raise
    return run


class _Controller:
    population = 24
    environment = "physical"

    def __init__(self, candidate, nonce, *, apics=(), pair=None, keyboard=False, allow_restart=False,
                 clock=time.monotonic_ns):
        require(type(candidate) is Candidate and nonce == candidate.nonce, "AUTHORIZATION")
        require(type(allow_restart) is bool, "RESTART_OPTION")
        self.candidate, self.nonce = candidate, nonce
        require(type(keyboard) is bool and (not keyboard or candidate.role == "laboratory"), "KEYBOARD_ROLE")
        self.keyboard = keyboard
        self.usb, self.keys = [], []
        self.pauses, self.churn_mem_index = {}, -1
        self.apics = tuple(apics)
        require(all(type(a) is int and 0 <= a < 2**32 for a in self.apics)
                and len(set(self.apics)) == len(self.apics), "APIC_PLAN")
        self.pair, self.slots = None, None
        if candidate.role == "migration":
            require(len(self.apics) == self.population and isinstance(pair, (list, tuple)) and len(pair) == 2 and
                    all(type(a) is int and a in self.apics[1:] for a in pair) and pair[0] != pair[1],
                    "MIGRATION_PLAN")
            self.pair = tuple(pair)
            self.slots = tuple(self.apics.index(a) for a in pair)
            self.commands = ("cpu", "taskmantest migration %d %d" % self.slots)
        else:
            require(pair is None, "LAB_PLAN")
            self.commands = LAB if not keyboard else LAB[:4]+(LAB[-1],LAB[4],LAB[-1])+LAB[5:]
            self.pauses = ({5: "unplugged-left", 7: "reconnected"} if keyboard
                           else {4: "unplugged", 5: "reconnected"})
            self.churn_mem_index = self.commands.index(LAB[8])+1
        self.clock, self.allow_restart = clock, allow_restart
        self.start = self.last = clock()
        self.stage, self.deadline = "BOOT", self.start + 240*NS
        self.trace, self.requests, self.details = [], [], {}
        self.raw, self.partial = bytearray(), b""
        self.tx, self.sent, self.due, self.total_tx = b"", 0, 0, 0
        self.index, self.session = 0, None
        self.decoder, self.esc = None, None
        self.live_started = False
        self.lines, self.frames, self.workers = [], [], None
        self.churn_finished, self.command, self.reader = False, None, None
        self.churn_accepted, self.stack_start = False, None

    def _now(self):
        now = self.clock()
        require(type(now) is int and self.last <= now, "CLOCK")
        self.last = now
        if self.deadline is not None:
            require(now < self.deadline, "TIMEOUT_"+self.stage)
        return now

    @guarded
    def check(self):
        self._now()

    def _phase(self, name, seconds):
        self.stage = name
        self.deadline = self.last + seconds*NS if seconds else None

    def _boot(self, fields):
        require(self.stage == "BOOT", "DUPLICATE_BOOT")
        profile = self.candidate
        raw = ANSI.sub(b"", bytes(self.raw)).replace(b"\r", b"")
        menu, nonce = profile.menu[:16].encode(), self.nonce.encode()
        tags = [b"HOBBYOS_GRUB_READY_"+menu,
                b"HOBBYOS_GRUB_SESSION "+nonce+b" "+menu,
                b"HOBBYOS_GRUB_BOOT "+nonce+b" "+profile.role.encode()+b" "+profile.kernel[:16].encode(),
                b"[UEFI] Starting Bootloader...", b"[UEFI] kernel.elf loaded.",
                b"[BOOT][SHELL_READY] PASS", b"[BOOT][TEST_READY] PASS autorun=0 selftests=0",
                b"[SERIAL] ready io=%04x 115200 8N1" % profile.port, b"@H2 B "]
        require(raw.count(b"HOBBYOS_GRUB_READY_") == raw.count(b"HOBBYOS_GRUB_BOOT ") ==
                raw.count(b"[SERIAL] ready io=") == raw.count(b"[BOOT][TEST_READY]") == 1, "BOOT_COUNT")
        pos = -1
        for tag in tags:
            require(raw.count(tag) == 1 and raw.index(tag) > pos, "BOOT_MARKER")
            pos = raw.index(tag)
            if tag != tags[-1]:
                require(raw[pos+len(tag):pos+len(tag)+1] in (b"\n", b" "), "BOOT_DELIMITER")
        require(len(fields) == 9, "BANNER")
        self.session = parse_features(fields[2], fields[3:])
        require(self.session["build"] == profile.build and self.session["port"] == f"{profile.port:04x}"
                and self.session["next"] == 1, "BANNER_IDENTITY")
        self._phase("BOOT_PROFILE", 15)

    def _queue(self, command):
        require(self.sent == len(self.tx), "OVERLAPPING_TX")
        require((command == "@2?" and self.stage == "PROMPT") or
                (command == "@2#" and self.index == len(self.commands)) or
                (command == "!" and self.command == LIVE and len(self.frames) == 10) or
                (command == "restart" and self.allow_restart and self.stage == "DONE" and
                 self.trace[-1][0] == "restart") or
                (self.index < len(self.commands) and command == self.commands[self.index]),
                "UNPLANNED_REQUEST")
        seq = self.index + 1
        sid = self.session["session"]
        token = digest(f"{self.nonce}/{sid}/{self.candidate.kernel}/{len(self.requests)}".encode())[:32]
        if command == "!":
            token = self.decoder.nonce
            prefix = f"@2 {token} {sid} 0 1 21".encode()
            self.esc = [sid, token, crc(prefix), "0", "ESC", str(seq)]
            packet = prefix+b" "+self.esc[2].encode()+b"\r"
            self._phase("ESC", 10)
        else:
            self.command, self.lines = command, []
            self.decoder = Decoder({"command":command}, dict(self.session, next=seq), token)
            packet = self.decoder.tx
            self._phase("WAIT", 150 if command == LAB[10] else 90)
        self.requests.append(dict(command=command, tx_hex=packet.hex(), rx_offset=len(self.raw),
                                  start_ns=None, end_ns=None))
        self.tx, self.sent = packet, 0
        self.due = self.last + 10_000_000

    @guarded
    def transmit(self, write):
        now = self._now()
        if self.sent == len(self.tx) or now < self.due:
            return
        require(self.stage in ("WAIT","ESC") and b"@H" not in self.partial and
                not self.partial.endswith(b"@"), "TX_PHASE")
        require(self.tx.hex() == self.requests[-1]["tx_hex"], "CHANGED_TX")
        octet = self.tx[self.sent:self.sent+1]
        require(write(octet) == 1, "SHORT_WRITE")
        self.trace.append(["tx", now, octet[0]])
        if not self.sent:
            self.requests[-1]["start_ns"] = now
        self.sent += 1
        self.total_tx += 1
        self.due = now + PACE
        if self.sent == len(self.tx):
            self.requests[-1]["end_ns"] = now

    @guarded
    def confirm(self, action):
        now = self._now()
        require(self.stage == "OPERATOR" and action == self.pauses[self.index], "OPERATOR_ORDER")
        self.trace.append(["operator", now, action])
        self._queue(self.commands[self.index])

    @property
    def waiting_for(self):
        return self.pauses[self.index] if self.stage == "OPERATOR" else None

    def _advance(self):
        self.index += 1
        if self.index == len(self.commands):
            self._queue("@2#")
        elif self.index in self.pauses:
            self._phase("OPERATOR", 900)
        else:
            self._queue(self.commands[self.index])

    def _live_frame(self, line):
        require(self.command == LIVE and self.stage == "RUNNING" and self.live_started and not self.esc,
                "LIVE_PHASE")
        row = numeric(line, "[TASKMANTEST][LIVE_FRAME]")
        n = len(self.frames) + 1
        require(n <= 10 and row.get("frame") == n, "FRAME_ORDER")
        step = (n - 1) // 2
        live = (0, 65536, 196608, 131072, 0)[step]
        expected = dict(step=step, live=live, peak=(0, 65536, 196608, 196608, 196608)[step],
                        source_live=live, delta_valid=int(n > 1), control_live=0,
                        control_peak=0, control_source_live=0, control_source_peak=0)
        expected["source_peak"] = expected["peak"]
        expected["delta"] = live - (self.frames[-1]["live"] if self.frames else 0)
        require(expected.items() <= row.items() and row.get("fixed", 0) > 0 and
                row.get("control_fixed", 0) > 0 and row.get("sample_ns", 0) > 0 and
                "jobs" in row, "FRAME_VALUES")
        if self.frames:
            prev = self.frames[-1]
            require(prev["sample_ns"] < row["sample_ns"] and prev["jobs"] < row["jobs"] and
                    prev["fixed"] == row["fixed"] and prev["control_fixed"] == row["control_fixed"],
                    "FRAME_PROGRESS")
        self.frames.append(row)

    def _finish(self):
        cmd, lines = self.command, self.lines
        def one(pattern):
            found = [line for line in lines if re.fullmatch(pattern, line)]
            require(len(found) == 1, "MISSING_OR_REPEATED_"+cmd)
        if cmd == "cpu":
            self.details["apics"] = topology(lines, self.apics)
            require(len(self.details["apics"]) == self.population, "CPU_POPULATION")
        elif cmd == "pci":
            one(r"\[PCI\]\[END\] source=command status=COMPLETE .* omitted=0 errors=0 xhci_deferred=0")
        elif cmd == "diag":
            one(r"\[DIAG\]\[END\] status=complete")
        elif cmd == "usbdiag":
            self.usb.append(usb_snapshot(lines, self.decoder.data))
        elif cmd == LIVE:
            require(self.details.get("escape") == 10, "NO_ESCAPE")
            one(r"\[TASKMANTEST\]\[LIVE\] PASS load=1 frames=10 owner_cpu=0 control_cpu=1 "
                r"jobs=[1-9]\d* retired=4 free_inflight=0")
        elif cmd == "mem":
            one(r"\[MEM\]\[SUMMARY\] PASS .* pmm_integrity=1 heap_integrity=1")
            if self.index == self.churn_mem_index:
                matches = [line for line in lines if "[TASKMANTEST][CHURN_OVERLAP]" in line]
                require(len(matches) == 1, "CHURN_OBSERVATION")
                progress = numeric(matches[0], "[TASKMANTEST][CHURN_OVERLAP]")
                require(progress.get("rounds") == 512 and
                        0 <= progress["before"] <= progress["after"] <= 512, "CHURN_COUNTER")
                require(self.details.get("mem_accepted_before_churn_complete") and
                        progress["before"] < 512, "CHURN_ALREADY_FINISHED")
                self.details["churn"] = dict(progress, progressed=progress["before"] < progress["after"])
        elif cmd == LAB[8]:
            one(r"\[TASKMANTEST\]\[CHURN_LIVE\] START rounds=512")
        elif cmd == LAB[10]:
            require(self.churn_finished, "CHURN_INCOMPLETE")
            one(r"\[TASKMANTEST\]\[CHURN_LIVE\] PASS rounds=512 completed=512 generation_changes="
                + str(self.churn_finished) + r" violations=0")
        elif cmd == LAB[11]:
            one(r"\[TASKMANTEST\]\[CHURN_LIVE\] STOPPED")
        elif cmd == LAB[12]:
            # The raw copy uses multiple writes per field and can be interrupted.
            # The shell captures an independent, contiguous copy in its D blocks.
            lines = self.decoder.data.decode("ascii").splitlines()
            one(r"\[TASKDIAG\]\[INPUT\] PASS .*")
            one(r"\[TASKDIAG\]\[INPUT-LOSS\] .*")
            rows = [v for v in lines if "[TASKDIAG][KEYBOARD]" in v]
            require(len(rows) == 1, "KEYBOARD_ROW")
            values = numeric(rows[0], "[TASKDIAG][KEYBOARD]")
            if self.keyboard and len(self.keys) < 2:
                self.keys.append(values)
                if len(self.keys) == 2:
                    self.details["keyboard"] = keyboard_progress(*self.keys, *self.usb)
        else:
            require(self.pair and self.reader and cmd == self.commands[1], "UNPLANNED_HANDLER")
            self.workers = migration_payload(lines, self.slots, self.pair, self.population)
            if not retired(lines, self.workers, self.population):
                self._phase("RETIRING", 30)
                return
        self._advance()

    def _progress(self, raw, start, end):
        if not raw:
            return
        if self.stage == "BOOT":
            require(b"[CPU_TOPOLOGY][CPU]" not in raw and b"[CPU_TOPOLOGY][SUMMARY]" not in raw
                    and b"[MIGRATION]" not in raw, "EARLY_WORK")
            return
        require(not any(tag in raw for tag in (b"[UEFI] Starting Bootloader", b"[UEFI] kernel.elf loaded.",
                    b"[BOOT][TEST_READY]", b"[SERIAL] ready", b"HOBBYOS_GRUB_", b"[SERIAL] refused=")),
                "REBOOT_OR_UNFRAMED")
        line = raw.decode("ascii")
        if "[TASKMANTEST][LIVE_BEGIN]" in line:
            require(self.command == LIVE and self.stage == "RUNNING" and not self.live_started, "LIVE_BEGIN")
            row = numeric(line, "[TASKMANTEST][LIVE_BEGIN]")
            require(row.get("load") == 1 and row.get("refresh_ms") == 750 and
                    all(row.get(k) for k in ("owner", "generation", "control", "control_generation")) and
                    row["owner"] != row["control"], "LIVE_OWNERS")
            self.live_started = True
        if "[TASKMANTEST][LIVE_FRAME]" in line:
            self._live_frame(line)
        if "[TASKMANTEST][LIVE_READY]" in line:
            require(self.command == LIVE and self.stage == "RUNNING" and not self.esc and
                    len(self.frames) == 10 and line == "[TASKMANTEST][LIVE_READY] frames=10 key=ESC",
                    "ESC_NOT_READY")
            self._queue("!")
        if "[TASKMANTEST][CHURN_STACK_" in line:
            require(self.candidate.role == "laboratory" and not self.churn_finished and
                    abs(self.index-self.churn_mem_index) <= 1 and "stacks" not in self.details,
                    "CHURN_STACK_PHASE")
            if self.stack_start is None:
                require(self.churn_accepted and
                        line == "[TASKMANTEST][CHURN_STACK_BEGIN] rounds=512", "CHURN_STACK_BEGIN")
                self.stack_start = end
            else:
                self.details["stacks"] = churn_stacks(self.raw[self.stack_start:start], line, self.population)
        if "[TASKMANTEST][CHURN_LIVE] COMPLETE" in line:
            match = re.fullmatch(r"\[TASKMANTEST\]\[CHURN_LIVE\] COMPLETE rounds=512 generation_changes=([1-9]\d*) violations=0", line)
            require(match and not self.churn_finished and "stacks" in self.details and
                    abs(self.index-self.churn_mem_index) <= 1, "CHURN_COMPLETE")
            self.churn_finished = int(match[1])
        if self.index == self.churn_mem_index and line.startswith("[MEM][SUMMARY]"):
            self.details["mem_summary_before_churn_complete"] = not self.churn_finished
        if "[MIGRATION]" in line or "[CPU_ENV]" in line:
            require(self.stage == "RUNNING" and self.reader and self.pair, "UNAUTHORIZED_MIGRATION")
        if "[CPU_TOPOLOGY]" in line or "[CPU][SUMMARY]" in line:
            require(self.stage == "RUNNING" and self.command == "cpu", "UNEXPECTED_TOPOLOGY")
        if self.stage in ("RUNNING", "ESC", "RETIRING"):
            self.lines.append(line)
            if self.stage == "RETIRING" and retired(self.lines, self.workers, self.population):
                self._advance()

    def _control(self, line):
        fields = checked_line(line)
        require(len(fields) >= 2 and fields[0] == "@H2", "TRANSPORT")
        kind = fields[1]
        if kind == "B":
            self._boot(fields)
            return
        if kind == "P":
            require(self.stage in ("BOOT_PROFILE", "HELLO_PROFILE") and fields[2:] ==
                    [self.session["session"], self.candidate.build, self.candidate.role], "PROFILE_MISMATCH")
            if self.stage == "BOOT_PROFILE":
                self._phase("PROMPT", 15)
            else:
                self._queue("cpu")
            return
        require(self.decoder and self.sent == len(self.tx), "UNSOLICITED_REPLY")
        d = self.decoder
        if kind == "K":
            require(self.stage == "ESC" and fields[2:] == self.esc, "ESC_ACK")
            self.details["escape"] = len(self.frames)
            self._phase("RUNNING", 60)
            return
        if kind in ("Q","R"):
            require(self.stage == "RUNNING" and fields[2:6] ==
                    [self.session["session"], d.nonce, d.check, str(d.seq)], "CONTROL_ID")
            if kind == "Q":
                require(self.pair and self.command == self.commands[1] and self.reader is None and
                        len(fields) == 10 and fields[6] == "H2_MIGRATION_CONTROL_V1" and
                        all(0 < number(v) < 2**64 for v in fields[7:]), "QUIESCENCE")
                self.reader = [number(v) for v in fields[7:]]
            else:
                require(self.command == "restart" and fields[6:] == ["RESTART"], "UNEXPECTED_RESTART")
                self._phase("RESTART_ACK", None)
            return
        require(self.stage in ("WAIT","RUNNING") and kind in ("A","H","S","D","E"), "REFUSED_OR_UNKNOWN")
        d.feed(line+b"\r\n")
        if kind == "A":
            require(self.stage == "WAIT", "DUPLICATE_ACCEPT")
            self._phase("RUNNING", 150 if self.command == LAB[10] else 90)
            if self.command == LAB[8]:
                self.churn_accepted = True
            if self.index == self.churn_mem_index:
                self.details["mem_accepted_before_churn_complete"] = not self.churn_finished
        elif kind == "H":
            require(self.stage == "WAIT" and d.end == "HELLO" and d.reply == self.session, "HELLO")
            self._phase("HELLO_PROFILE", 15)
        elif kind == "S":
            require(self.stage == "WAIT" and d.end == "STATS" and d.reply ==
                    dict(bytes=self.total_tx, errors=0, discarded=0, refused=0,
                         completed=len(self.commands), lost=0), "FINAL_STATS")
            self.details["stats"] = d.reply
            self._phase("DONE", None)
        elif kind == "E":
            require(self.stage == "RUNNING" and d.end == "END" and d.rc == 0 and
                    d.reply["completed"] == self.index+1 and self.command != "restart", "HANDLER_RESULT")
            self._finish()

    @guarded
    def feed(self, data):
        now = self._now()
        require(isinstance(data, bytes) and 0 < len(data) <= MAX_RX-len(self.raw), "RX_SIZE")
        require(self.stage != "RESTART_ACK", "SESSION_ENDED")
        self.trace.append(["rx", now, len(data)])
        self.raw.extend(data)
        buf = self.partial + data
        require(not any(tag in buf for tag in (b"[PANIC", b"KERNEL PANIC", b"HOBBYOS_GRUB_REFUSED",
                    b"[SERIAL] disabled", b"[TASKMANTEST][LIVE_ABORT]", b"[MIGRATION] REFUSED")),
                "FATAL")
        *lines, self.partial = buf.split(b"\n")
        require(len(self.partial) <= 8192, "LINE_LIMIT")
        offset = len(self.raw) - len(buf)
        for raw in lines:
            start, offset = offset, offset + len(raw) + 1
            line = raw.removesuffix(b"\r")
            if line.startswith(b"@H2 "):
                require(raw.endswith(b"\r"), "FRAME_TERMINATOR")
                self._control(line)
            else:
                require(b"@H" not in line and b"@2 " not in line, "DAMAGED_FRAME")
                self._progress(line, start, offset)
            if self.stage == "PROMPT" and line.startswith(b"hobby> "):
                self._queue("@2?")
        if self.stage == "PROMPT" and self.partial.startswith(b"hobby> "):
            self._queue("@2?")

    @guarded
    def receipt(self):
        require(self.stage in ("DONE", "RESTART_ACK") and b"@H" not in self.partial, "NOT_COMPLETE")
        result = dict(schema=1, environment=self.environment, stage=self.stage, start_ns=self.start,
                      candidate=asdict(self.candidate), nonce=self.nonce,
                      apics=list(self.apics), pair=list(self.pair) if self.pair else None,
                      restart_enabled=self.allow_restart, keyboard=self.keyboard, reader=self.reader, session=self.session,
                      requests=self.requests, trace=self.trace, details=self.details,
                      size=len(self.raw), sha256=digest(self.raw))
        return json.loads(json.dumps(result))

    @guarded
    def restart(self, *, verified_sha256, approved_nonce):
        now = self._now()
        require(self.allow_restart and self.stage == "DONE" and approved_nonce == self.nonce and
                verified_sha256 == digest(self.raw) and not self.partial, "RESTART_NOT_AUTHORIZED")
        self.trace.append(["restart", now, verified_sha256, approved_nonce])
        self._queue("restart")


class Live(_Controller):
    """One authorized selection, consumed once per collector process."""
    def __init__(self, candidate, nonce, **kwargs):
        super().__init__(candidate, nonce, **kwargs)
        require(nonce not in USED_BOOTS, "REUSED_BOOT")
        USED_BOOTS.add(nonce)


class _VirtualController(_Controller):
    def __init__(self, candidate, nonce, *, apics=(0, 1, 2, 3), **kwargs):
        apics = tuple(apics)
        require(candidate.port in (0x3f8, 0x40c0) and apics in ((0, 1, 2, 3), tuple(range(24))),
                "VIRTUAL_PLAN")
        self.population = len(apics)
        self.environment = f"qemu-{self.population}"
        super().__init__(candidate, nonce, apics=apics, **kwargs)


class VirtualPilot(_VirtualController, Live):
    """QEMU-only pilot. Its receipt cannot be replayed as physical evidence."""


def replay(candidate, nonce, raw, receipt, **options):
    return _replay(_Controller, candidate, nonce, raw, receipt, **options)


def replay_virtual(candidate, nonce, raw, receipt, **options):
    return _replay(_VirtualController, candidate, nonce, raw, receipt, **options)


def _replay(controller, candidate, nonce, raw, receipt, **options):
    """Rebuild every event without a transport. Pass expected authorization independently."""
    now = receipt["start_ns"]
    require((receipt["environment"] == "physical") == (controller is _Controller), "REPLAY_ENVIRONMENT")
    state = controller(candidate, nonce, clock=lambda: now, **options)
    require(receipt["environment"] == state.environment, "REPLAY_ENVIRONMENT")
    offset = 0
    for kind, now, *args in receipt["trace"]:
        if kind == "rx":
            size, = args
            state.feed(raw[offset:offset+size])
            offset += size
        elif kind == "tx":
            state.transmit(lambda byte: 1)
        elif kind == "operator":
            state.confirm(*args)
        elif kind == "restart":
            state.restart(verified_sha256=args[0], approved_nonce=args[1])
        else:
            raise ValueError("UNKNOWN_EVENT")
    require(offset == len(raw) and state.receipt() == receipt, "REPLAY_MISMATCH")
    return state.details


def command_windows(raw, receipt):
    """Index a successfully replayed capture for independent raw-output readers.

    The half-open slice raw[start:end] starts after the request's A and stops
    before E. D, Q, K and all concurrent diagnostic output are preserved.
    Restart is not a completed command, even when the R ACK was observed.
    """
    require(len(raw) == receipt["size"] and digest(raw) == receipt["sha256"], "CAPTURE")
    commands = [r for r in receipt["requests"] if r["command"] not in ("@2?", "@2#", "!", "restart")]
    records = iter(re.finditer(rb"^@H2 [AE] [^\r\n]+\r\n", raw, re.M))
    windows = []
    for seq, request in enumerate(commands, 1):
        packet = bytes.fromhex(request["tx_hex"]).decode().strip().split()
        require(len(packet) == 7 and packet[3] == str(seq) and
                packet[5] == request["command"].encode().hex(), "WINDOW_REQUEST")
        correlation = [packet[2], packet[1], packet[-1], packet[3]]
        a, e = next(records, None), next(records, None)
        require(a and e and checked_line(a[0][:-2]) == ["@H2", "A", *correlation]
                and checked_line(e[0][:-2])[:7] == ["@H2", "E", *correlation, "0"], "WINDOW_REPLY")
        windows.append(dict(command=request["command"], sequence=seq, start=a.end(), end=e.start()))
    require(len(windows) == receipt["details"]["stats"]["completed"], "WINDOW_COUNT")
    return windows
