#!/usr/bin/env python3
"""Run ACPI discovery and the ECAM catalog against synthetic firmware in hosted C."""
import argparse
from collections import Counter, defaultdict
import hashlib
import itertools
import json
import os
from pathlib import Path
import resource
import shlex
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
SOURCES = ('scripts/pci-ecam-host.c', 'kernel/src/drivers/pci_ecam.c',
           'kernel/src/acpi/acpi.c', 'kernel/src/memory/physical_translation.c',
           'kernel/src/memory/physical_contract.c')
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
M = 1 << 20
BASE = 0xe0000000
LIMIT = 1 << 48
READY, DUP, CONTAINED = 'ready', 'duplicate', 'contained'
LOGICAL, PHYSICAL, BOTH = 'logical_conflict', 'physical_conflict', 'both_conflicts'
SEGMENT = 'unsupported_segment'
COMPARABLE = {READY, DUP, CONTAINED, LOGICAL, PHYSICAL, BOTH, SEGMENT}


def check(ok, why):
    if not ok:
        raise ValueError(why)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def write_json(path, data):
    path.write_text(json.dumps(data, indent=2, sort_keys=True) + '\n')


def checksum(data, pos):
    result = bytearray(data)
    result[pos] = 0
    result[pos] = -sum(result) & 255
    return bytes(result)


def sdt(name, payload, revision=1, oem=b'HOBBY '):
    header = struct.pack('<4sIBB6s8sI4sI', name, 36+len(payload), revision, 0,
                         oem, b'HOSTTEST', 1, b'TEST', 1)
    return checksum(header+payload, 9)


def allocation(start, end=None, base=BASE, segment=0, reserved=0):
    return struct.pack('<QHBBI', base, segment, start, start if end is None else end, reserved)


def table(*entries, oem=b'HOBBY '):
    """Expected decisions are supplied explicitly, independent of the C resolver."""
    raw = sdt(b'MCFG', bytes(8) + b''.join(value for value, _ in entries), oem=oem)
    return raw, [decision for _, decision in entries], 'ok'


