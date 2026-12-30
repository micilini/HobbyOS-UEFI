#!/usr/bin/env python3
"""Exercise actual EFI directory selection and refusal without disk writes."""
import argparse
import json
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[1]


def run(out):
    out = out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    source = root / 'bootloader/src/file.c'
    common = ['gcc', '-std=gnu11', '-O2', '-g', '-Wall', '-Wextra', '-Werror', '-no-pie',
              '-fshort-wchar', '-DGNU_EFI_USE_MS_ABI', '-I/usr/include/efi',
              '-I/usr/include/efi/x86_64', '-Ibootloader/src', 'scripts/boot-menu-file-host.c']

    def execute(label, argv, success=True):
        r = subprocess.run(argv, cwd=root, capture_output=True, timeout=30,
            env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:halt_on_error=1', UBSAN_OPTIONS='halt_on_error=1'))
        (out / (label + '.out')).write_bytes(r.stdout)
        (out / (label + '.err')).write_bytes(r.stderr)
        (out / (label + '.json')).write_text(json.dumps(dict(argv=argv, exit=r.returncode)) + '\n')
        assert (r.returncode == 0) == success, (label, r.stderr.decode()[-2000:])
        print(label, 'PASS' if success else 'REJECTED', flush=True)

    for mode, flags in [('normal', []), ('ubsan', ['-fsanitize=undefined', '-fno-sanitize-recover=all']),
                        ('asan', ['-fsanitize=address', '-fno-omit-frame-pointer'])]:
        for enabled in (False, True):
            label = mode + ('-menu' if enabled else '-ordinary')
            binary = out / label
            execute(label + '-build', [*common, *flags, *(['-DHOBBYOS_BOOT_MENU=1'] if enabled else []),
                                      f'-DBOOT_FILE_SOURCE="{source}"', '-o', str(binary)])
            for case in range(25):
                execute(f'{label}-{case}', [str(binary), str(case)])
    mutants = [
        ('wrong-root', 'return selected;', 'return Root;', 0),
        ('fallback', 'if (menu < 0) {', 'if (menu < 0) return Root;\n    if (menu < 0) {', 3),
        ('write-open', 'EFI_FILE_MODE_READ, 0ULL);', 'EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0ULL);', 0),
        ('lost-second-node', 'part < 2', 'part < 1', 14),
        ('lost-separator', "path[size++] = L'\\\\';", "path[size++] = L'/';", 14),
    ]
    for name, old, new, case in mutants:
        original = source.read_text()
        assert old in original
        mutated = out / (name + '.c')
        mutated.write_text(original.replace(old, new, 1))
        binary = out / name
        execute(name + '-build', [*common, '-DHOBBYOS_BOOT_MENU=1', f'-DBOOT_FILE_SOURCE="{mutated}"', '-o', str(binary)])
        execute(name, [str(binary), str(case)], success=False)
    (out / 'receipt.json').write_text(json.dumps(dict(status='PASS', executions=150,
        compiling_mutants_rejected=5, authority='Actual C filesystem protocol entry; no firmware boot credit'), indent=2)+'\n')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    run(p.parse_args().output)
