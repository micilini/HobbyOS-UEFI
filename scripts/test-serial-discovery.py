#!/usr/bin/env python3
"""Check the EFI UART discovery and output path with real C and hosted firmware."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'bootloader/src/serial.c'
HOST = ROOT / 'scripts/serial-discovery-host.c'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
PROFILES = {'default': (1, 0), 'legacy': (0, 0), 'offsets': (1, 1)}
EXPECTED = dict(discovery=13, acpi=38, pci=10)
SEAMS = [
    ('''static inline void outb_u8(uint16_t port, uint8_t val)
{
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}''', 'static inline void outb_u8(uint16_t p, uint8_t v) { host_out(p, v); }'),
    ('''static inline uint8_t inb_u8(uint16_t port)
{
    uint8_t ret;
    __asm__ volatile("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}''', 'static inline uint8_t inb_u8(uint16_t p) { return host_in(p); }'),
]
# Each mutant must compile and be rejected for the named case.
MUTANTS = [
    ('sources', 'sources[slot] |= source;', 'sources[slot] = source;', 'spcr-pci-late'),
    ('dedup', 'if (!sources[slot]) candidates', 'candidates', 'spcr-pci-late'),
    ('stall', 'if (stalled[index]) return 0;', 'if (stalled[index] > 1) return 0;', 'stalled-banner'),
    ('lcr', 'actual == test', 'actual != old', 'lcr-probe'),
    ('width', 'gas->BitWidth != 8', 'gas->BitWidth < 8', 'spcr-width'),
    ('spcr-truncation', '(gas->Address', '((uint16_t)gas->Address', 'spcr-high'),
    ('bar-truncation', 'uint64_t base = bar & ~3u;', 'uint64_t base = (uint16_t)(bar & ~3u);', 'bar-high'),
    ('checksum', 'acpi_checksum8(header, header->Length)', '0', 'spcr-checksum'),
    ('coverage', '!covered(map, addr, header->Length)', '0', 'spcr-body'),
    ('readback', 'readback == (UINT16)(command | 1u)', '(readback & 1u)', 'readback-bits'),
]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(out):
    os.umask(0o077)
    out.mkdir(parents=True, exist_ok=False)
    files = [SOURCE, SOURCE.with_suffix('.h'), HOST, Path(__file__).resolve(),
             ROOT / 'shared/protocol.h', ROOT / 'shared/mem_map.h']
    inputs = {str(path.relative_to(ROOT)): sha(path) for path in files}
    env = dict(os.environ, TMPDIR=str(out), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    commands = []

    def execute(label, argv, witness=None):
        argv = list(map(str, argv))
        proc = subprocess.run(argv, cwd=ROOT, env=env, timeout=60, capture_output=True)
        (out / (label + '.stdout')).write_bytes(proc.stdout)
        (out / (label + '.stderr')).write_bytes(proc.stderr)
        commands.append(dict(label=label, argv=argv, exit=proc.returncode, witness=witness))
        (out / 'commands.json').write_text(json.dumps(commands, indent=2) + '\n')
        passed = proc.returncode == 0 and not proc.stderr
        if witness:
            passed = proc.returncode == 97 and proc.stderr.startswith(('HOST_REFUSAL ' + witness + ' ').encode())
        if not passed:
            raise RuntimeError(f'{label} returned {proc.returncode}: {proc.stderr.decode(errors="replace")[-1400:]}')
        return proc.stdout

    source = SOURCE.read_text()
    for old, new in SEAMS:
        if source.count(old) != 1:
            raise ValueError('Unexpected hardware seam')
        source = source.replace(old, new)
    if '__asm__' in source:
        raise ValueError('Unexpected assembly in the hosted source')
    actual = out / 'serial.actual.c'
    actual.write_text(source)
    common = ['gcc', '-std=gnu11', '-fshort-wchar', '-Wall', '-Wextra', '-Werror',
              '-I/usr/include/efi', '-I/usr/include/efi/x86_64', '-I/usr/include/efi/protocol',
              '-Ibootloader/src']
    execute('wrapper', [*common, '-fpic', '-mno-red-zone', '-fno-stack-protector',
            '-DEFI_FUNCTION_WRAPPER', '-DHOBBYOS_SERIAL_INCLUDE_KNUP_FALLBACK=1',
            '-c', SOURCE, '-o', out / 'serial.o'])

    def build(label, path, config=1, offsets=0, mode='normal'):
        binary = out / label
        execute(label + '-build', [*common, '-O2', '-g', '-fno-pie', '-no-pie',
                '-DGNU_EFI_USE_MS_ABI', f'-DBOOT_SERIAL_ACTUAL_SOURCE="{path}"',
                f'-DHOBBYOS_SERIAL_INCLUDE_KNUP_FALLBACK={config}',
                f'-DHOBBYOS_SERIAL_SCAN_KNUP_OFFSETS={offsets}', *MODES[mode], HOST, '-o', binary])
        return binary

    results = {}
    for profile, (config, offsets) in PROFILES.items():
        for mode in MODES:
            label = profile + '-' + mode
            counts = json.loads(execute(label, [build(label, actual, config, offsets, mode)]))
            if counts != dict(EXPECTED, config=config, offsets=offsets):
                raise ValueError(f'{label} incomplete population: {counts}')
            results[label] = counts
            print(label, counts, flush=True)

    controls = {}
    for label, old, new, case in MUTANTS:
        expected = 2 if label == 'spcr-truncation' else 1
        if source.count(old) != expected:
            raise ValueError('Unexpected mutation site for ' + label)
        path = out / (label + '.c')
        path.write_text(source.replace(old, new))
        execute(label, [build(label, path)], case)
        controls[label] = dict(witness=case, sha256=sha(path))
    if any(sha(ROOT / path) != digest for path, digest in inputs.items()):
        raise ValueError('Input changed during execution')
    receipt = dict(status='PASS_SERIAL_DISCOVERY_HOST', inputs=inputs, profiles=results,
                   total_cases=len(results) * sum(EXPECTED.values()), rejected_mutants=controls,
                   actual_sha256=sha(actual), commands_sha256=sha(out / 'commands.json'),
                   scope='Real EFI C with mock port I/O, memory map and PCI services. No physical serial test.')
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(receipt['status'], receipt['total_cases'], 'cases,', len(controls), 'compiling mutants rejected')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', type=Path, required=True, help='Fresh directory for host evidence')
    run(parser.parse_args().output.resolve())
