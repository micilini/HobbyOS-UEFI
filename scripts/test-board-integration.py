#!/usr/bin/env python3
"""Exercise board discovery and read-only diagnostics on synthetic retained tables."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import struct
import subprocess

ROOT = Path(__file__).resolve().parents[1]
HOST = 'scripts/board-integration-host.c'
BOARD = 'kernel/src/acpi/board.c'
UNITS = [HOST, BOARD, 'kernel/src/acpi/sleep.c', 'kernel/src/acpi/aml_static.c',
         'kernel/src/drivers/device_registry.c', 'kernel/src/libc/string.c']
FILES = [*UNITS, 'scripts/test-board-integration.py', 'shared/protocol.h', 'shared/mem_map.h'] + [
    f'kernel/src/{name}.h' for name in ('acpi/acpi', 'acpi/board', 'acpi/madt', 'acpi/sleep',
                                       'acpi/aml_static', 'drivers/device_registry', 'drivers/serial',
                                       'graphics/console', 'memory/physical_layout', 'libc/memory',
                                       'libc/string', 'power/wake_status')]
MODES = {'normal': [], 'serial-console': ['-DHOBBYOS_SERIAL_CONSOLE=1'],
         'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}


def table(tag, body):
    data = bytearray(struct.pack('<4sIBB6s8sI4sI', tag, len(body)+36, 2, 0, b'HOBBY ', b'BOARD   ',
                                 1, b'TEST', 1)) + body
    data[9] = -sum(data) & 255
    return bytes(data)


def package(op, payload):
    n = len(payload)
    size = bytes([n+1]) if n < 63 else bytes([0x40 | ((n+2) & 15), (n+2) >> 4])
    return op + size + payload


def name(tag, value):
    return b'\x08' + tag + value


def device(tag, body=b''):
    return package(b'\x5b\x82', tag + name(b'_HID', b'\x0dHOB0001\0') + body)


def dependencies(*names):
    paths = b''.join(b'\\' + tag for tag in names)
    return name(b'_DEP', package(b'\x12', bytes([len(names)]) + paths))


def ports(first):
    return struct.pack('<BHB', 0x4b, first, 4)


def gsi(number):
    return struct.pack('<BHBBI', 0x89, 6, 1, 1, number)


def resources(payload):
    data = payload + b'\x79\x00'
    return name(b'_CRS', package(b'\x11', bytes([10, len(data)]) + data))


def fixtures():
    sleep = name(b'_S5_', package(b'\x12', b'\x04\x0a\x05\x0a\x06\x00\x00'))
    first = device(b'CHLD', dependencies(b'ROOT'))
    second = package(b'\x10', b'\\CHLD' + name(b'_UID', b'\x0dA =%\0') +
                     resources(ports(0x400))) + device(b'ROOT') + sleep
    isa = device(b'KBD0', resources(ports(0x400) + b'\x22\x02\x00'))
    direct = device(b'GSI9', resources(ports(0x410) + gsi(9)))
    failed = device(b'ERR3', resources(ports(0x420) + b'\x23\x08\x00\x01'))
    # The failed translation and the losing claimant must leave their I/O
    # free. Extended GSI 1 must remain 1 despite the ISA 1 -> GSI 9 override.
    def survivor(free):
        return device(b'OKAY', resources(ports(free) + ports(0x420) + gsi(1)))

    missing = device(b'MISS', dependencies(b'NIL1', b'NIL2') + resources(ports(0x400)))
    reuse = device(b'FREE', resources(ports(0x400)))
    unknown = device(b'STOP', resources(ports(0x400)) + package(b'\x14', b'_STA\0\xa4\x01'))
    return {
        'ssdt-only': (first, second),
        'alias': (first, second, 'repeat'),
        'copies': (b'', sleep, sleep),
        'both-tables': (sleep, sleep),
        'no-sleep': (b'',),
        'no-firmware': (None,),
        'reset-overlap': (sleep,),
        'invalid-link': (sleep, 'checksum'),
        'method': (package(b'\x14', b'_S5_\0\xa4\x01') + unknown + reuse,),
        'isa-first': (isa + direct + failed + survivor(0x410),),
        'gsi-first': (direct + isa + failed + survivor(0x400),),
        'missing': (missing + reuse,),
        'prior-owner': (reuse + device(b'NEXT', resources(ports(0x404))),),
        'frozen-first': (first, second),
    }


def write_tables(out, case, bodies):
    paths = []
    for i, body in enumerate(bodies):
        if body is None:
            paths.append('-')
        elif body == 'repeat':
            paths.append(paths[-1])
        else:
            path = out / f'{case}-{i}.bin'
            data = table(b'SSDT' if i else b'DSDT', b'' if body == 'checksum' else body)
            if body == 'checksum':
                data = data[:-1] + bytes([data[-1] ^ 1])
            path.write_bytes(data)
            paths.append(path)
    return paths


def expected_reservations(case):
    lines = []

    def row(index, path, claims=(), *, reason='none', owner=0, supplier=0, deps=(),
            uid='-', source=0x100000, last=None, aml='ok'):
        ident = 0x10000 + index
        generation = index + 1 + int(case == 'prior-owner')
        state = 'ready' if reason == 'none' else 'waiting' if reason == 'missing_supplier' else 'refused'
        claimed = int(state == 'ready' and bool(claims))
        lines.append(f'[RESERVATION] id={ident} generation={generation} path=\\{path} hid=HOB0001 '
                     f'uid={uid} adr_valid=0 adr=0x0 first={source:#x} last={last or source:#x} '
                     f'aml={aml} state={state} reason={reason} owner={ident if claimed else owner} '
                     f'supplier={supplier} claimed={claimed} resources={len(claims)} dependencies={len(deps)}')
        for kind, first in claims:
            lines.append(f'[RESOURCE] id={ident} kind={kind} first={first:#x} bytes={4 if kind=="io" else 1:#x}')
        for dep in deps:
            lines.append(f'[DEPENDENCY] id={ident} path=\\{dep}')

    if case in ('ssdt-only', 'alias'):
        row(0, 'CHLD', [('io', 0x400)], deps=['ROOT'], uid='A%20%3D%25', last=0x110000)
        row(1, 'ROOT', source=0x110000)
    elif case in ('isa-first', 'gsi-first'):
        winner, loser = ('KBD0', 0x400), ('GSI9', 0x410)
        if case == 'gsi-first':
            winner, loser = loser, winner
        row(0, winner[0], [('io', winner[1]), ('gsi', 9)])
        row(1, loser[0], [('io', loser[1]), ('gsi', 9)], reason='resource_busy', owner=0x10000)
        row(2, 'ERR3', [('io', 0x420)], reason='invalid_resource')
        row(3, 'OKAY', [('io', loser[1]), ('io', 0x420), ('gsi', 1)])
    elif case == 'missing':
        row(0, 'MISS', [('io', 0x400)], deps=['NIL1', 'NIL2'], reason='missing_supplier', supplier=0xffffffff)
        row(1, 'FREE', [('io', 0x400)])
    elif case == 'method':
        row(0, 'STOP', reason='unsupported', aml='unsupported')
        row(1, 'FREE', [('io', 0x400)])
    elif case == 'prior-owner':
        row(0, 'FREE', [('io', 0x400)], reason='resource_busy', owner=0x20000)
        row(1, 'NEXT', [('io', 0x404)])
    return lines


def verify(case, raw, bodies):
    if case == 'frozen-first':
        if raw != 'FROZEN\n':
            raise ValueError('unexpected discovery')
        return
    header, boot, first, second = raw.split('===report===\n')
    if first != second or first != boot.replace('source=boot', 'source=command', 1):
        raise ValueError('changed publication')
    sleep = {'ssdt-only': 'ok', 'alias': 'ok', 'copies': 'conflict', 'both-tables': 'conflict',
             'no-firmware': 'incomplete', 'invalid-link': 'incomplete', 'reset-overlap': 'ok',
             'method': 'unsupported'}.get(case, 'absent')
    control = {'reset-overlap': 'conflict', 'no-firmware': 'absent'}.get(case, 'ok')
    ready = sleep == 'ok' and control == 'ok'
    resolutions = 2 if case in ('isa-first', 'gsi-first') else 0
    if header != f'S5 {"1 5 6" if ready else "0 0 0"} resolves={resolutions}\n':
        raise ValueError('sleep admission or ISA routing')
    reservations = expected_reservations(case)
    count = sum(line.startswith('[RESERVATION]') for line in reservations)
    repeat = bodies.count('repeat')
    expected = [f'[BOARD] source=boot tables={len(bodies)-repeat} repeated={repeat} '
                f'incomplete={int(sleep=="incomplete")} reservations={count}']
    for i, body in enumerate(bodies):
        if body == 'repeat':
            continue
        physical = 0 if body is None else 0x100000 + i*0x10000
        status = 'invalid' if body in (None, 'checksum') else 'ok'
        expected.append(f'[AML] kind={"SSDT" if i else "DSDT"} physical={physical:#x} status={status}')
    expected.extend(reservations)
    expected.append('[MEMORY_SOURCE] map=UEFI smbios_inventory=not_imported spd=not_probed')
    ports_ok = control == 'ok'
    expected.append(f'[POWER_PLAN] reset={control} port={0xcf9 if ports_ok else 0:#x} '
                    f'value={15 if ports_ok else 0:#x} control={control} pm1a={0x604 if ports_ok else 0:#x} '
                    f'pm1b=0x0 s5={sleep} a={5 if sleep=="ok" else 0} b={6 if sleep=="ok" else 0}')
    if boot.splitlines() != expected:
        raise ValueError((case, expected, boot.splitlines()))


def run(out):
    out = out.resolve()
    out.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(out), ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')

    def save(label, obj):
        (out / (label + '.json')).write_text(json.dumps(obj, indent=2) + '\n')

    def hashes(base):
        return {p: hashlib.sha256((base / p).read_bytes()).hexdigest() for p in FILES}

    snapshot = out / 'sources'
    for name in FILES:
        (snapshot / name).parent.mkdir(parents=True, exist_ok=True)
        (snapshot / name).write_bytes((ROOT / name).read_bytes())
    initial = hashes(snapshot)
    save('sources', initial)

    def execute(label, args):
        argv = list(map(str, args))
        try:
            r = subprocess.run(argv, cwd=snapshot, env=env, capture_output=True, timeout=30)
            code, stdout, stderr = r.returncode, r.stdout, r.stderr
        except subprocess.TimeoutExpired as error:
            code, stdout, stderr = 'TIMEOUT', error.stdout or b'', error.stderr or b''
        (out / (label + '.out')).write_bytes(stdout)
        (out / (label + '.err')).write_bytes(stderr)
        save(label, dict(argv=argv, exit=code))
        if code or stderr:
            raise ValueError((label, code, stderr[-900:]))
        return stdout.decode('ascii')

    flags = ['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-g', '-fno-builtin',
             '-fno-pie', '-no-pie', '-Wl,--wrap=device_registry_begin', '-Wl,--wrap=device_registry_request']
    flags += ['-D'+s+'=kernel_'+s for s in ('strlen','strcmp','strncmp','strchr','strcpy','strcat')]
    cases = fixtures()
    paths = {case: write_tables(out, case, bodies) for case, bodies in cases.items()}
    for mode, options in MODES.items():
        binary = out / mode
        execute(mode + '-build', [*flags, *options, *UNITS, '-o', binary])
        for case, bodies in cases.items():
            raw = execute(mode + '-' + case, [binary, case, *paths[case]])
            verify(case, raw, bodies)
    if initial != hashes(ROOT) or initial != hashes(snapshot):
        raise ValueError('source changed')
    receipt = dict(status='PASS', hosted=len(cases)*len(MODES), cases=list(cases), modes=list(MODES),
                   authority='production board, AML, registry, power and formatter with synthetic retained '
                             'tables, simulated MADT resolution and captured console/serial sinks')
    save('receipt', receipt)
    print(json.dumps(receipt))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output)
