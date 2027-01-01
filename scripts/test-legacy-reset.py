#!/usr/bin/env python3
"""Exercise the legacy reset admission code without executing privileged I/O."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import shutil
import subprocess

ROOT = Path(__file__).resolve().parents[1]
UNITS = ['scripts/legacy-reset-host.c', 'kernel/src/power/legacy_reset_entry.S',
         'kernel/src/memory/bootstrap_claim.c', 'kernel/src/memory/paging_entry.c',
         'kernel/src/memory/physical_contract.c', 'kernel/src/memory/ram_map_plan.c']
FLAGS = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-fno-builtin',
         '-no-pie', '-fno-pie', '-ffunction-sections', '-fdata-sections',
         '-Wl,--gc-sections,--wrap=legacy_reset_controls,--wrap=legacy_reset_enter']
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']}
EXPECTED = 'LEGACY_RESET_HOST status=PASS positive=4 refused=66 assembler-refused=4\n'


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(out):
    os.umask(0o077)
    out.mkdir(parents=True, exist_ok=False)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, LC_ALL='C', TMPDIR=str(out), ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')

    def execute(cwd, label, args):
        result = subprocess.run(args, cwd=cwd, env=env, capture_output=True, timeout=45)
        (out/(label+'.out')).write_bytes(result.stdout)
        (out/(label+'.err')).write_bytes(result.stderr)
        (out/(label+'.json')).write_text(json.dumps(dict(command=args, exit=result.returncode))+'\n')
        if result.returncode or result.stderr:
            raise ValueError((label, result.returncode, result.stderr[-1000:]))
        return result.stdout.decode()

    deps = execute(ROOT, 'dependencies', [*FLAGS, '-MM', *UNITS])
    inputs = {'scripts/test-legacy-reset.py', *UNITS}
    for token in deps.replace('\\\n', ' ').split():
        if not token.endswith(':'):
            inputs.add((ROOT/token).resolve().relative_to(ROOT).as_posix())
    source = out/'sources'
    for name in sorted(inputs):
        (source/name).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(ROOT/name, source/name)

    def hashes(directory):
        return {name: digest(directory/name) for name in sorted(inputs)}

    base = hashes(source)
    for mode, extra in MODES.items():
        binary = str(out/mode)
        execute(source, mode+'-build', [*FLAGS, *extra, *UNITS, '-o', binary])
        if execute(source, mode, [binary]) != EXPECTED:
            raise ValueError('unexpected output '+mode)
    if hashes(source) != base or hashes(ROOT) != base:
        raise ValueError('source changed')
    result = dict(status='PASS_LEGACY_RESET_HOST', modes=list(MODES),
                  expected_per_mode=EXPECTED.strip(), sources=base,
                  scope='Hosted decision, copied ROM, paging and relocation. No privileged transfer.')
    receipt = out/'receipt.json'
    receipt.write_text(json.dumps(result, indent=2)+'\n')
    print(result['status'], digest(receipt))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output.resolve())
