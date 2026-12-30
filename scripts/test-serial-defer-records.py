#!/usr/bin/env python3
"""Reject incomplete or corrupted deferred UART exports without guest execution."""
import argparse
import hashlib
import json
from pathlib import Path

from numa_verify import require
from serial_defer_evidence import BEGIN, END, validate_scope


def controls(raw, session=1):
    positive = validate_scope(raw, session=session)
    a, b = BEGIN.search(raw), END.search(raw)
    prefix, begin, body, end, suffix = (raw[:a.start()], a[0], raw[a.end():b.start()],
                                       b[0], raw[b.end():])
    require(body and b'\r\n' in body, 'DEFER_CONTROL_INPUT')
    def wrap(header=begin, data=body, trailer=end):
        return prefix + header + data + trailer + suffix
    altered_crc = ('%08x' % (int(b[5], 16) ^ 1)).encode()
    short = body.replace(b'\r\n', b'\n', 1)
    short_end = end.replace(b'bytes=' + b[2], b'bytes=' + str(len(short)).encode()).replace(
        b'exported=' + b[3], b'exported=' + str(len(short)).encode())
    cases = {
        'missing-begin': (wrap(header=b''), 'DEFER_ENVELOPE_POPULATION'),
        'missing-end': (wrap(trailer=b''), 'DEFER_ENVELOPE_POPULATION'),
        'duplicate-begin': (wrap(header=begin * 2), 'DEFER_ENVELOPE_POPULATION'),
        'duplicate-end': (wrap(trailer=end * 2), 'DEFER_ENVELOPE_POPULATION'),
        'malformed-marker': (wrap(data=body + b'[DEFERRED_TX]invalid'), 'DEFER_ENVELOPE_POPULATION'),
        'begin-session': (wrap(header=begin.replace(b'session=' + a[1], b'session=0')), 'DEFER_ENVELOPE_IDENTITY'),
        'end-session': (wrap(trailer=end.replace(b'session=' + b[1], b'session=0')), 'DEFER_ENVELOPE_IDENTITY'),
        'capacity': (wrap(header=begin.replace(b'capacity=' + a[2], b'capacity=1')), 'DEFER_ENVELOPE_IDENTITY'),
        'order': (prefix + end + body + begin + suffix, 'DEFER_ENVELOPE_ORDER'),
        'bytes': (wrap(trailer=end.replace(b'bytes=' + b[2], b'bytes=0')), 'DEFER_EXPORT_COMPLETION'),
        'exported': (wrap(trailer=end.replace(b'exported=' + b[3], b'exported=0')), 'DEFER_EXPORT_COMPLETION'),
        'pending': (wrap(trailer=end.replace(b'pending=0', b'pending=1')), 'DEFER_EXPORT_COMPLETION'),
        'status': (wrap(trailer=end.replace(b'status=1', b'status=0')), 'DEFER_EXPORT_COMPLETION'),
        'crc': (wrap(trailer=end.replace(b'crc=' + b[5], b'crc=' + altered_crc)), 'DEFER_EXPORT_CRC'),
        'body': (wrap(data=bytes([body[0] ^ 1]) + body[1:]), 'DEFER_EXPORT_CRC'),
        'wire-cr': (wrap(data=short, trailer=short_end), 'DEFER_EXPORT_CRC'),
        'truncated-trailer': (wrap(trailer=end[:-1]), 'DEFER_ENVELOPE_POPULATION'),
        'noncanonical-number': (wrap(header=begin.replace(b'session=' + a[1], b'session=0' + a[1])), 'DEFER_ENVELOPE_POPULATION'),
    }
    refused = {}
    for name, (changed, cause) in cases.items():
        try:
            validate_scope(changed, session=session)
        except (ValueError, RuntimeError, AssertionError) as exc:
            require(str(exc) == cause, 'DEFER_CONTROL_CAUSE ' + name + ': ' + str(exc))
            refused[name] = dict(cause=cause, sha256=hashlib.sha256(changed).hexdigest())
        else:
            raise RuntimeError('DEFER_CONTROL_ESCAPED ' + name)
    return dict(status='PASS_DEFERRED_RECORD_CONTROLS', positive=positive, refused=refused,
                raw_sha256=hashlib.sha256(raw).hexdigest(), guest_boots=0)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--raw', type=Path, required=True)
    parser.add_argument('--session', type=int, default=1)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    result = controls(args.raw.read_bytes(), args.session)
    with args.output.open('x') as stream:
        stream.write(json.dumps(result, indent=2) + '\n')
    print(json.dumps(dict(status=result['status'], refused=len(result['refused']),
                         bytes=result['positive']['bytes'])))
