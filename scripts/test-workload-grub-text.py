#!/usr/bin/env python3
"""Actual-capture controls for the bounded pre-editor decoding exception."""
import argparse
import copy
import hashlib
import json
from pathlib import Path
import workload_grub_text as reader
from serial_workload_control import envelope


def run(args):
    data = args.capture.read_bytes()
    control = json.loads(args.control.read_text())
    source = control['source_id']
    text, receipt = reader.decode(data, control, source)
    assert receipt['bytes'] == 2 and receipt['hex'] == '00c2'
    assert text.startswith('\0\\xc2') and text[5:] == data[2:].decode('ascii')
    assert envelope(data, source, 24, control['requests']) == control['result']
    failures = []

    def reject(name, raw=data, record=None, identity=source):
        try:
            reader.decode(raw, control if record is None else record, identity)
        except (ValueError, KeyError, UnicodeDecodeError) as error:
            failures.append(dict(name=name, reason=str(error)))
        else:
            raise AssertionError('Accepted ' + name)

    def changed(field, value):
        result = copy.deepcopy(control)
        result['grub'][field] = value
        return result

    reject('unconfirmed', record=changed('confirmed', False))
    reject('not-resumed', record=changed('resume', False))
    reject('missing-editor', record=changed('operations', control['grub']['operations'][1:]))
    for field, value in [('rx_offset', 17), ('rx_offset', 0), ('tx_start_ns', 0), ('tx_hex', '0d')]:
        c = copy.deepcopy(control); c['grub']['operations'][0][field] = value
        reject('editor-' + field + '-' + str(value), record=c)
    reject('missing-grub', record={k:v for k,v in control.items() if k != 'grub'})
    reject('wrong-menu', record=changed('identity', '0' * 16))
    reject('wrong-role', record=changed('role', 'current'))
    reject('wrong-source', identity='0' * 16)
    reject('ascii-content-in-prelude', raw=b'X\xc2' + data[2:])
    for name, position in [('after-editor', 100), ('kernel-boot', data.index(b'HobbyOS Started') + 10),
                           ('workload', control['result']['streams'][0]['start'] + 30),
                           ('terminal', len(data)-10)]:
        reject(name, raw=data[:position] + b'\xff' + data[position+1:])
    reject('duplicate-uefi-boot', raw=data+b'\nHobbyOS Started (UEFI Bootloader)\n')
    session = next(line for line in data.splitlines() if line.startswith(b'HOBBYOS_GRUB_SESSION '))
    reject('duplicate-grub-session', raw=data+b'\n'+session+b'\n')
    c = copy.deepcopy(control)
    c['grub']['operations'][-1]['rx_offset'] = len(data)
    reject('select-after-boot', record=c)
    c = copy.deepcopy(control)
    c['grub']['operations'][1]['tx_end_ns'] = c['grub']['operations'][-1]['tx_end_ns'] + 1
    reject('reversed-command-times', record=c)
    pos = control['result']['streams'][0]['start'] + 30
    damaged = data[:pos] + bytes([data[pos] ^ 1]) + data[pos+1:]
    try:
        envelope(damaged, source, 24, control['requests'])
    except ValueError as error:
        failures.append(dict(name='ascii-workload-crc-damage', reason=str(error)))
    else:
        raise AssertionError('Accepted changed stream CRC')
    legacy = []
    for path in args.ascii_capture:
        raw = path.read_bytes()
        decoded, marker = reader.decode(raw, {}, 'unused')
        assert decoded == raw.decode('ascii') and marker is None
        legacy.append(dict(sha256=hashlib.sha256(raw).hexdigest(), identical=True))
    assert data == args.capture.read_bytes()
    report = dict(status='PASS_BOUNDED_PRE_COMMAND_TEXT_AND_REFUSALS',
                  raw_sha256=hashlib.sha256(data).hexdigest(), prefix=receipt,
                  refusals=failures, legacy=legacy, raw_modified=False)
    with args.output.open('x') as stream:
        json.dump(report, stream, indent=2); stream.write('\n')
    print(report['status'], len(failures), 'refusals')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--capture', type=Path, required=True)
    parser.add_argument('--control', type=Path, required=True)
    parser.add_argument('--ascii-capture', type=Path, action='append', default=[])
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args())
