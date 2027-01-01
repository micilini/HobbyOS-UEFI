#!/usr/bin/env python3
"""Check the previous-boot error snapshot against Q35 physical memory, before and after boot."""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import struct
import time

acpi = runpy.run_path(str(Path(__file__).with_name('test-platform-acpi.py')))
boot, require, sha = acpi['boot'], acpi['require'], acpi['sha']

# For the specified Q35, 1 GiB and OVMF fixture only. The first guest must
# establish that this entire page is empty WB ACPI NVS before any injection.
NVS = 0x3ff80000
PAGE = 4096
RAM = 0x20000000
PROFILES = {
    # status, reason, links, region, copied, block, severity, entries, data, raw
    'absent': ('absent', 'none', 0, 0, 0, 0, 0, 0, 0, 0),
    'unreserved': ('invalid', 'reservation', 1, 92, 0, 0, 0, 0, 0, 0),
    'valid': ('valid', 'none', 1, 92, 92, 18, 2, 1, 72, 0),
    'truncated': ('truncated', 'data_length', 1, 24, 24, 0, 0, 0, 0, 0),
    'invalid': ('invalid', 'block', 1, 92, 92, 0, 0, 0, 0, 0),
}


def fixture(role):
    if role == 'absent':
        return b'', b''
    address = RAM if role == 'unreserved' else NVS
    size = 24 if role == 'truncated' else 92
    table = bytearray(struct.pack('<4sIBB6s8sI4sIIQ', b'BERT', 48, 1, 0, b'HOBBY ',
                                  b'BERTTEST', 1, b'TEST', 1, size, address))
    table[9] = -sum(table) % 256
    if role == 'unreserved':
        return table, b''
    block = struct.pack('<5I', 0x4012 if role == 'invalid' else 0x12, 0, 0, 72, 2)
    section = bytes.fromhex('00112233445566778899aabbccddeeff')
    entry = section + struct.pack('<IHBBI', 2, 0x300, 0, 0, 0) + bytes(44)
    return table, block + entry


def check_page(folder, regions):
    _, size, stride, _ = struct.unpack('<4Q', (folder/'original-map.bin').read_bytes())
    raw = (folder/'efi-descriptors.bin').read_bytes()
    require(any(lo <= RAM and RAM + 92 <= hi and kind == 7 for lo, hi, kind in regions),
            'non-reserved fixture no longer in conventional RAM')
    for index in range(0, size, stride):
        kind, first, pages, attributes = struct.unpack_from('<I4xQ8xQQ', raw, index)
        if first <= NVS and NVS + PAGE <= first + pages*PAGE:
            require(kind == 10 and attributes & 8 and not attributes & 0x2000,
                    'fixture page is no longer WB ACPI NVS')
            return dict(first=first, pages=pages, type=kind, attributes=attributes)
    raise RuntimeError('fixture page not covered by an EFI descriptor')


def verify_output(role, data):
    boot['verify_log'](role, data)
    line = ('[BOOT][BERT] status=%s reason=%s tables=%d region=%d copied=%d block=%d '
            'severity=%d entries=%d data=%d raw=%d') % PROFILES[role]
    require([s for s in data.splitlines() if '[BOOT][BERT]' in s] == [line],
            f'{role} wrong BERT metadata, expected {line!r}')
    ready = data.index('[BOOT][RUNTIME_READY]')
    require(data.index(line) < ready, 'late previous-boot observation')
    require('00112233445566778899aabbccddeeff' not in data.lower(), 'section type leaked')

    # The kernel has no current fault in these guests. A record, even a
    # rejected one, should trigger exactly one report scoped to firmware.
    rows = [s for s in data.splitlines() if '[DIAG]' in s]
    if role == 'absent':
        require(not rows, 'unsolicited diagnostic with no prior or current fault')
        return line, rows
    status, reason, _, _, _, _, _, count, _, _ = PROFILES[role]
    require(len(rows) == data.count('[DIAG]') == 8, 'missing or duplicate diagnostic')
    require(ready < data.index(rows[0]) < data.index(rows[-1]) < data.index('[BOOT][TEST_READY]'),
            'wrong diagnostic publication order')
    total = re.findall(r'^\[MEM\]\[SUMMARY\] PASS pmm_total=(\d+) ', data, re.M)
    memory = re.fullmatch(r'\[DIAG\]\[MEM\] total=(\d+) global_free=(\d+|busy) cached=excluded', rows[3])
    require(memory and total == [memory[1]] and
            (memory[2] == 'busy' or 0 < int(memory[2]) < int(memory[1]) and not int(memory[2]) % PAGE),
            'inconsistent global memory observation')
    require(rows == [
        '[DIAG][CURRENT] source=current mode=normal reason=none video=1 ps2=0 usb=1 rx=off',
        f'[DIAG][PREVIOUS] source=firmware status={status} reason={reason} entries={count}',
        '[DIAG][LAST] source=current cause=unknown',
        rows[3],
        '[DIAG][CPU] online=4 failed=0',
        '[DIAG][PCI] status=COMPLETE functions=6 omitted=0 errors=0 deferred=0',
        '[DIAG][DRIVER] type=xhci hc=0 owner=131074 generation=1 state=ready available=1 '
        'last_failure=none step=none error=0',
        '[DIAG][END] status=complete',
    ], 'wrong current or previous diagnostic')
    return line, rows