def scenarios():
    # Table numbers define their physical positions. Changing the root order
    # never changes their contents or their physical allocation addresses.
    w = allocation
    a = w(4, 7)
    good = table((a, READY))
    other = (sdt(b'TEST', b''), None, 'ok')
    yield 'absent', [other]
    yield 'singletons', [table((w(0), READY), (w(4), READY), (w(255), READY))]
    yield 'full-bus-range', [table((w(0, 255), READY))]
    yield 'one-mib-alignment', [table((w(4, 7, BASE + M), READY))]
    yield 'last-address', [table((w(255, base=LIMIT-256*M), READY))]
    yield 'adjacent', [good, table((w(0, 3), READY), (w(8, 255), READY)), other]
    yield 'identical', [good, table((a, DUP))]
    yield 'different-headers', [good, table((a, DUP), oem=b'OTHER ')]
    yield 'different-order', [table((w(4), READY), (w(5), READY)),
                              table((w(5), DUP), (w(4), DUP))]
    yield 'within-table', [table((a, READY), (a, DUP), (w(8), READY))]
    yield 'repeated-link', [good]
    yield 'logical', [table((a, LOGICAL)), table((w(7, 8, BASE-256*M), LOGICAL))]
    yield 'physical', [table((a, PHYSICAL)), table((w(20, 23, BASE-13*M), PHYSICAL))]
    yield 'partial', [table((a, BOTH)), table((w(7, 8), BOTH))]
    yield 'nested', [table((a, BOTH), (w(6), BOTH))]
    # A prefix is safe only across distinct tables with the same bus-zero
    # translation and first bus. No entry is extended or spliced into another.
    full, short = w(0, 255, 0xc0000000), w(0, 224, 0xc0000000)
    wide, small = table((full, READY)), table((short, CONTAINED), oem=b'SMALL ')
    yield 'prefix', [wide, small]
    yield 'prefix-high-address', [small, wide]
    yield 'prefix-nonzero', [table((w(4), CONTAINED)), good]
    yield 'prefix-chain', [small, table((w(0, 127, 0xc0000000), CONTAINED)), wide]
    yield 'prefix-copies', [small, wide, small, table((full, DUP))]
    yield 'prefix-same-table', [table((short, BOTH), (full, BOTH))]
    yield 'prefix-same-table-copy', [table((short, BOTH), (full, BOTH)), table((full, BOTH))]
    yield 'different-start', [table((a, BOTH)), table((w(5, 7), BOTH))]
    yield 'prefix-tail-logical', [table((full, LOGICAL)), table((short, LOGICAL)),
                                  table((w(255), LOGICAL))]
    yield 'prefix-tail-physical', [table((short, PHYSICAL)), table((full, PHYSICAL)),
                                   table((w(255, base=0xc0000000, segment=1), SEGMENT))]
    yield 'prefix-different-base', [table((a, BOTH)), table((w(4, 5, BASE+M), BOTH))]
    yield 'prefix-protected-tail', [table((w(0, 5, 0xa3000000), 'protected')),
                                    table((w(0, 3, 0xa3000000), READY))]
    yield 'duplicates-conflict', [table((a, LOGICAL)), table((a, LOGICAL)),
                                  table((w(6, 9, BASE-256*M), LOGICAL), (w(10), READY))]
    yield 'conflict-chain', [table((a, LOGICAL)), table((w(6, 9, BASE-256*M), BOTH)),
                             table((w(16, 19, BASE-265*M), PHYSICAL), (w(40), READY))]
    yield 'other-segment', [good, table((w(4, 7, BASE-256*M, 5), SEGMENT))]
    yield 'shared-physical', [table((a, PHYSICAL)), table((w(7, 8, BASE, 1), SEGMENT))]
    yield 'duplicate-segment', [table((w(4, 7, BASE, 65535), SEGMENT)),
                                table((w(4, 7, BASE, 65535), SEGMENT))]
    yield 'invalid-entries', [table((w(4, 7, reserved=1), 'entry_reserved'),
                                    (w(7, 4), 'bus_range'), (w(4, base=BASE+1), 'alignment'),
                                    (w(4, base=0), 'address_range'),
                                    (w(4, base=LIMIT-4*M), 'address_range'),
                                    (w(255, base=(1<<64)-M), 'address_range'),
                                    (a, READY))]
    yield 'protected', [table((w(0, base=0x04000000), 'protected'),
                              (w(0, base=0x02000000), 'protected'),
                              (w(0, 5, 0xa3000000), 'protected'),
                              (w(0, base=0xa3600000), READY))]
    # Physical conflicts apply only between physically admissible windows.
    # Segment 1 intersects RAM at the end of bus 5. Its overlap with buses
    # 6 and 7 therefore does not disqualify the valid segment 0 window.
    yield 'protected-segment', [table((w(0, 7, 0xa3000000, 1), 'protected')),
                                table((w(6, 7, 0xa3000000), READY))]
    payload = bytes(8) + a
    invalid = {
        'empty': (sdt(b'MCFG', bytes(8)), 'invalid_table', 'ok'),
        'tail': (sdt(b'MCFG', payload + b'X'), 'invalid_table', 'ok'),
        'reserved': (sdt(b'MCFG', bytes(7) + b'X' + a), 'table_reserved', 'ok'),
        'revision': (sdt(b'MCFG', payload, 2), 'unsupported_revision', 'ok'),
        'short': (sdt(b'MCFG', bytes(7)), 'acpi_rejected', 'invalid'),
        'checksum': (good[0][:-1] + b'X', 'acpi_rejected', 'checksum'),
    }
    for key, bad in invalid.items():
        yield 'beside-'+key, [bad, good]
    yield 'root-limit', [table((w(i), READY)) for i in range(256)]
    yield 'record-limit', [table(*[(w(i), state) for i in range(256)]) for state in (READY, DUP)]
    # A conflict beyond the limit must never leave the prefix authorized.
    many = sdt(b'MCFG', bytes(8) + a*512)
    conflict = sdt(b'MCFG', bytes(8) + w(5, base=BASE-256*M))
    yield 'over-limit', [(many, 'no_space', 'ok'), (conflict, 'no_space', 'ok')]
    yield 'single-oversize', [(sdt(b'MCFG', bytes(8) + a*513), 'no_space', 'ok')]
    yield 'over-with-rejected', [(many, 'no_space', 'ok'), invalid['checksum']]


