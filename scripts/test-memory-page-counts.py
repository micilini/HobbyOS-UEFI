#!/usr/bin/env python3
"""Check the complete console and serial output of the kernel's mem command."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
CASES = [(True, 8192, 8), (True, 17, 1), (True, 32768, 256), (True, 0, 0), (False, 17, 1)]
MODES = {
    'normal': [],
    'ubsan': ['-fsanitize=undefined', '-fno-sanitize-recover=all'],
    'asan': ['-fsanitize=address', '-fno-omit-frame-pointer'],
}


def physical_line(label, pages):
    size = pages * 4096
    hundredths = size * 100 // (1024 * 1024)
    return f'  {label}: {size} bytes ({hundredths // 100}.{hundredths % 100:02} MiB) | {pages} pages'


def check(binary, mode, available, global_pages, cached_pages):
    argv = [str(binary), str(int(available)), str(global_pages), str(cached_pages)]
    run = subprocess.run(argv, cwd=ROOT, capture_output=True, text=True, timeout=10,
                         env=dict(os.environ, ASAN_OPTIONS='detect_leaks=1:abort_on_error=1'))
    # A refused census leaves the handler's output buffer untouched.
    free, cached = (global_pages, cached_pages) if available else (0, 0)
    clients = 261888 - free - cached if available else 0
    pages = free + cached
    counts = f'  Global free: {free} pages | cached: {cached} pages'
    console = [
        'Memory Statistics', '', '[PMM]', physical_line('Total', 262144),
        physical_line('Free ', pages), physical_line('Used ', 262144 - pages), counts,
        '', '[HEAP]', '  Total: 4194304 bytes (4.00 MiB)', '  Used : 1048576 bytes (1.00 MiB)',
        '  Free : 3145728 bytes (3.00 MiB)',
        '  Global payload: 3145248 bytes (2.99 MiB) | cached: 224 bytes (0.00 MiB)',
        '  Blocks total: 8 | free: 4', '  Largest free block: 2097152 bytes (2.00 MiB)', '',
    ]
    serial = (
        f'[MEM][RESERVES] global_frames={free} eligible_free={free} cached_frames={cached} '
        f'clients={clients} eligible={261888 if available else 0} global_payload=3145248 '
        'cached_bytes=224 headers=256 cached_blocks=2 registered=3\n'
        f'[MEM][SUMMARY] {"PASS" if available else "FAIL"} pmm_total=1073741824 '
        f'pmm_free={pages * 4096} pmm_used={(262144 - pages) * 4096} '
        'heap_total=4194304 heap_used=1048576 heap_free=3145728 heap_blocks=8 '
        f'heap_free_blocks=4 heap_largest_free=2097152 pmm_integrity={int(available)} heap_integrity=1\n'
        '[NUMA_ALLOC][SUMMARY] schema=1 active=1 reason=0 nodes=2 cpus=4 metadata_bytes=128\n'
    )
    errors = []
    if run.returncode != int(not available):
        errors.append('HANDLER_STATUS')
    if run.stderr != serial:
        errors.append('SERIAL')
    actual = run.stdout.splitlines()
    if len(actual) != len(console) or actual[:6] + actual[7:] != console[:6] + console[7:] or not run.stdout.endswith('\n'):
        errors.append('CONSOLE')
    if actual[6:7] != [counts]:
        errors.append('HUMAN_PAGE_COUNTS')
    print(json.dumps(dict(mode=mode, argv=argv, status=run.returncode, console=run.stdout,
                          serial=run.stderr, expected_counts=counts, errors=errors)), flush=True)
    return not errors


def main():
    failures = 0
    with tempfile.TemporaryDirectory(prefix='memory-page-counts-') as tmp:
        for mode, extra in MODES.items():
            binary = Path(tmp) / mode
            argv = ['gcc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-I.', '-no-pie',
                    '-fno-builtin', '-ffunction-sections', '-Wl,--gc-sections', *extra,
                    'scripts/memory-page-counts-host.c', 'kernel/src/shell/commands/cmd_mem.c',
                    'kernel/src/libc/string.c', '-o', str(binary)]
            print(json.dumps(dict(mode=mode, compile=argv)), flush=True)
            subprocess.run(argv, cwd=ROOT, check=True)
            for case in CASES:
                failures += not check(binary, mode, *case)
    print(json.dumps(dict(cases=len(CASES) * len(MODES), failures=failures)))
    return int(bool(failures))


if __name__ == '__main__':
    raise SystemExit(main())
