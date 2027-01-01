#!/usr/bin/env python3
"""Offline migration admission tests with synthetic retirement records and a virtual clock."""
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import serial_migration_spacing as guard


QUIET = 2_100_000_000
MIGRATION = "taskmantest migration 1 2"
OWNER = b"[BOOT][USB_SERVICE_OWNER] id=37 generation=52\r\n"
FREE = b"[REAPER] FREE id=37 generation=9 reason=NORMAL stack_bytes=16384\r\n"


def signed(body):
    return body + b" crc=%08x\r\n" % zlib.crc32(body)


def records(cpus=4):
    mask = (1 << cpus) - 1
    retire = (f"[STACK_GUARD][RETIRE] slot=8200 generation=3 task=37 lifecycle=52 "
              f"base=ffffe00020081000 physical=0000000000120000 bytes=16384 request=17 "
              f"requested={mask:x} acknowledged={mask:x} status=COMPLETE").encode()
    ack = (f"[STACK_REQUEST][RETIRE] slot=8200 generation=3 request=17 cpus={cpus} "
           f"targets={cpus} ack={cpus} missing=0 failed=0 send_failed=0 notifications={cpus-1} "
           "spins=7 elapsed_ns=999999999 limit_ns=1000000000 status=0").encode()
    return OWNER, FREE, signed(retire), signed(ack)


def end(sequence):
    body = (f"@H2 E {'a'*16} {'b'*32} 12345678 {sequence} 0 0 0 00000000 0 {sequence}").encode()
    return body + b" %08x\r\n" % zlib.crc32(body)


def fixture(cpus=4):
    # CPU reply precedes the deferred diagnostics. rx_offset reflects queuing, not first TX.
    first = OWNER + end(1)
    logs = b"".join(records(cpus)[1:])
    second = end(2)
    cut = len(first + logs)
    raw = first + logs + second
    t = 300 + QUIET
    req = [dict(command="@2?"), dict(command="cpu"),
           dict(command=MIGRATION, start_ns=t, rx_offset=len(first)),
           dict(command="@2#", start_ns=t+100+QUIET, rx_offset=len(raw))]
    trace = [["rx", 100, len(first)], ["rx", 300, len(logs)], ["tx", t, 64],
             ["rx", t+100, len(second)], ["tx", t+100+QUIET, 64]]
    return raw, dict(requests=req, trace=trace), cut


class Retirement(unittest.TestCase):
    def reject(self, raw):
        try:
            result = guard.ready(raw, 4)
        except ValueError:
            return
        self.assertIsNone(result)

    def test_independent_generations(self):
        for n in (4, 24):
            owner, free, retired, ack = records(n)
            before = owner + free + retired
            self.assertEqual(guard.ready(before + ack, n), dict(
                task=37, life=52, slot=8200, generation=3, request=17,
                mask="f" if n == 4 else "ffffff", retired_end=len(before),
                request_end=len(before + ack), crc=retired[-10:-2].decode(),
                request_crc=ack[-10:-2].decode()))

    def test_prefixes_and_ambiguity(self):
        rows = records()
        raw = b"".join(rows)
        for i in range(len(raw)):
            self.reject(raw[:i])
        for i, row in enumerate(rows):
            self.reject(raw + row)
            self.reject(raw.replace(row, b""))
            if i:
                self.reject(raw.replace(rows[i-1]+row, row+rows[i-1]))
        self.reject(raw.replace(b"reason=NORMAL", b"reason=ERROR"))
        self.reject(raw.replace(b"FREE id=37", b"FREE id=38"))

    def test_crc_and_resigned_semantic_changes(self):
        rows = records()
        raw = b"".join(rows)
        for row in rows[2:]:
            self.reject(raw.replace(row, row[:-10] + b"%08x\r\n" % (int(row[-10:-2], 16) ^ 1)))
        for i, changes in (
            (2, ("task=37", "lifecycle=52", "requested=f", "acknowledged=f",
                 "bytes=16384", "status=COMPLETE")),
            (3, ("slot=8200", "generation=3", "request=17", "cpus=4", "targets=4",
                 "ack=4", "missing=0", "failed=0", "send_failed=0", "notifications=3",
                 "limit_ns=1000000000", "status=0", "elapsed_ns=999999999"))):
            for field in changes:
                with self.subTest(field=field):
                    key, value = field.split("=")
                    wrong = {"elapsed_ns": "1000000000", "lifecycle": "9", "generation": "9",
                             "status": "FAILED" if i == 2 else "1", "requested": "7",
                             "acknowledged": "7", "notifications": "4"}.get(key, "1" if value == "0" else "3")
                    target = b" " + field.encode()
                    body = rows[i].split(b" crc=")[0]
                    self.assertEqual(body.count(target), 1)
                    replacement = signed(body.replace(target, f" {key}={wrong}".encode()))
                    self.assertNotEqual(rows[i], replacement)
                    self.reject(raw.replace(rows[i], replacement))