def fixture(models, order, wide):
    high = (1 << 32) if wide else 0
    root = 0x90007 + high
    locations = [high+0x200003+2*M*i for i in range(len(models))]
    ptrs = b''.join(struct.pack('<Q' if wide else '<I', locations[i]) for i in order)
    root_data = sdt(b'XSDT' if wide else b'RSDT', ptrs)
    rsdp = checksum(struct.pack('<8sB6sBI', b'RSD PTR ', 0, b'HOBBY ', 2 if wide else 0,
                                0 if wide else root), 8)
    if wide:
        rsdp = checksum(rsdp + struct.pack('<IQI', 36, root, 0), 32)
    regions = [(0x80003, rsdp), (root, root_data)]
    regions.extend((locations[i], model[0]) for i, model in enumerate(models))
    data = struct.pack('<I', len(regions))
    for pa, raw in regions:
        data += struct.pack('<QI', pa, len(raw)) + raw
    return data, [locations[i] for i in order]


def expected(models, order, locations):
    tables = Counter()
    groups = defaultdict(list)
    rows = []
    probes = ready = 0
    for pos, key in enumerate(order):
        raw, states, _ = models[key]
        if isinstance(states, list):
            tables[raw] += 1
            for j, state in enumerate(states):
                if state in COMPARABLE:
                    groups[raw[44+16*j:60+16*j]].append(locations[pos]+44+16*j)
    for pos, key in enumerate(order):
        raw, states, acpi = models[key]
        if states is None:
            continue
        header = (pos, locations[pos], len(raw))
        if isinstance(states, str):
            rows.append((*header, 0, 0xffffffff, *([0]*9), acpi, states))
            continue
        for j, state in enumerate(states):
            value = raw[44+16*j:60+16*j]
            base, segment, start, end, _ = struct.unpack('<QHBBI', value)
            group = groups[value] if state in COMPARABLE else []
            first = size = 0
            if group or state == 'protected':
                first = base + start*M
                size = (1 + end - start)*M
            source = locations[pos]+44+16*j
            if state == READY and key in order[:pos]:
                state = DUP
            if state == READY:
                ready += 1
                probes += 3 if len(states) > 1 else 2
            owner = min(group, default=0)
            if state == CONTAINED:
                wider = [(key[11], min(sources)) for key,sources in groups.items()
                         if key[:11] == value[:11] and key[11] > end]
                owner = max(wider)[1]
            rows.append((*header, tables[raw], j, source, segment, start, end, base, first,
                         size, len(group), owner, acpi, state))
    retained = 2 + sum(model[2] == 'ok' for model in models)
    lines = ['ROW '+' '.join(map(str, row)) for row in rows]
    lines.append(f'DONE {len(order)} {len(rows)} {ready} {probes} {retained}')
    # Exclude only the position within the root when comparing permutations.
    return lines, sorted(row[1:] for row in rows), ready, probes


def cases():
    for label, models in scenarios():
        natural = tuple(range(len(models)))
        if label == 'repeated-link':
            orders = [(0, 0)]
        elif len(models) <= 3:
            orders = list(itertools.permutations(natural))
        else:
            orders = [natural, natural[::-1]]
        for wide in (False, True):
            reference = None
            for index, order in enumerate(orders):
                name = f'{"xsdt" if wide else "rsdt"}-{label}-{index}'
                data, addresses = fixture(models, order, wide)
                lines, normalized, ready, probes = expected(models, order, addresses)
                if reference is None:
                    reference = normalized
                check(reference == normalized, 'oracle changed under permutation '+name)
                yield name, data, lines, ready, probes


