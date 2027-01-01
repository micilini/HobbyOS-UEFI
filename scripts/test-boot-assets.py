#!/usr/bin/env python3
"""Check optional boot assets with actual C loaders and memory-backed UEFI calls."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
EFI = ROOT / 'bootloader/src'
HOST = ROOT / 'scripts/boot-assets-host.c'
IMAGES = [ROOT / 'bootloader/images/logo.bmp', ROOT / 'bootloader/fonts/zap-light16.psf']
SOURCES = {name: EFI / (name+'.c') for name in ('file','bmp','font')}
EXPECTED = {'bmp': dict(accepted=17, refused=20, efi_failures=63),
            'psf': dict(accepted=7, refused=16, efi_failures=61)}
MODES = {'normal': [], 'ubsan': ['-fsanitize=undefined','-fno-sanitize-recover=all'],
         'asan': ['-fsanitize=address','-fno-omit-frame-pointer']}
MUTATIONS = [
    ('bmp','read-count','actual == bytes','actual != 0','bmp-top-down'),
    ('bmp','padding','(4u - (row & 3u)) & 3u','0','bmp-layout'),
    ('bmp','orientation','top_down ? image->Height - 1u - i : i','i','bmp-top-down'),
    ('bmp','image-size','info->biSizeImage != stored','info->biSizeImage && !stored','small-size'),
    ('bmp','compression','info->biCompression != 0','info->biCompression == UINT32_MAX','compression'),
    ('font','glyph-count','header.mode & PSF1_MODE512','header.mode == PSF1_MODE512','psf-512-unicode'),
    ('font','read-count','actual == bytes','actual != 0','psf-512-unicode'),
    ('font','directory','return count == 0;', 'return 1;', 'missing-terminator'),
    ('font','close','== EFI_SUCCESS && complete','!= EFI_NOT_FOUND && complete','psf-512-unicode'),
    ('font','rollback','if (glyphs) uefi_call_wrapper','if (glyphs && !complete) uefi_call_wrapper',
     'psf-512-unicode'),
]


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def run(out):
    os.umask(0o077)
    out.mkdir(parents=True, exist_ok=False)
    env = dict(os.environ,TMPDIR=str(out),LC_ALL='C',ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    inputs = {str(p.relative_to(ROOT)): sha(p) for p in
              [*IMAGES, *SOURCES.values(), HOST, Path(__file__).resolve(), ROOT/'shared/protocol.h']}
    commands = []

    def execute(label, argv, witness=None):
        argv = list(map(str,argv))
        proc = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=60)
        (out/(label+'.stdout')).write_bytes(proc.stdout)
        (out/(label+'.stderr')).write_bytes(proc.stderr)
        commands.append(dict(label=label, argv=argv, exit=proc.returncode, witness=witness))
        (out/'commands.json').write_text(json.dumps(commands,indent=2)+'\n')
        if witness:
            passed = proc.returncode == 97 and proc.stderr.startswith(('HOST_REFUSAL '+witness+' ').encode())
        else:
            passed = proc.returncode == 0 and not proc.stderr
        if not passed:
            raise RuntimeError(f'{label} returned {proc.returncode}: {proc.stderr.decode(errors="replace")[-1200:]}')
        return proc.stdout

    common = ['gcc','-std=gnu11','-fshort-wchar','-Wall','-Wextra','-Werror',
              '-I/usr/include/efi','-I/usr/include/efi/x86_64','-I/usr/include/efi/protocol','-Ibootloader/src']
    for key in ('bmp','font'):
        execute(key+'-wrapper', [*common,'-fpic','-mno-red-zone','-fno-stack-protector',
                '-DEFI_FUNCTION_WRAPPER','-c',SOURCES[key],'-o',out/(key+'.o')])
    host = [*common,'-g','-O2','-fno-pie','-no-pie','-DGNU_EFI_USE_MS_ABI',HOST]
    modes = {}
    for label,flags in MODES.items():
        binary = out/label
        execute(label+'-build', [*host,*flags,*SOURCES.values(),'-o',binary])
        counts = json.loads(execute(label,[binary,*IMAGES]))
        if counts != EXPECTED:
            raise ValueError(f'{label} incomplete case population')
        modes[label] = counts
        print(label, counts, flush=True)

    controls = {}
    for key,mutation,old,new,case in MUTATIONS:
        label = key+'-'+mutation
        original = SOURCES[key].read_text()
        if original.count(old) != 1:
            raise ValueError('ambiguous mutation '+label)
        source = out/(label+'.c')
        source.write_text(original.replace(old,new,1))
        binary = out/label
        execute(label+'-build', [*host,*(SOURCES | {key:source}).values(),'-o',binary])
        execute(label,[binary,*IMAGES],case)
        controls[label] = dict(witness=case,sha256=sha(source))
    if any(sha(ROOT/name) != digest for name,digest in inputs.items()):
        raise ValueError('input changed during test')
    receipt = dict(status='PASS_BOOT_ASSETS_HOST',inputs=inputs,modes=modes,rejected_mutants=controls,
                   commands_sha256=sha(out/'commands.json'),scope='Hosted UEFI services only')
    (out/'receipt.json').write_text(json.dumps(receipt,indent=2)+'\n')
    print(receipt['status'], len(controls), 'compiling mutants rejected')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__,allow_abbrev=False)
    p.add_argument('--output',type=Path,required=True,help='Fresh directory for host evidence')
    run(p.parse_args().output.resolve())
