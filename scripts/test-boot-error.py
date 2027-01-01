#!/usr/bin/env python3
"""Exercise the production ACPI previous-boot snapshot with immutable, guarded mappings."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import resource
import signal
import subprocess

ROOT = Path(__file__).resolve().parent.parent
HOST = Path('scripts/boot-error-host.c')
SOURCE = Path('kernel/src/acpi/boot_error.c')
PHYSICAL = Path('kernel/src/memory/physical_contract.c')
CASES = """
absent bad-cpu bad-extent bad-origin bad-table beyond-copy block-reserved changed
copy-bound count-high count-low data-length data-wrap different empty entry-revision
entry-severity entry-wrap exact-page guid header-length hole last-link limit loader
mmio multiple no-map no-table no-valid overlap payload ram raw-long raw-overlap
raw-wrap read-protected reclaim rejected release revision same severity short-region
short-table signature stale-length too-long two-sections uncached unready valid
validation wrap wrong-kind zero zero-pa zero-sections
""".split()
MODES = {'normal': (), 'asan': ('-fsanitize=address', '-fno-omit-frame-pointer'),
         'ubsan': ('-fsanitize=undefined', '-fno-sanitize-recover=all')}
NO_READ = 'requested && bytes == requested && physical == address'
WRONG_STATUS = 'snap->status == status'
MUTANTS = {
    'trust-table': ('bad-table', 'if (sum || memcmp', 'if (memcmp', NO_READ),
    'merge-links': ('different', 'source != link->physical', '!source', NO_READ),
    'claim-ram': ('ram', 'r->type != EFI_ACPI_MEMORY_NVS',
                  'r->type != EFI_ACPI_MEMORY_NVS && r->type != EFI_CONVENTIONAL_MEMORY', NO_READ),
    'assume-wb': ('uncached', '!(r->attributes & WB_ATTRIBUTE) ||', '', NO_READ),
    'skip-gap': ('hole', 'r->first > first ||', '', NO_READ),
    'partial-range': ('beyond-copy', 'reserved_storage(table->address, bytes)',
                      'reserved_storage(table->address, sizeof(scratch))', NO_READ),
    'ignore-origin': ('bad-origin', 'view.physical == table->address &&', '', WRONG_STATUS),
    'ignore-release': ('release', 'owned_mapping_release(view.handle) != MAPPING_OK',
                       'owned_mapping_release(view.handle) == MAPPING_INVALID', WRONG_STATUS),
    'partial-record': ('copy-bound', 'if (bytes < result.region_bytes)',
                       'if (bytes > result.region_bytes)', WRONG_STATUS),
    'reserved-bits': ('block-reserved', '(status >> 14) ||', '', 'snap->reason == reason'),
    'wrap-raw': ('raw-wrap', '(uint64_t)block.raw_offset +', 'block.raw_offset +', WRONG_STATUS),
    'accept-extra': ('count-low', 'if (remaining)\n', 'if (remaining > 72)\n', WRONG_STATUS),
    'short-header': ('header-length', 'remaining < ENTRY_HEADER_BYTES',
                     'remaining < 64u', WRONG_STATUS),
    'expose-partial': ('entry-wrap', 'uint32_t status = block.status;',
                       'uint32_t status = result.block_status = block.status;',
                       'snap->block_status == block'),
    'retain-copy': ('two-sections', 'private_copy[i] = 0;', 'private_copy[i] = scratch[i];',
                    'scratch[i] == 0'),
}


def digest(path):
    return hashlib.sha256((ROOT / path).read_bytes()).hexdigest()


def campaign(output):
    out = output.resolve()
    out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(out),
               ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1')
    receipt = []
    text = (ROOT/SOURCE).read_text()
    fixtures = re.findall(r'AT\("([a-z-]+)"\)', (ROOT/HOST).read_text())
    if sorted(set(fixtures)) != CASES:
        raise ValueError('fixture list drift')
    files = [Path(__file__), HOST, SOURCE, SOURCE.with_suffix('.h'), SOURCE.with_name('acpi.h'),
             PHYSICAL, PHYSICAL.with_name('physical_internal.h'), PHYSICAL.with_name('physical_layout.h'),
             PHYSICAL.with_name('firmware_mapping.h'), PHYSICAL.with_name('owned_mapping.h'),
             PHYSICAL.with_name('physical_translation.h'), Path('shared/mem_map.h')]

    def hashes():
        return {str((ROOT/name).relative_to(ROOT)): digest(name) for name in files}
    inputs = hashes()
    (out/'inputs.json').write_text(json.dumps(inputs, indent=2)+'\n')

    def execute(name, command):
        run = subprocess.run(list(map(str, command)), cwd=ROOT, env=env, capture_output=True,
                             timeout=60, text=True)
        (out/(name+'.out')).write_text(run.stdout)
        (out/(name+'.err')).write_text(run.stderr)
        receipt.append(dict(name=name, command=run.args, exit=run.returncode))
        with (out/'commands.jsonl').open('a') as audit:
            audit.write(json.dumps(receipt[-1])+'\n')
        return run

    def build(name, source, flags=()):
        binary = out/name
        run = execute(name+'-build', ['gcc', '-Wall', '-Wextra', '-Werror', '-g', '-O2',
                      '-std=gnu11', '-fno-pie', '-no-pie', '-fno-builtin', '-ffunction-sections',
                      '-fdata-sections', '-Wl,--gc-sections', '-iquote', SOURCE.parent,
                      f'-DBOOT_ERROR_SOURCE="{source}"', *flags, HOST, PHYSICAL, '-o', binary])
        if run.returncode or run.stderr:
            raise RuntimeError((name, 'compile failed', run.stderr[-1200:]))
        return binary

    for mode, flags in MODES.items():
        binary = build(mode, ROOT/SOURCE, flags)
        for case in CASES:
            run = execute(mode+'-'+case, [binary, case])
            if run.returncode or run.stdout != f'PASS {case}\n' or run.stderr:
                raise RuntimeError((mode, case, run.returncode, run.stdout, run.stderr[-1200:]))
    for name, (case, before, after, witness) in MUTANTS.items():
        if text.count(before) != 1:
            raise ValueError((name, 'source drift'))
        mutant = out/(name+'.c')
        mutant.write_text(text.replace(before, after))
        run = execute(name, [build(name, mutant), case])
        if (run.returncode != -signal.SIGABRT or run.stdout or
                'Assertion' not in run.stderr or witness not in run.stderr):
            raise RuntimeError((name, case, 'missing rejection', run.returncode, run.stderr[-1200:]))
        receipt[-1].update(witness=witness, mutant_sha256=digest(mutant))
    if inputs != hashes():
        raise RuntimeError('source changed during campaign')
    results = dict(status='PASS', cases=len(CASES), modes=list(MODES), executions=len(CASES)*len(MODES),
                   rejected=len(MUTANTS), commands=receipt)
    (out/'receipt.json').write_text(json.dumps(results, indent=2)+'\n')
    print(f"PASS {results['executions']} production C executions and {results['rejected']} rejected mutants")


if __name__ == '__main__':
    os.umask(0o077)
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', type=Path, required=True)
    campaign(parser.parse_args().output)