def run(out):
    env = dict(PATH='/usr/bin:/bin', HOME=str(out), TMPDIR=str(out), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:abort_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    commands = []
    inputs = {'scripts/test-pci-ecam.py': sha(Path(__file__).read_bytes())}

    def call(name, command, data=None):
        proc = subprocess.run(command, input=data, env=env, cwd=out, capture_output=True, timeout=90)
        (out/(name+'.stdout')).write_bytes(proc.stdout)
        (out/(name+'.stderr')).write_bytes(proc.stderr)
        commands.append(dict(name=name, command=[str(s).replace(str(ROOT), '$TREE') for s in command],
                             stdin=sha(data) if data else None, exit=proc.returncode,
                             stdout=sha(proc.stdout), stderr=sha(proc.stderr)))
        if proc.returncode or proc.stderr:
            write_json(out/'commands.json', commands)
            raise ValueError(f'{name} exit={proc.returncode} '+proc.stderr[:500].decode(errors='replace'))
        return proc.stdout.decode('ascii')

    compiler = call('compiler', ['gcc', '--version']).splitlines()[0]
    tests = list(cases())
    check(len(tests) == len(set(t[0] for t in tests)), 'duplicate case')
    for name, data, lines, _, _ in tests:
        (out/(name+'.bin')).write_bytes(data)
        (out/(name+'.expected')).write_text('\n'.join(lines)+'\n')
    executions = []
    for mode, flags in MODES.items():
        objects = []
        for i, source in enumerate(SOURCES):
            prefix = f'{mode}-{i}'
            objects.append(prefix+'.o')
            call(prefix, ['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-O2', '-g',
                          '-fno-pie', '-ffunction-sections', '-fdata-sections',
                          '-DHOBBYOS_MAX_CPUS=2048', '-DHOBBYOS_DEBUG_ASSERT=0',
                          '-ffile-prefix-map='+str(ROOT)+'=TREE', '-MMD', '-MF', prefix+'.d',
                          *flags, '-c', ROOT/source, '-o', objects[-1]])
            deps = (out/(prefix+'.d')).read_text().replace('\\\n', ' ').split(': ', 1)[1]
            for path in map(Path, shlex.split(deps)):
                key = str(path.resolve().relative_to(ROOT))
                digest = sha(path.read_bytes())
                check(inputs.setdefault(key, digest) == digest, 'changed dependency '+key)
        call(mode+'-link', ['gcc', '-no-pie', *flags, *objects, '-Wl,--gc-sections', '-o', mode])
        symbols = call(mode+'-symbols', ['nm', '--defined-only', mode]).splitlines()
        for symbol in ('init_acpi', 'acpi_inventory_at', 'pci_ecam_init', 'pci_ecam_extent',
                       'physical_contract_init', 'physical_device_extent_allowed'):
            check(any(s.endswith(' T '+symbol) for s in symbols), 'missing kernel symbol '+symbol)
        for name, data, lines, ready, probes in tests:
            tag = mode+'-'+name
            actual = call(tag, ['./'+mode], data).splitlines()
            if actual != lines:
                write_json(out/'commands.json', commands)
                index = next((i for i, pair in enumerate(zip(actual, lines)) if pair[0] != pair[1]),
                             min(len(actual), len(lines)))
                raise ValueError(f'{tag} line {index+1} expected {lines[index:index+1]} got {actual[index:index+1]}')
            executions.append(dict(case=tag, ready=ready, probes=probes, rows=len(lines)-1))
    check(all(sha((ROOT/path).read_bytes()) == value for path, value in inputs.items()), 'source drift')
    write_json(out/'commands.json', commands)
    result = dict(status='PASS_PCI_ECAM', compiler=compiler, variants=MODES, inputs=inputs,
                  firmware_sets=len(tests), executions=len(executions), cases=executions,
                  commands_sha256=sha((out/'commands.json').read_bytes()), hardware=False)
    write_json(out/'result.json', result)
    print(result['status'], 'firmware_sets', len(tests), 'executions', len(executions))


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', required=True, type=Path, help='new output directory')
    out = parser.parse_args().output.resolve()
    os.umask(0o077)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    out.mkdir(parents=True, exist_ok=False)
    try:
        run(out)
    except Exception as exc:
        write_json(out/'refusal.json', dict(status='REFUSED', error=str(exc)))
        print('REFUSED', exc, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
