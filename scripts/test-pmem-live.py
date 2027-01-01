#!/usr/bin/env python3
"""Cross-check fast physical byte counts against the bitmap and cache census."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import resource
import subprocess

ROOT = Path(__file__).resolve().parents[1]
PMM = Path('kernel/src/memory/pmem.c')
SOURCES = ('scripts/pmem-live-host.c', 'kernel/src/utils/bitmap.c',
           'kernel/src/memory/physical_contract.c')
MODES = {
    'normal': [], 'small': ['-DHOBBYOS_MAX_CPUS=32u'],
    'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
    'asan': ['-fsanitize=address', '-fno-omit-frame-pointer']
}
MUTATIONS = [
    ('early', 'valid && g_physical_contract.direct_map && total', 'valid && total',
     '!pmm_try_live_stats(NULL) && !sample(&v)'),
    ('reservation', 'g_managed_frames--;', '(void)0;', 'value->reserved_bytes =='),
    ('ram-holes', 'total = g_ram_bytes, managed', 'total = g_total_frames * PAGE_SIZE, managed',
     'value->total_bytes == RAM'),
    ('skip-lane', 'g_frame_lane_limit = slot + 1;', 'g_frame_lane_limit = slot;',
     'v.free_bytes == (MANAGED - clients)'),
    ('half-cache', '(global + cached) * PAGE_SIZE', '(global + cached / 2) * PAGE_SIZE',
     'v.free_bytes == (MANAGED - clients)'),
    ('dma-release', 'g_dma_frames -= run->pages;', '(void)0;', 'sample(&v)'),
    ('active', 'if (__atomic_load_n(&g_frame_domain.owners[slot].active, __ATOMIC_SEQ_CST))',
     'if (false)', '!sample(&v) && !cache_paused'),
    ('publish-failed', 'if (!out || !spin_trylock_irqsave(&g_pmm_lock, &flags)) return false;\n\n    /* The backend',
     'if (!out || !spin_trylock_irqsave(&g_pmm_lock, &flags)) { if (out) out->free_bytes = 1; '
     'return false; }\n\n    /* The backend', '!memcmp(value, &previous')
]


def run(folder):
    folder.mkdir(parents=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    env = dict(os.environ, TMPDIR=str(folder), LC_ALL='C', ASAN_OPTIONS='detect_leaks=1:halt_on_error=1',
               UBSAN_OPTIONS='halt_on_error=1')
    flags = ['gcc', '-std=gnu11', '-g', '-O2', '-Wall', '-Wextra', '-Werror', '-pthread',
             '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections', '-no-pie',
             '-Ikernel/src', '-iquote', str(PMM.parent)]
    dependencies = subprocess.check_output([*flags, '-MM', '-MT', 'unit', *SOURCES],
                                           cwd=ROOT, env=env, text=True)
    files = {Path(p) for p in dependencies.split() if p not in ('unit:', '\\')}
    files.add(Path(__file__).resolve().relative_to(ROOT))

    def hashes():
        return {str(p): hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in sorted(files)}

    def invoke(label, argv, refusal=None):
        result = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True, timeout=45)
        (folder/(label+'.stdout')).write_bytes(result.stdout)
        (folder/(label+'.stderr')).write_bytes(result.stderr)
        (folder/(label+'.json')).write_text(json.dumps(dict(argv=argv, status=result.returncode)))
        if refusal:
            if result.returncode != -6 or refusal.encode() not in result.stderr:
                raise RuntimeError('missing expected refusal '+label)
        elif result.returncode or result.stderr or (not label.endswith('-build') and
            result.stdout != b'PASS live PMM reservations cache DMA pressure concurrent refusal\n'):
            raise RuntimeError('unexpected result '+label)

    start = hashes()
    (folder/'sources.json').write_text(json.dumps(start, indent=2)+'\n')
    for name, options in MODES.items():
        executable = str(folder/name)
        invoke(name+'-build', [*flags, *options, *SOURCES, '-o', executable])
        invoke(name, [executable])
    source = (ROOT/PMM).read_text()
    for name, before, after, refusal in MUTATIONS:
        if source.count(before) != 1:
            raise RuntimeError('mutation anchor '+name)
        variant = folder/(name+'.c')
        variant.write_text(source.replace(before, after))
        executable = str(folder/name)
        invoke(name+'-build', [*flags, f'-DPMEM_SOURCE="{variant}"', *SOURCES, '-o', executable])
        invoke(name, [executable], refusal)
    if start != hashes():
        raise RuntimeError('inputs changed')
    result = dict(status='PASS', modes=list(MODES), controls=[row[0] for row in MUTATIONS])
    (folder/'receipt.json').write_text(json.dumps(result, indent=2)+'\n')
    print(json.dumps(result))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    run(parser.parse_args().output.resolve())
