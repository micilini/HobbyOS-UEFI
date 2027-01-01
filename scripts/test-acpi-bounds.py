#!/usr/bin/env python3
"""Exercise the real kernel ACPI inventory once per process with hosted mappings."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'kernel/src/acpi/acpi.c'
FORMATTER = ROOT / 'kernel/src/libc/string.c'
HOST = ROOT / 'scripts/acpi-bounds-host.c'
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
OUTPUT_MODES = ('normal', 'muted', 'omitted')
CASES = (
    'rsdp-largest', 'rsdp-oversize', 'rsdp-signature', 'rsdp-base-sum', 'rsdp-extended-sum',
    'rsdp-revision', 'rsdp-short-base', 'rsdp-short-extension', 'rsdp-short-length', 'rsdp-long-length',
    'rsdp-max-length', 'rsdp-overflow', 'rsdp-physical-limit', 'rsdp-null', 'rsdp-no-handoff',
    'rsdp-pressure', 'rsdp-unmapped', 'root-rsdt-stride', 'root-rsdt-signature', 'root-empty',
    'root-over-limit', 'fallback-limit', 'root-limit', 'root-stride', 'root-signature',
    'fallback-signature', 'root-checksum', 'fallback-checksum', 'root-small', 'root-overflow',
    'fallback-overflow', 'root-unmapped', 'fallback-unmapped', 'root-pressure', 'fallback-pressure',
    'root-missing-body', 'root-unsupported', 'child-zero', 'child-overflow', 'child-limit',
    'child-limit-prefix', 'child-limit-body', 'child-cycle', 'child-repeated-root', 'child-direct-dsdt',
    'child-covers-rsdp', 'child-short-wdat', 'child-short-wdrt', 'child-short-spcr',
    'child-size-limit', 'child-high-byte', 'child-control', 'child-checksum', 'child-short',
    'child-empty', 'child-max-int', 'child-oversize', 'child-incomplete', 'child-changed-length',
    'child-changed-signature', 'child-changed-sum', 'child-no-header', 'child-busy', 'child-unsupported',
    'child-pressure-header', 'child-pressure-body', 'duplicates-pressure', 'duplicates-both-invalid', 'duplicates-first-invalid',
    'indirect-short-fadt', 'indirect-legacy', 'indirect-zero-extended', 'indirect-none', 'indirect-checksum',
    'indirect-pressure', 'indirect-signature', 'indirect-overflow', 'xsdt', 'rsdt',
    'distinct-limit', 'selection-rsdt-only', 'selection-both-invalid', 'selection-no-root',
    'selection-bad-rsdp', 'child-exact-end', 'child-across-pages',
    'child-null-view', 'child-short-view', 'child-aliased-view', 'child-quarantine',
    'child-overlap-prefix', 'child-overlap-body', 'child-overlap-rsdp', 'child-short-mcfg',
    'child-short-apic', 'child-short-hpet', 'child-short-srat', 'child-short-slit',
)
# Case-specific changes must compile, then fail in the named C witness.
MUTANTS = [
    ('rsdp-base', 'if (!checksum_valid(view.cpu, 20))',
     'if (view.bytes == 0)', 'rsdp-base-sum'),
    ('rsdp-extension', 'if (!checksum_valid(view.cpu, view.bytes))\n            return',
     'if (view.bytes == 0)\n            return', 'rsdp-extended-sum'),
    ('physical-range', 'bytes <= PHYSICAL_ADDRESS_LIMIT - physical;',
     'bytes <= PHYSICAL_ADDRESS_LIMIT;', 'child-limit-body'),
    ('root-type', 'if (!signature_is(sig, expected))',
     'if (!printable(expected))', 'root-signature'),
    ('root-stride', 'if (!links || links % width)', 'if (!links)', 'root-stride'),
    ('count-limit', 'links / width > ACPI_ROOT_ENTRY_LIMIT',
     'links / width >= ACPI_ROOT_ENTRY_LIMIT', 'root-limit'),
    ('fallback', 'else if (rsdp->rsdt_address)',
     'else if (!rsdp->xsdt_address && rsdp->rsdt_address)', 'fallback-checksum'),
    ('mapping-pressure', 'case MAPPING_NO_MEMORY:\n            return ACPI_TABLE_NO_SPACE;',
     'case MAPPING_NO_MEMORY:\n            return ACPI_TABLE_UNMAPPED;', 'child-pressure-body'),
    ('changed-header', 'if (memcmp(view.cpu, &header, sizeof(header)))',
     'if (!view.bytes)', 'child-changed-length'),
    ('sdt-checksum', 'if (!checksum_valid(view.cpu, view.bytes))\n        return',
     'if (view.bytes == 0)\n        return', 'child-checksum'),
    ('release', 'status = release_view(view, ACPI_TABLE_OK);',
     'status = ACPI_TABLE_OK;', 'child-quarantine'),
    ('index', 'entry->index = i;', 'entry->index = prev;', 'xsdt'),
    ('duplicates', '++count;', 'if (!count) ++count;', 'xsdt'),
    ('dsdt', 'FADT_HAS(x_dsdt) && f->x_dsdt ? f->x_dsdt : f->dsdt',
     'f->dsdt', 'indirect-checksum'),
    ('late-map', 'static void list_tables(bool debug)\n{',
     'static void list_tables(bool debug)\n{ mapping_view_t v; '
     '(void)firmware_mapping_acquire(g_acpi.rsdp.physical, 20, &v);', 'xsdt'),
    # Keep every output byte, splitting just the debug APIC identifier.
    # Comparing the joined text would accept this implementation.
    ('fragmented-line', '    write(n > 0 && (size_t)n < sizeof(line)',
     '''    if (write == console_write_debug && n > 4 && (size_t)n < sizeof(line)) {
        for (int i = 0; i <= n - 4; ++i) {
            if (memcmp(line + i, "APIC", 4)) continue;
            line[i + 2] = 0;
            write(line);
            line[i + 2] = 'I';
            write(line + i + 2);
            return;
        }
    }
    write(n > 0 && (size_t)n < sizeof(line)''', 'xsdt'),
]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(out):
    os.umask(0o077)
    out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    files = [SOURCE, SOURCE.with_suffix('.h'), FORMATTER, FORMATTER.with_suffix('.h'),
             HOST, Path(__file__).resolve(),
             ROOT / 'kernel/src/memory/firmware_mapping.h', ROOT / 'kernel/src/memory/owned_mapping.h',
             ROOT / 'kernel/src/memory/physical_layout.h', ROOT / 'kernel/src/memory/boot_address.h']
    inputs = {str(p.relative_to(ROOT)): sha(p) for p in files}
    if set(re.findall(r'CASE\("([^"]+)"\)', HOST.read_text())) != set(CASES) or len(CASES) != len(set(CASES)):
        raise ValueError('Unexpected scenario population')
    (out / 'inputs.json').write_text(json.dumps(inputs, indent=2) + '\n')
    env = dict(os.environ, TMPDIR=str(out), LC_ALL='C',
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    commands = out / 'commands.jsonl'

    def execute(label, argv, witness=None):
        argv = list(map(str, argv))
        proc = subprocess.run(argv, cwd=ROOT, env=env, timeout=30, capture_output=True, text=True)
        with commands.open('a') as log:
            log.write(json.dumps(dict(label=label, argv=argv, exit=proc.returncode, witness=witness,
                                      stdout=proc.stdout, stderr=proc.stderr)) + '\n')
        passed = proc.returncode == 0 and not proc.stderr
        if witness:
            passed = (proc.returncode == 97 and not proc.stdout and
                      proc.stderr.startswith('HOST_REFUSAL ' + witness + ' '))
            if label == 'mutant-fragmented-line':
                passed = passed and r"strchr(s, '\n') == s + n - 1" in proc.stderr
        if not passed:
            raise RuntimeError(f'{label} exit={proc.returncode} {proc.stderr[-1600:]}')
        return proc.stdout

    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror',
              '-fno-pie', '-no-pie', '-ffunction-sections', '-fdata-sections',
              '-Wl,--gc-sections', '-DHOBBYOS_SELFTEST=1', '-DHOBBYOS_DEBUG_ASSERT=0',
              '-DHOBBYOS_MAX_CPUS=2048', '-Ikernel/src/acpi']

    # Keep the hosted libc and sanitizer interceptors for ordinary string
    # operations. Only the real kernel formatter is used for the ACPI listing.
    rename = ['-D'+s+'=kernel_'+s for s in ('strlen','strcmp','strncmp','strchr','strcpy','strcat')]

    def build(label, path, mode='normal'):
        binary = out / label
        obj = out / (mode + '-string.o')
        execute(label + '-build', [*common, *MODES[mode], HOST, path, obj, '-o', binary])
        symbols = execute(label + '-symbols', ['nm', '--defined-only', binary])
        if ' acpi_enable_mode\n' in symbols or ' init_acpi\n' not in symbols:
            raise ValueError('Expected discovery without the privileged ACPI mode handler')
        if ' T kvsnprintf\n' not in symbols:
            raise ValueError('Missing kernel formatter')
        return binary

    rows = []
    references = {}
    for mode, flags in MODES.items():
        execute(mode + '-formatter', [*common, *flags, '-fno-builtin', *rename, '-c',
                                     FORMATTER, '-o', out / (mode + '-string.o')])
        binary = build(mode, SOURCE, mode)
        errors = []
        for case in CASES:
            for printing in OUTPUT_MODES:
                label = f'{mode}-{case}-{printing}'
                try:
                    row = json.loads(execute(label, [binary, case, printing]))
                except RuntimeError as exc:
                    errors.append(str(exc))
                    break
                if row['case'] != case or row['queries'] != 4 or row['late_maps'] != 0:
                    raise ValueError(f'Incomplete run {label}')
                if row != references.setdefault(case, row):
                    raise ValueError(f'Metadata or mapping drift {label}')
                rows.append(dict(mode=mode, output=printing, **row))
        (out / 'cases.json').write_text(json.dumps(rows, indent=2) + '\n')
        if errors:
            raise RuntimeError('\n'.join(errors))
        print(mode, len(CASES), 'cases x', len(OUTPUT_MODES), 'console modes', flush=True)

    source = SOURCE.read_text()
    controls = {}
    for label, old, new, case in MUTANTS:
        if case not in references or source.count(old) != 1:
            raise ValueError('Unexpected mutation site for ' + label)
        path = out / ('mutant-' + label + '.c')
        path.write_text(source.replace(old, new))
        binary = build('mutant-' + label, path)
        execute('mutant-' + label, [binary, case, 'normal'], case)
        controls[label] = dict(witness=case, sha256=sha(path))

    if len(rows) != len(CASES) * len(OUTPUT_MODES) * len(MODES) or not controls:
        raise ValueError('Incomplete run population')
    if any(sha(ROOT / path) != digest for path, digest in inputs.items()):
        raise ValueError('Input changed during execution')
    receipt = dict(status='PASS_ACPI_BOUNDS_HOST', inputs=inputs, modes=MODES,
                   output_modes=OUTPUT_MODES, unique_cases=len(CASES), executions=len(rows),
                   queries=sum(row['queries'] for row in rows), rejected_mutants=controls,
                   late_maps=sum(row['late_maps'] for row in rows),
                   cases_sha256=sha(out / 'cases.json'), commands_sha256=sha(commands),
                   scope='Kernel ACPI inventory with mocked firmware mappings, console and locks. No hardware.')
    (out / 'receipt.json').write_text(json.dumps(receipt, indent=2) + '\n')
    print(receipt['status'], len(rows), 'executions,', len(controls), 'compiling mutants rejected')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', type=Path, required=True, help='Fresh directory for host evidence')
    run(parser.parse_args().output.resolve())