class Spacing(unittest.TestCase):
    def test_first_byte_only(self):
        raw, rec, cut = fixture()
        for i, size in ((2, cut), (3, len(raw))):
            req = rec["requests"][i]
            now = req["start_ns"]
            state = SimpleNamespace(raw=bytearray(raw[:size]), stage="WAIT", sent=0,
                                    command=req["command"], partial=b"",
                                    requests=rec["requests"][:i+1], trace=rec["trace"][:2*i-2])
            self.assertFalse(guard.can_transmit(state, 4, now-1))
            self.assertTrue(guard.can_transmit(state, 4, now))
            state.partial = b"["
            self.assertFalse(guard.can_transmit(state, 4, now+1))
            state.sent = 1
            self.assertTrue(guard.can_transmit(state, 4, now))
            state.sent, state.partial = 0, b""
            state.raw = OWNER + FREE
            self.assertFalse(guard.can_transmit(state, 4, now))
        state.command = "cpu"
        self.assertTrue(guard.can_transmit(state, 4, 0))

    def test_replay(self):
        for cpus in (4, 24):
            raw, rec, cut = fixture(cpus)
            result = guard.audit(raw, rec, cpus)
            self.assertEqual(result["retirement"], guard.ready(raw, cpus))
            self.assertEqual(result["quiet_min_ns"], QUIET)
            self.assertEqual(result["observed"], [
                dict(command=r["command"], start_ns=r["start_ns"], quiet_ns=QUIET,
                     last_rx_ns=r["start_ns"]-QUIET, rx_before_first_byte=size)
                for r, size in zip(rec["requests"][2:], (cut, len(raw)))])

    def test_refuse_invalid_trace(self):
        for i in (2, 3):
            tx = 2*i-2
            for fault in ("early", "missing", "offset", "partial", "extra_tx"):
                with self.subTest(command=i, fault=fault):
                    raw, rec, cut = fixture()
                    trace, req = rec["trace"], rec["requests"][i]
                    if fault == "early":
                        trace[tx][1] -= 1
                        req["start_ns"] -= 1
                    elif fault == "missing":
                        del trace[tx]
                    elif fault == "offset":
                        req["rx_offset"] = len(raw)+1
                    elif fault == "partial":
                        trace[tx-1][2] -= 1
                    else:
                        trace.insert(tx, ["tx", req["start_ns"]-1, 65])
                    with self.assertRaises(ValueError):
                        guard.audit(raw, rec, 4)

    def test_ack_after_first_tx_does_not_qualify(self):
        raw, rec, cut = fixture()
        ack = records()[-1]
        self.assertTrue(raw[:cut].endswith(ack))
        rec["trace"][1][2] -= len(ack)
        rec["trace"][3][2] += len(ack)
        with self.assertRaises(ValueError):
            guard.audit(raw, rec, 4)


if __name__ == "__main__":
    unittest.main()
