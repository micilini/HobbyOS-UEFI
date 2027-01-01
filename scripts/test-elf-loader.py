#!/usr/bin/env python3
"""Exercise the actual ELF loader with simulated UEFI services and a built kernel."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'bootloader/src/kernel_loader.c'
HOST = ROOT / 'scripts/elf-loader-host.c'
HEADERS = ['-I/usr/include/efi', '-I/usr/include/efi/x86_64', '-I/usr/include/efi/protocol',
           '-Ibootloader/src']
MODES = {
    'normal': [],
    'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
    'asan': ['-fsanitize=address', '-fno-omit-frame-pointer'],
}
# Only substitutions that compile and fail at the named fixture are credited.
MUTANTS = [
    ('low-floor', 'IMAGE_FLOOR UINT64_C(0x100000)', 'IMAGE_FLOOR UINT64_C(0x10000)', 'low-region'),
    ('physical-end', 'p->p_memsz > IDENTITY_END', 'p->p_memsz - 1 > IDENTITY_END', 'beyond-four-GiB'),
    ('drop-bss', 'if (!p->p_memsz)', 'if (!p->p_memsz || !p->p_filesz)', 'gaps-bss-ignored'),
    ('file-larger', 'p->p_filesz > p->p_memsz', 'p->p_filesz > p->p_memsz + 1', 'filesz-larger-than-memory'),
    ('file-end', 'p->p_filesz > length - p->p_offset', 'p->p_filesz > length', 'past-file'),
    ('overlap', 'end > other->p_paddr', 'end < other->p_paddr', 'one-byte-overlap'),
    ('entry-bss', 'header->e_entry - p->p_paddr < p->p_filesz',
     'header->e_entry - p->p_paddr < p->p_memsz', 'entry-in-bss-tail'),
    ('entry-r', 'p->p_flags & PF_X', 'p->p_flags & PF_R', 'entry-not-executable'),
    ('entry-alias', 'p->p_vaddr == p->p_paddr &&', '', 'entry-not-identity'),
    ('cursor', 'position == offset &&', '', 'cursor'),
    ('length', 'actual == size &&', '', 'long-read'),
    ('zero-short', 'plan.pages * EFI_PAGE_SIZE, 0', 'plan.pages * EFI_PAGE_SIZE - 1, 0', 'gaps-bss-ignored'),
    ('forget-pages', '!complete && reserved &&', '!complete && reserved && !address &&', 'wrong-allocation'),
]


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def exercise(kernel, out):
    os.umask(0o077)
    out.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ, TMPDIR=str(out), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    inputs = {str(p): digest(p) for p in (SOURCE, HOST, Path(__file__).resolve(), kernel)}
    runs = []

    def execute(name, command, refusal=None):
        command = [str(part) for part in command]
        result = subprocess.run(command, cwd=ROOT, capture_output=True, timeout=60, env=env)
        (out / (name + '.stdout')).write_bytes(result.stdout)
        (out / (name + '.stderr')).write_bytes(result.stderr)
        runs.append(dict(name=name, argv=command, exit=result.returncode, refusal=refusal))
        (out / 'commands.json').write_text(json.dumps(runs, indent=2) + '\n')
        if refusal:
            valid = result.returncode == 97 and result.stderr.startswith(f'HOST_REFUSAL {refusal} line '.encode())
        else:
            valid = result.returncode == 0 and not result.stderr
        if not valid:
            raise RuntimeError(f'{name} exit {result.returncode}: {result.stderr.decode(errors="replace")[-1200:]}')
        return result.stdout

    common = ['gcc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-fshort-wchar', *HEADERS]
    execute('efi-wrapper', [*common, '-fno-stack-protector', '-fpic', '-mno-red-zone',
                            '-DEFI_FUNCTION_WRAPPER', '-c', SOURCE, '-o', out / 'kernel_loader.o'])
    host_cc = [*common, '-O2', '-g', '-fno-pie', '-no-pie', '-DGNU_EFI_USE_MS_ABI', HOST]
    modes = {}
    for mode, flags in MODES.items():
        binary = out / mode
        execute(mode+'-build', [*host_cc, SOURCE, *flags, '-o', binary])
        counts = json.loads(execute(mode, [binary, kernel]))
        if (counts['accepted'], counts['preflight_refusals'], counts['allocation_refusals'],
            counts['rollbacks']) != (6, 60, 1, 19) or not counts['kernel_bytes']:
            raise ValueError(f'{mode} incomplete test population')
        if modes and counts != modes['normal']:
            raise ValueError(f'{mode} different result')
        modes[mode] = counts
        print(mode, counts, flush=True)

    source = SOURCE.read_text()
    rejected = {}
    for label, old, new, case in MUTANTS:
        if source.count(old) != 1:
            raise ValueError('ambiguous mutation site '+label)
        altered = out / (label+'.c')
        altered.write_text(source.replace(old, new, 1))
        binary = out / label
        execute(label+'-build', [*host_cc, altered, '-o', binary])
        execute(label, [binary], refusal=case)
        rejected[label] = dict(case=case, source_sha256=digest(altered))
    if any(digest(Path(name)) != value for name, value in inputs.items()):
        raise ValueError('inputs changed')
    receipt = dict(status='PASS_ELF_LOADER_HOST', inputs=inputs, kernel_bytes=kernel.stat().st_size,
                   modes=modes, rejected_mutants=rejected, commands_sha256=digest(out/'commands.json'),
                   scope='Hosted UEFI calls and byte comparisons. No firmware or image execution.')
    (out/'receipt.json').write_text(json.dumps(receipt, indent=2)+'\n')
    print(receipt['status'], len(rejected), 'compiling mutants rejected')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--kernel', type=Path, required=True, help='Built HobbyOS kernel.elf')
    parser.add_argument('--output', type=Path, required=True, help='Fresh directory for host results')
    args = parser.parse_args()
    exercise(args.kernel.resolve(strict=True), args.output.resolve())