def run(args, role):
    table, block = fixture(role)
    record = {}

    def options(folder, inputs):
        opts = ['-serial', 'file:console.log', '-S']
        if table:
            (folder/'table.bin').write_bytes(table)
            inputs['table.bin'] = sha(folder/'table.bin')
            opts.extend(['-acpitable', 'file=table.bin'])
        if block:
            (folder/'record.bin').write_bytes(block)
            inputs['record.bin'] = sha(folder/'record.bin')
            opts.extend(['-device', f'loader,file=record.bin,addr={NVS:#x},force-raw=on'])
        return opts

    def observe(folder, monitor, start, timeout):
        # No writes through the monitor. The loader installs only synthetic
        # bytes in volatile RAM before the first instruction executes.
        monitor.sendall(f'pmemsave {NVS:#x} {PAGE} before.bin\n'.encode())
        before = folder/'before.bin'
        while not (before.exists() and before.stat().st_size == PAGE):
            require(time.monotonic()-start < 10, 'pre-boot physical capture timeout')
            time.sleep(.02)
        require(before.read_bytes() == block.ljust(PAGE, b'\0'), 'wrong pre-boot physical bytes')
        monitor.sendall(b'cont\n')

        def wait_for(pattern):
            while time.monotonic()-start < timeout:
                data = (folder/'console.log').read_bytes().decode('ascii', 'replace').replace('\r', '')
                require(not re.search(r'PANIC|\[EXCEPTION\]|\bFAIL(?:ED)?\b|\] ERROR[: ]', data),
                        f'{role} guest failure')
                if re.search(pattern, data, re.M):
                    return data
                time.sleep(.05)
            raise TimeoutError(f'{role} missing {pattern}')

        wait_for(r'^\[KERNEL\] Entering Main Loop\.$')
        for word, pattern in [('mem', r'^\[MEM\]\[SUMMARY\] PASS '),
                              ('cpu', r'^\[CPU_TOPOLOGY\]\[CPU\] .* slot=3 .*llc_index=\d+$')]:
            for key in [*word, 'ret']:
                monitor.sendall(f'sendkey {key} 50\n'.encode())
                time.sleep(.18)
            serial = wait_for(pattern)

        def inspect(capture, root, regions):
            record['reservation'] = check_page(folder, regions)
            require(capture('after', NVS, PAGE) == before.read_bytes(), 'record page changed')
            tables = acpi['firmware'](capture, root, regions)
            links = [i for i, sig, *_ in tables if sig == 'BERT']
            require(len(links) == bool(table), 'unexpected number of BERT links')
            if links:
                require((folder/f'sdt-{links[0]}.bin').read_bytes() == table,
                        'physical BERT differs from fixture')
            record['bert_links'] = links
        return boot['readback'](folder, monitor, serial, role, inspect)

    row = boot['run'](args, role, uart=options, silent=observe, usb_only=True)
    log = args.output/role/'console.log'
    data = log.read_bytes().decode('ascii', 'replace').replace('\r', '')
    line, rows = verify_output(role, data)
    row.update(record, serial_sha256=sha(log), metadata=line, diagnostics=rows)
    print('PASS', role, line, flush=True)
    return row


def main():
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--firmware', type=Path, default=Path('/usr/share/OVMF'))
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--timeout', type=int, default=90)
    args = parser.parse_args()
    args.legacy_loader = None
    args.firmware = args.firmware.resolve(strict=True)
    args.output.mkdir(parents=True, exist_ok=False)
    image = sha(args.image)
    rows = []
    for role in PROFILES:
        row = run(args, role)
        require(row['inputs']['disk.img'] == image, 'image changed')
        if rows:
            for name, digest in rows[0]['inputs'].items():
                require(row['inputs'][name] == digest, f'{name} changed across fixtures')
        rows.append(row)
    require(sha(args.image) == image, 'modified original image')
    receipt = dict(status='PASS', image=image, address=NVS, roles=rows)
    (args.output/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')


if __name__ == '__main__':
    main()
